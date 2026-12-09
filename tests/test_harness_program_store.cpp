#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/hook_outbox.h>
#include <neograph/mcp/harness.h>
#include <neograph/mcp/harness_program_store.h>
#include <neograph/mcp/sqlite_harness_store.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/contract.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/registry.h>
#include <neograph/program/replay.h>
#include <neograph/program/synthesis.h>
#include "canonical_json.h"
#include "checked_transitions.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "sqlite_harness_v3_internal.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <neograph/async/run_sync.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <filesystem>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include "fixtures/relation_forwarding.h"
#include "fixtures/store_handle.h"
#if defined(__linux__)
#include <sys/wait.h>
#endif

using neograph::program::test_support::TransitionStoreHandle;


namespace {
using namespace neograph;
using namespace neograph::mcp;
using namespace neograph::program;

std::string digest(char value) {
    return "sha256:" + std::string(64, value);
}

ProgramContextPublication context_publication(std::string run_id, std::uint64_t sequence,
                                              std::optional<std::string> predecessor = std::nullopt) {
    ContextEpochData epoch_data{std::move(run_id), sequence, std::move(predecessor), {}, 0, 0,
                                digest('c'), {}, RuntimeGuaranteeProfile::Recorded};
    auto epoch = ContextEpoch::create(std::move(epoch_data));
    ContextAssemblyReceiptData receipt_data{epoch.id(), digest('d'), digest('e'), {}, {}, 0, 0, 1, 0};
    auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, {});
    return {std::move(epoch), {}, std::move(receipt)};
}

struct TempDb {
    TempDb() {
        path = std::filesystem::temp_directory_path() /
               ("neograph-harness-program-" + graph::Checkpoint::generate_id() + ".sqlite");
    }
    ~TempDb() {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(path.string() + "-wal", ignored);
        std::filesystem::remove(path.string() + "-shm", ignored);
    }
    std::filesystem::path path;
};

void sqlite_exec(const std::filesystem::path& path, const char* sql) {
    sqlite3* db = nullptr;
    if (sqlite3_open(path.string().c_str(), &db) != SQLITE_OK) {
        const std::string message = db ? sqlite3_errmsg(db) : "open failed";
        if (db) sqlite3_close(db);
        throw std::runtime_error(message);
    }
    neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(db);
    char* error = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string message = error ? error : "exec failed";
        sqlite3_free(error);
        sqlite3_close(db);
        throw std::runtime_error(message);
    }
    sqlite3_close(db);
}

RegistrySnapshot registry() {
    RegistrySnapshotBuilder builder;
    builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "persist-reducer", "1.0.0", digest('8')},
                           EffectMode::Brokered,
                           "attestation:test",
                           {},
                           {}},
        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

ProgramBundle bundle(const RegistrySnapshot& registry,
                     char                    source_hash = '1',
                     char                    program_hash = '2') {
    const json definition = {{"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                             {"nodes", json{{"main", json{{"type", "persist-node"}}}}}};
    ProgramBundleData data;
    data.source_kind                   = SourceKind::CppBuilder;
    data.source_hash                   = digest(source_hash);
    data.canonical_program_hash        = digest(program_hash);
    data.compiler_build_id             = "persist-compiler/v1";
    data.program_schema_version        = 1;
    data.registry_snapshot_fingerprint = registry.fingerprint();
    data.module_dependency_merkle_root = digest('3');
    data.input_contract                = {1, json{{"type", "object"}}};
    data.output_contract               = {1, json{{"type", "object"}}};
    data.orchestration_plan            = {1, json{{"entry", "main"}}};
    data.sealed_core_definitions = {{"main", sealed_core_definition_hash(definition), definition}};
    data.core_plan_identities    = {{"main", digest('4')}};
    data.executable_registry_identities = registry.identities();
    data.declared_budget_requirements   = {{"steps", 0, 10}};
    return ProgramBundle(std::move(data));
}

AdmissionProfile profile(const RegistrySnapshot& registry) {
    AdmissionProfileBuilder builder;
    builder.id("persist-profile")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    return std::move(builder).build();
}

PolicySnapshot policy(const AdmissionProfile& profile) {
    PolicySnapshotBuilder builder;
    builder.id("persist-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant-persist")
        .admission_profile(profile)
        .budget_ceiling({1000, 100, 100, 1, 10, 100, 1, 1, 1});
    return std::move(builder).build();
}

RunBudget budget() {
    return {1000, 100, 100, 1, 10, 100, 1, 1, 1};
}

struct Fixture {
    RegistrySnapshot registry_value = registry();
    ProgramBundle    bundle_value   = bundle(registry_value);
    AdmissionProfile profile_value  = profile(registry_value);
    PolicySnapshot   policy_value   = policy(profile_value);
    ProgramVersion   version_value  = ProgramVersion(
        ProgramVersionData(bundle_value.id(),
                           profile_value,
                           policy_value,
                           {},
                           policy_value.owner_scope(),
                           CoreMaterializationReceipt{"persist-compiler/v1",
                                                     registry_value.fingerprint(),
                                                     bundle_value.core_plan_identities(),
                                                     {}}));
    HarnessProgramArtifactRecord artifact = HarnessProgramArtifactRecord::create(
        "artifact-one", policy_value.owner_scope(), bundle_value, version_value,
        HarnessInvocationTemplate{json{{"request", "hello"}}, budget()},
        json{{"status", "queued"}});
};

ProgramEvent event(const Fixture&      fixture,
                   std::string         run_id,
                   std::uint64_t       sequence,
                   ProgramEventKind    kind,
                   ProgramEventPayload payload,
                   std::int64_t        timestamp) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = timestamp;
    value.run_id             = std::move(run_id);
    value.program_version_id = fixture.version_value.id();
    value.bundle_id          = fixture.bundle_value.id();
    value.operation_id       = "root";
    value.core_generation_id = digest('5');
    value.core_run_id = program_root_core_thread_id(value.run_id, digest('5'));
    value.trace_id           = "trace-one";
    value.attempt            = 1;
    value.kind               = kind;
    value.payload            = std::move(payload);
    return ProgramEvent::create(std::move(value));
}

ProgramTransitionPublication initial_publication(const Fixture&      fixture,
                                                  std::string         run_id    = "run-one",
                                                  RunBudget           granted   = budget(),
                                                  std::int64_t        timestamp = 10,
                                                  std::optional<json> input     = std::nullopt) {
    auto                 journal = ProgramJournalRecord::create({{},
                                                                 run_id,
                                                                 fixture.version_value.id(),
                                                                 fixture.bundle_value.id(),
                                                                 1,
                                                                 {"root", ContinuationState::Running, 1},
                                                                 granted,
                                                                 {},
                                                                 std::nullopt,
                                                                 timestamp});
    ProgramRunRecordData data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = run_id;
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = digest('6');
    auto invocation = bind_harness_invocation(
        fixture.artifact.invocation_template(), fixture.artifact.owner_scope(),
        fixture.version_value.id(), run_id, "trace-one");
    invocation.budget        = granted;
    if (input) invocation.input = std::move(*input);
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = timestamp;
    data.updated_at_ms       = timestamp;
    return {
        ProgramRunRecord::create(std::move(data)),
        journal,
        {event(fixture, run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted},
               timestamp)},
        {}};
}

ProgramExecutionLease execution_lease(
    const ProgramTransitionPublication& publication,
    std::string holder_id = digest('9')) {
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

void attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run         = publication.run_record;
    const auto  lineage_id  = program_run_lineage_id(run.owner_scope(), run.run_id());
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

ProgramTransitionPublication initial_lineage_publication(const Fixture&   fixture,
                                                         std::string      run_id    = "run-one",
                                                         RunBudget        granted   = budget(),
                                                         std::int64_t     timestamp = 10) {
    auto publication = initial_publication(fixture, std::move(run_id), granted, timestamp);
    attach_initial_lineage(publication);
    return publication;
}

void attach_same_generation_lineage(ProgramTransitionPublication& publication,
                                    const ProgramRunLineage&      previous) {
    const auto& run = publication.run_record;
    publication.run_generation.reset();
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        previous.active_generation(), previous.active_generation_id(), run.id(),
        run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        run.updated_at_ms(), previous.committed_descendant_budget()});
}

ProgramTransitionPublication commandless_running_checkpoint_publication(
    const Fixture& fixture, const ProgramTransitionPublication& initial,
    const ProgramRunLineage& previous_lineage) {
    const CoreCheckpointIdentity checkpoint{
        "main", digest('5'),
        program_root_core_thread_id(initial.run_record.run_id(), digest('5')),
                                            "safe-point-checkpoint",
                                            graph::CHECKPOINT_SCHEMA_VERSION};
    auto journal = ProgramJournalRecord::create({
        initial.journal_record.id, initial.run_record.run_id(), fixture.version_value.id(),
        fixture.bundle_value.id(), 2, {"root", ContinuationState::Running, 1}, budget(), {},
        checkpoint, 20});
    ProgramRunRecordData data;
    data.owner_scope = initial.run_record.owner_scope();
    data.run_id = initial.run_record.run_id();
    data.program_version_id = initial.run_record.program_version_id();
    data.bundle_id = initial.run_record.bundle_id();
    data.binding_fingerprint = initial.run_record.binding_fingerprint();
    data.invocation = initial.run_record.invocation();
    data.continuation = journal.continuation;
    data.remaining_budget = journal.remaining_budget;
    data.exact_checkpoint = checkpoint;
    data.exact_checkpoint_content_id = digest('7');
    data.journal_head = journal.id;
    data.event_sequence = 2;
    data.created_at_ms = initial.run_record.created_at_ms();
    data.updated_at_ms = 20;
    ProgramTransitionPublication publication{
        ProgramRunRecord::create(std::move(data)), std::move(journal),
        {event(fixture, initial.run_record.run_id(), 2,
               ProgramEventKind::CheckpointPublished,
               ProgramCheckpointEvent{checkpoint}, 20)}, {}};
    attach_same_generation_lineage(publication, previous_lineage);
    return publication;
}

void attach_fork_receipt(ProgramTransitionPublication& publication,
                         const ProgramRunRecord&       source,
                         bool                          retain_source_pending = true) {
    std::optional<std::string>          pending_id;
    json                                resume_value = json::object();
    std::optional<ProgramPendingInput>  target_pending_input;
    std::optional<ProgramPendingEffect> target_pending_effect;
    const auto source_pending_input = retain_source_pending ? source.pending_input() : std::nullopt;
    const auto source_pending_effect =
        retain_source_pending ? source.pending_effect() : std::nullopt;
    if (const auto pending = source_pending_input) {
        pending_id         = pending->call_id();
        const auto applied = pending->submit(*pending_id, resume_value, 20);
        if (applied.disposition != ProgramPendingDisposition::Applied) {
            throw std::logic_error("Test fork pending input could not be consumed");
        }
        target_pending_input = applied.value;
    } else if (const auto pending = source_pending_effect) {
        pending_id         = pending->call_id();
        resume_value       = json{{"result", "forked"}};
        const auto applied = pending->submit(*pending_id, pending->effect_id(), resume_value, 20);
        if (applied.disposition != ProgramPendingDisposition::Applied) {
            throw std::logic_error("Test fork pending effect could not be consumed");
        }
        target_pending_effect = applied.value;
    }
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                                      source.owner_scope(),
                                                      source.run_id(),
                                                      source.program_version_id(),
                                                      source.exact_checkpoint()->checkpoint_id,
                                                      publication.run_record.program_version_id(),
                                                      ForkCompatibilityStatus::Compatible,
                                                      {}})
                             .with_initial_resume_binding(std::move(pending_id), resume_value);
    const auto run = publication.run_record;
    ProgramRunRecordData data;
    data.owner_scope                    = run.owner_scope();
    data.run_id                         = run.run_id();
    data.program_version_id             = run.program_version_id();
    data.bundle_id                      = run.bundle_id();
    data.binding_fingerprint            = run.binding_fingerprint();
    data.invocation                     = run.invocation();
    data.continuation                   = run.continuation();
    data.remaining_budget               = run.remaining_budget();
    data.exact_checkpoint               = run.exact_checkpoint();
    data.exact_checkpoint_content_id    = run.exact_checkpoint_content_id();
    data.pending_input                  = std::move(target_pending_input);
    data.pending_effect                 = std::move(target_pending_effect);
    data.fork_receipt                   = receipt;
    data.fork_source_run_id             = receipt.source_run_id();
    data.fork_source_program_version_id = receipt.source_program_version_id();
    data.fork_source_checkpoint_id      = receipt.source_checkpoint_id();
    data.journal_head                   = run.journal_head();
    data.event_sequence                 = run.event_sequence();
    data.effect_sequence                = run.effect_sequence();
    data.created_at_ms                  = run.created_at_ms();
    data.updated_at_ms                  = run.updated_at_ms();
    publication.run_record              = ProgramRunRecord::create(std::move(data));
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
        run.updated_at_ms(), previous.committed_descendant_budget()});
    publication.run_generation = std::move(generation);
}

std::vector<ProgramJavaScriptCommandJournalEntry> replacement_checkpoint_entries(
    const Fixture& fixture, const json& handoff) {
    const auto command = JavaScriptCommand::checkpoint("replacement:harness", handoff);
    return {
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            1, fixture.bundle_value.id(), 1, command, digest('9'), std::nullopt}),
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            2, fixture.bundle_value.id(), 1, command, digest('9'),
            json{{"status", "completed"},
                 {"output", handoff},
                 {"failure", nullptr},
                 {"execution_trace", json::array()},
                 {"usage", json{{"wall_time_ms", 0},
                                {"model_tokens", 0},
                                {"monetary_microunits", 0},
                                {"program_operations", 0},
                                {"core_steps", 0},
                                {"peak_concurrency", 0}}}}})};
}

void attach_replacement_successor(
    ProgramTransitionPublication&                 publication,
    const ProgramRunLineage&                      previous,
    const ProgramRunGeneration&                   predecessor,
    const ProgramRunRecord&                       source,
    const ProgramJavaScriptCommandJournalEntry& checkpoint) {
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
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        publication.run_record.owner_scope(), previous.lineage_id(),
        predecessor.generation() + 1, publication.run_record.run_id(),
        publication.run_record.program_version_id(), publication.run_record.bundle_id(),
        publication.run_record.id(), publication.run_record.journal_head(), predecessor.id(),
        publication.run_record.created_at_ms(), publication.run_record.child_depth(),
        std::move(receipt)});
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        generation.generation(), generation.id(), publication.run_record.id(),
        publication.run_record.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        publication.run_record.updated_at_ms(), previous.committed_descendant_budget()});
    publication.run_generation = std::move(generation);
}

ProgramPendingEffect pending_effect() {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "effect-call";
    data.effect_id            = "effect-one";
    data.result_schema        = json{{"type", "object"}, {"additionalProperties", true}};
    data.payload              = json{{"kind", "publish"}};
    data.expires_at_unix_ms   = 5000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = json{{"value", "effect"}};
    return ProgramPendingEffect(std::move(data));
}

ProgramTransitionPublication publication_with_effect(
    const Fixture& fixture, const ProgramTransitionPublication& initial, bool ambiguous = false) {
    auto pending = pending_effect();
    if (ambiguous) pending = pending.mark_outcome_unknown(10).value;
    const auto status = ambiguous ? ProgramTerminalStatus::AmbiguousEffect
                                  : ProgramTerminalStatus::Interrupted;
    const auto state = ambiguous ? ContinuationState::AmbiguousEffect
                                 : ContinuationState::Interrupted;
    const CoreCheckpointIdentity checkpoint{
        "main", digest('5'),
        program_root_core_thread_id(initial.run_record.run_id(), digest('5')),
        "checkpoint-one", graph::CHECKPOINT_SCHEMA_VERSION};
    auto journal = ProgramJournalRecord::create({initial.journal_record.id,
                                                 initial.run_record.run_id(),
                                                 fixture.version_value.id(),
                                                 fixture.bundle_value.id(),
                                                 2,
                                                 {"root", state, 1},
                                                 budget(),
                                                 {},
                                                 checkpoint,
                                                 10});

    ProgramResultData result_data;
    result_data.status             = status;
    result_data.run_id             = initial.run_record.run_id();
    result_data.program_version_id = fixture.version_value.id();
    result_data.bundle_id          = fixture.bundle_value.id();
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = budget();
    result_data.checkpoint         = checkpoint;
    result_data.interrupt = ProgramInterrupt{pending.core_node(), pending.core_interrupt_value(),
                                              std::nullopt, pending};

    ProgramRunRecordData data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = initial.run_record.run_id();
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = initial.run_record.binding_fingerprint();
    data.invocation          = initial.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = checkpoint;
    data.pending_effect      = pending;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = 2;
    data.effect_sequence     = 1;
    data.created_at_ms       = initial.run_record.created_at_ms();
    data.updated_at_ms       = 10;

    auto publication           = initial;
    publication.run_record     = ProgramRunRecord::create(std::move(data));
    publication.journal_record = std::move(journal);
    publication.events = {event(fixture, initial.run_record.run_id(), 2,
                                 ProgramEventKind::Terminal,
                                 ProgramTerminalEvent{status}, 10)};
    publication.effects.emplace_back(1, std::move(pending));
    return publication;
}

ProgramTransitionPublication terminal_publication(const Fixture&                      fixture,
                                                  const ProgramTransitionPublication& initial,
                                                  ProgramTerminalStatus               status,
                                                  ContinuationState                   state,
                                                  std::int64_t                        timestamp,
                                                  const ProgramJournalRecord*         previous = nullptr,
                                                  std::uint64_t                       fence    = 1) {
    const CoreCheckpointIdentity checkpoint{
        "main", digest('5'),
        program_root_core_thread_id(initial.run_record.run_id(), digest('5')),
        "checkpoint-one", graph::CHECKPOINT_SCHEMA_VERSION};
    const auto& base = previous ? *previous : initial.journal_record;
    auto                         journal = ProgramJournalRecord::create({base.id,
                                                                         initial.run_record.run_id(),
                                                                         fixture.version_value.id(),
                                                                         fixture.bundle_value.id(),
                                                                         base.sequence + 1,
                                                                         {"root", state, 1, fence},
                                                                         budget(),
                                                                         {},
                                                                         checkpoint,
                                                                         timestamp});
    ProgramResultData            result_data;
    result_data.status             = status;
    result_data.run_id             = initial.run_record.run_id();
    result_data.program_version_id = fixture.version_value.id();
    result_data.bundle_id          = fixture.bundle_value.id();
    result_data.attempt            = 1;
    result_data.output             = json{{"winner", std::string(to_string(status))}};
    result_data.remaining_budget   = budget();
    result_data.checkpoint         = checkpoint;
    if (status == ProgramTerminalStatus::Failed) {
        result_data.failure = ProgramFailure{"P_TEST", "failed", "root", "main", 1, json::object()};
    }

    ProgramRunRecordData data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = initial.run_record.run_id();
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = initial.run_record.binding_fingerprint();
    data.invocation          = initial.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = checkpoint;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = 2;
    data.created_at_ms       = initial.run_record.created_at_ms();
    data.updated_at_ms       = timestamp;
    return {ProgramRunRecord::create(std::move(data)),
            journal,
            {event(fixture, initial.run_record.run_id(), 2, ProgramEventKind::Terminal,
                   ProgramTerminalEvent{status}, timestamp)},
            {}};
}

// A Running publication that follows `previous` and changes nothing but the fence (and the time): the shape of a
// takeover, written as an ordinary publication.
ProgramTransitionPublication takeover_shaped_publication(const Fixture&                      fixture,
                                                         const ProgramTransitionPublication& initial,
                                                         const ProgramJournalRecord&         previous,
                                                         std::uint64_t                       fence,
                                                         std::int64_t                        timestamp) {
    auto journal = ProgramJournalRecord::create({previous.id,
                                                 initial.run_record.run_id(),
                                                 fixture.version_value.id(),
                                                 fixture.bundle_value.id(),
                                                 previous.sequence + 1,
                                                 {"root", ContinuationState::Running, 1, fence},
                                                 previous.remaining_budget,
                                                 previous.inflight_reservation,
                                                 previous.core_checkpoint,
                                                 timestamp});
    ProgramRunRecordData data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = initial.run_record.run_id();
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = initial.run_record.binding_fingerprint();
    data.invocation          = initial.run_record.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = journal.core_checkpoint;
    data.journal_head        = journal.id;
    data.event_sequence      = initial.run_record.event_sequence();
    data.created_at_ms       = initial.run_record.created_at_ms();
    data.updated_at_ms       = timestamp;
    return {ProgramRunRecord::create(std::move(data)), journal, {}, {}};
}

SqliteHarnessRecordStore::Options v2_options() {
    SqliteHarnessRecordStore::Options options;
    options.write_format = 2;
    return options;
}

std::shared_ptr<program::ProgramTransitionStore> persist_and_bind(
    const std::shared_ptr<SqliteHarnessRecordStore>& store, const Fixture& fixture) {
    HarnessBoundedProgramStore bounded(
        store, fixture.artifact.artifact_id(), fixture.artifact.owner_scope(),
        fixture.artifact.invocation_template(), fixture.artifact.projection());
    bounded.publish_admitted_sync(fixture.bundle_value, fixture.version_value);
    return require_harness_program_adapter_store(store)->bind_program_transitions(fixture.artifact);
}

json without_field(const json& value, std::string_view omitted) {
    json result = json::object();
    for (const auto& [name, item] : value.items()) {
        if (name != omitted) result[name] = item;
    }
    return result;
}

ProgramTransitionPublication initial_publication_at(const Fixture&                fixture,
                                                    std::string                   run_id,
                                                    RunBudget                     granted,
                                                    const CoreCheckpointIdentity& checkpoint) {
    constexpr std::int64_t timestamp = 10;
    auto                   journal   = ProgramJournalRecord::create({{},
                                                                     run_id,
                                                                     fixture.version_value.id(),
                                                                     fixture.bundle_value.id(),
                                                                     1,
                                                                     {"root", ContinuationState::Running, 1},
                                                                     granted,
                                                                     {},
                                                                     checkpoint,
                                                                     timestamp});
    ProgramRunRecordData   data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = run_id;
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = digest('6');
    auto invocation          = bind_harness_invocation(
        fixture.artifact.invocation_template(), fixture.artifact.owner_scope(),
        fixture.version_value.id(), run_id, "trace-one");
    invocation.budget      = granted;
    data.invocation        = std::move(invocation);
    data.continuation      = journal.continuation;
    data.remaining_budget  = journal.remaining_budget;
    data.exact_checkpoint  = checkpoint;
    data.journal_head      = journal.id;
    data.event_sequence    = 1;
    data.created_at_ms     = timestamp;
    data.updated_at_ms     = timestamp;
    return {
        ProgramRunRecord::create(std::move(data)),
        journal,
        {event(fixture, run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted},
               timestamp)},
        {}};
}

ProgramTransitionPublication command_publication(
    const Fixture&                       fixture,
    const ProgramTransitionPublication&  previous,
    ProgramJavaScriptCommandJournalEntry entry,
    RunBudget                            remaining,
    RunBudget                            reservation,
    std::int64_t                         time) {
    (void)fixture;
    const auto           old_run = previous.run_record;
    auto                 journal = ProgramJournalRecord::create(
        {previous.journal_record.id, old_run.run_id(), old_run.program_version_id(),
         old_run.bundle_id(), previous.journal_record.sequence + 1, old_run.continuation(),
         remaining, reservation, old_run.exact_checkpoint(), time});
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
            {std::move(entry)}};
}

ProgramJavaScriptCommandJournalEntry call_core_entry(
    const Fixture&      fixture,
    std::uint64_t       sequence,
    std::uint64_t       ordinal,
    std::optional<json> terminal = std::nullopt) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence,
        fixture.bundle_value.id(),
        ordinal,
        JavaScriptCommand::call_core("journal:store", "main", json{{"input", ordinal}}),
        digest('8'),
        std::move(terminal)});
}

ProgramJavaScriptCommandJournalEntry join_entry(
    const Fixture&      fixture,
    std::uint64_t       sequence,
    std::uint64_t       ordinal,
    std::optional<json> terminal         = std::nullopt,
    std::optional<json> settled_members  = std::nullopt,
    std::optional<json> await_started_at = std::nullopt,
    std::string         branch_name      = "main") {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence,
        fixture.bundle_value.id(),
        ordinal,
        JavaScriptCommand::join(
            "journal:store", "all",
            {JavaScriptCommand::await(
                 "journal:store:await:0",
                 JavaScriptCommand::spawn("journal:store:spawn:0", "child-0", json{{"branch", 0}}),
                 100),
             JavaScriptCommand::call_core("journal:store:core:1", std::move(branch_name),
                                          json{{"branch", 1}})}),
        digest('8'),
        std::move(terminal),
        std::move(settled_members),
        std::move(await_started_at)});
}

CoreCheckpointIdentity command_checkpoint(std::string_view run_id, std::uint64_t ordinal) {
    std::string identity(run_id);
    identity.push_back('\0');
    identity.append("root.javascript." + std::to_string(ordinal));
    identity.push_back('\0');
    identity.append(digest('5'));
    return CoreCheckpointIdentity{
        "main",
        digest('5'),
        program::detail::sha256_identity("program-core-thread/v1", identity),
        "checkpoint-release",
        graph::CHECKPOINT_SCHEMA_VERSION};
}

ProgramTransitionPublication interrupted_release(const Fixture&                      fixture,
                                                 const ProgramTransitionPublication& previous,
                                                 std::uint64_t                       ordinal,
                                                 const ProgramUsage&                 usage,
                                                 const RunBudget&                    released,
                                                 const CoreCheckpointIdentity&       checkpoint,
                                                 bool with_checkpoint_event = true) {
    constexpr std::int64_t timestamp = 30;
    const auto&            old_run   = previous.run_record;
    auto                   journal   = ProgramJournalRecord::create(
        {previous.journal_record.id,
         old_run.run_id(),
         fixture.version_value.id(),
         fixture.bundle_value.id(),
         previous.journal_record.sequence + 1,
         {"root", ContinuationState::Interrupted, 1},
         released,
         {},
         checkpoint,
         timestamp});

    ProgramPendingInputData pending_data;
    pending_data.operation_id         = "root.javascript." + std::to_string(ordinal);
    pending_data.call_id              = "call-1";
    pending_data.kind                 = ProgramPendingInputKind::Input;
    pending_data.result_schema        = json::object();
    pending_data.payload              = json::object();
    pending_data.core_node            = "main";
    pending_data.core_interrupt_value = json::object();
    auto pending_input                = ProgramPendingInput(std::move(pending_data));

    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = old_run.run_id();
    result_data.program_version_id = fixture.version_value.id();
    result_data.bundle_id          = fixture.bundle_value.id();
    result_data.attempt            = 1;
    result_data.usage              = usage;
    result_data.remaining_budget   = released;
    result_data.checkpoint         = checkpoint;
    result_data.interrupt = ProgramInterrupt{"main", json::object(), pending_input, std::nullopt};
    auto result           = ProgramResult::create(std::move(result_data));

    std::vector<ProgramEvent> events;
    if (with_checkpoint_event) {
        events.push_back(event(fixture, old_run.run_id(), old_run.event_sequence() + 1,
                               ProgramEventKind::CheckpointPublished,
                               ProgramCheckpointEvent{checkpoint}, timestamp));
    }
    events.push_back(event(fixture, old_run.run_id(),
                           old_run.event_sequence() + events.size() + 1,
                           ProgramEventKind::Terminal,
                           ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, timestamp));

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
    data.exact_checkpoint    = checkpoint;
    data.pending_input       = pending_input;
    data.terminal_result     = result;
    data.journal_head        = journal.id;
    data.event_sequence      = old_run.event_sequence() + events.size();
    data.effect_sequence     = old_run.effect_sequence();
    data.created_at_ms       = old_run.created_at_ms();
    data.updated_at_ms       = timestamp;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), std::move(events), {}};
}

}  // namespace

TEST(HarnessProgramStoreTest, StrictRecordsRejectMissingAndTamperedIdentityFields) {
    Fixture    fixture;
    const auto artifact_bytes = fixture.artifact.serialize();
    EXPECT_EQ(HarnessProgramArtifactRecord::parse(artifact_bytes).serialize(), artifact_bytes);

    auto missing = without_field(artifact_bytes, "compiler_build_id");
    EXPECT_THROW((void)HarnessProgramArtifactRecord::parse(missing), std::invalid_argument);

    auto tampered         = artifact_bytes;
    tampered["bundle_id"] = digest('9');
    EXPECT_THROW((void)HarnessProgramArtifactRecord::parse(tampered), std::invalid_argument);

    auto initial     = initial_publication(fixture);
    auto wrapped     = HarnessProgramRunRecord::create(fixture.artifact, initial.run_record,
                                                       json{{"status", "running"}});
    auto missing_run = without_field(wrapped.serialize(), "invocation");
    EXPECT_THROW((void)HarnessProgramRunRecord::parse(missing_run), std::invalid_argument);
}

TEST(HarnessProgramStoreTest, FileStoreRejectsDurableReconnectCapability) {
    TempDb directory;
    auto   file = std::make_shared<FileHarnessRecordStore>(directory.path.string() + "-files");
    EXPECT_THROW((void)require_harness_program_adapter_store(file), std::invalid_argument);
    file.reset();
    std::error_code ignored;
    std::filesystem::remove_all(directory.path.string() + "-files", ignored);
}

TEST(HarnessProgramStoreTest, FileStorePersistsLongContentAddressedIdentifiers) {
    TempDb directory;
    const auto root = directory.path.string() + "-long-id-files";
    auto       file = std::make_shared<FileHarnessRecordStore>(root);
    const auto component = [](char value) { return "sha256-" + std::string(64, value); };
    const auto id =
        "artifact-" + component('1') + "-" + component('2') + "-" + component('3');
    const json record{{"artifact_id", id}, {"value", "stored"}};

    file->save_artifact(id, record);
    EXPECT_EQ(file->load_artifact(id), record);

    file.reset();
    std::error_code ignored;
#ifdef _WIN32
    const auto absolute_root =
        std::filesystem::absolute(std::filesystem::path(root)).lexically_normal();
    std::filesystem::remove_all(std::filesystem::path(LR"(\\?\)" + absolute_root.native()),
                                ignored);
#else
    std::filesystem::remove_all(root, ignored);
#endif
}

TEST(HarnessProgramStoreTest, SqliteReopensExactOwnerBoundRunAndLegacyRowsStillWork) {
    TempDb  db;
    Fixture fixture;
    auto    initial = initial_publication(fixture);
    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        EXPECT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::AlreadyPresent);

        store->save_artifact("legacy-artifact", json{{"artifact_id", "legacy-artifact"}});
        const json legacy_run{{"run_id", "legacy-run"},        {"artifact_id", "legacy-artifact"},
                              {"revision_digest", "revision"}, {"protocol_version", "v1"},
                              {"profile", "default"},          {"status", "completed"}};
        store->save_run("legacy-run", legacy_run);
        store->append_event(json{{"run_id", "legacy-run"},
                                 {"artifact_id", "legacy-artifact"},
                                 {"revision_digest", "revision"},
                                 {"protocol_version", "v1"},
                                 {"profile", "default"},
                                 {"event_type", "completed"},
                                 {"payload", json{{"ok", true}}}});
    }
    {
        auto       store      = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        auto       capability = require_harness_program_adapter_store(store);
        const auto resolved   = capability->resolve_program_run(fixture.artifact.owner_scope(),
                                                                initial.run_record.run_id());
        ASSERT_TRUE(resolved);
        EXPECT_EQ(resolved->run_record().serialize_canonical(),
                  initial.run_record.serialize_canonical());
        EXPECT_FALSE(capability->resolve_program_run("other-owner", "run-one"));

        HarnessBoundedProgramStore bounded(
            store, fixture.artifact.artifact_id(), fixture.artifact.owner_scope(),
            fixture.artifact.invocation_template(), fixture.artifact.projection());
        const auto artifact = bounded.load_artifact();
        ASSERT_TRUE(artifact);
        TransitionStoreHandle transitions = capability->bind_program_transitions(*artifact);
        ASSERT_TRUE(transitions->load(fixture.artifact.owner_scope(), "run-one"));
        ASSERT_TRUE(transitions->latest(fixture.artifact.owner_scope(), "run-one"));
        EXPECT_EQ(transitions->load_events(fixture.artifact.owner_scope(), "run-one").size(), 1U);
        HarnessBoundedProgramJournal journal(transitions, fixture.artifact.owner_scope());
        ASSERT_TRUE(journal.latest("run-one"));
        EXPECT_EQ(journal.compare_append({}, initial.journal_record),
                  JournalAppendResult::AlreadyPresent);
        EXPECT_EQ(journal.compare_append(digest('9'), initial.journal_record),
                  JournalAppendResult::Conflict);

        const auto target_artifact = HarnessProgramArtifactRecord::create(
            "artifact-two", fixture.artifact.owner_scope(), fixture.bundle_value,
            fixture.version_value,
            HarnessInvocationTemplate{json{{"request", "hello"}}, budget()},
            json{{"status", "queued"}});
        HarnessBoundedProgramStore target_bounded(
            store, target_artifact.artifact_id(), target_artifact.owner_scope(),
            target_artifact.invocation_template(), target_artifact.projection());
        target_bounded.publish_admitted_sync(fixture.bundle_value, fixture.version_value);
        TransitionStoreHandle target_transitions = capability->bind_program_transitions(target_artifact);
        EXPECT_TRUE(target_transitions->load(fixture.artifact.owner_scope(), "run-one"));

        ASSERT_TRUE(store->load_run("legacy-run"));
        EXPECT_EQ(store->list_events("legacy-run").size(), 1U);
    }
}

TEST(HarnessProgramStoreTest, SqliteContextPublicationRollsBackReopensAndRejectsTampering) {
    TempDb db;
    Fixture fixture;
    auto publication = initial_publication(fixture);
    publication.context_publication = context_publication(publication.run_record.run_id(), 1);

    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        store->fail_next_program_transition_for_testing(
            SqliteHarnessProgramFaultPoint::AfterContextWrite);
        EXPECT_THROW((void)transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, publication),
                     std::runtime_error);
        EXPECT_FALSE(transitions->load(fixture.artifact.owner_scope(), publication.run_record.run_id()));
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, publication),
                  ProgramTransitionPublishResult::Published);
    }

    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = require_harness_program_adapter_store(store)
                               ->bind_program_transitions(fixture.artifact);
        const auto contexts = transitions->load_context_publications(
            fixture.artifact.owner_scope(), publication.run_record.run_id());
        ASSERT_EQ(contexts.size(), 1U);
        EXPECT_EQ(contexts.front().epoch.id(), publication.context_publication->epoch.id());
        EXPECT_TRUE(transitions->load_context_publications(
            fixture.artifact.owner_scope(), publication.run_record.run_id(), 1).empty());
    }

    sqlite_exec(db.path,
                "UPDATE neograph_harness_program_context_publications SET sequence=2;");
    auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
    TransitionStoreHandle transitions = require_harness_program_adapter_store(store)
                           ->bind_program_transitions(fixture.artifact);
    EXPECT_THROW((void)transitions->load_context_publications(
                     fixture.artifact.owner_scope(), publication.run_record.run_id()),
                 std::invalid_argument);
}

// A stored context chain that does not start at its first epoch is corrupt. Reading it throws, and so does any later
// publication of the run, which reads the chain first; the SQLite and PostgreSQL transition stores answer such a
// publication with a Conflict instead.
TEST(HarnessProgramStoreTest, SqliteStoredContextChainWithoutItsFirstEpochThrowsOnReadAndOnPublish) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    auto initial = initial_publication(fixture);
    initial.context_publication = context_publication(initial.run_record.run_id(), 1);
    ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(transitions->load_context_publications(fixture.artifact.owner_scope(),
                                                     initial.run_record.run_id()).size(), 1U);

    const auto skipped = context_publication(initial.run_record.run_id(), 3, digest('e'));
    const auto bytes   = neograph::program::detail::canonical_json_bytes(json{
        {"artifacts", json::array()},
        {"assembly_receipt", neograph::program::detail::parse_json_strict(skipped.assembly_receipt.serialize_canonical())},
        {"epoch", neograph::program::detail::parse_json_strict(skipped.epoch.serialize_canonical())}});
    sqlite_exec(db.path, ("UPDATE neograph_harness_program_context_publications SET sequence=3, "
                          "record_json='" + bytes + "';").c_str());

    EXPECT_THROW((void)transitions->load_context_publications(fixture.artifact.owner_scope(),
                                                              initial.run_record.run_id()),
                 std::invalid_argument);
    EXPECT_THROW((void)transitions->compare_publish(fixture.artifact.owner_scope(),
                                                    initial.journal_record.id, 1,
                                                    publication_with_effect(fixture, initial)),
                 std::invalid_argument);
}

TEST(HarnessProgramStoreTest, SqliteRejectsReceiptlessSuccessorAcrossReconnect) {
    TempDb  db;
    Fixture fixture;
    auto       source      = initial_lineage_publication(fixture, "lineage-source");
    const auto lineage_id  = source.run_lineage->lineage_id();
    const auto head_one_id = source.run_lineage->id();

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, source),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(transitions->load_lineage(fixture.artifact.owner_scope(), lineage_id));
        EXPECT_FALSE(transitions->load_lineage("tenant-other", lineage_id));
    }

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle transitions = require_harness_program_adapter_store(store)
                               ->bind_program_transitions(fixture.artifact);
        const auto previous = transitions->load_lineage(fixture.artifact.owner_scope(), lineage_id);
        ASSERT_TRUE(previous);
        ASSERT_EQ(previous->id(), head_one_id);
        ASSERT_TRUE(transitions->load_generation(fixture.artifact.owner_scope(), lineage_id, 1));

        auto successor = initial_publication(fixture, "lineage-successor");
        attach_successor_lineage(successor, *previous);
        EXPECT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, successor),
                   ProgramTransitionPublishResult::Conflict);
        EXPECT_FALSE(transitions->load(fixture.artifact.owner_scope(), "lineage-successor"));
    }

    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = require_harness_program_adapter_store(reopened)
                           ->bind_program_transitions(fixture.artifact);
    const auto head = transitions->load_lineage(fixture.artifact.owner_scope(), lineage_id);
    ASSERT_TRUE(head);
    EXPECT_EQ(head->id(), head_one_id);
    EXPECT_EQ(head->active_generation(), 1U);
    EXPECT_EQ(head->active_generation_id(), source.run_generation->id());
    EXPECT_EQ(head->active_journal_head(), source.journal_record.id);
    EXPECT_EQ(transitions
                  ->load_run_lineage(fixture.artifact.owner_scope(), "lineage-source")
                  ->id(),
              head_one_id);
    EXPECT_FALSE(transitions->load_run_lineage(fixture.artifact.owner_scope(),
                                               "lineage-successor"));
    ASSERT_TRUE(transitions->load_lineage_head(fixture.artifact.owner_scope(), lineage_id,
                                               head_one_id));
    const auto generation_one =
        transitions->load_generation(fixture.artifact.owner_scope(), lineage_id, 1);
    const auto generation_two =
        transitions->load_generation(fixture.artifact.owner_scope(), lineage_id, 2);
    ASSERT_TRUE(generation_one);
    EXPECT_EQ(generation_one->id(), source.run_generation->id());
    EXPECT_FALSE(generation_two);
}

TEST(HarnessProgramStoreTest, SqliteReplacementFaultRollsBackAndReceiptSurvivesReconnect) {
    TempDb  db;
    Fixture source_fixture;
    Fixture target_fixture;
    const json handoff{{"cursor", 7}, {"state", "ready"}};
    const json input{{"handoff", handoff}, {"previous_run_id", "lineage-source"}};
    target_fixture.bundle_value = bundle(target_fixture.registry_value, 'a', 'b');
    target_fixture.version_value = ProgramVersion(ProgramVersionData(
        target_fixture.bundle_value.id(), target_fixture.profile_value,
        target_fixture.policy_value, {}, target_fixture.policy_value.owner_scope(),
        CoreMaterializationReceipt{"persist-compiler/v1",
                                   target_fixture.registry_value.fingerprint(),
                                   target_fixture.bundle_value.core_plan_identities(), {}}));
    target_fixture.artifact = HarnessProgramArtifactRecord::create(
        "artifact-two", target_fixture.policy_value.owner_scope(), target_fixture.bundle_value,
        target_fixture.version_value, HarnessInvocationTemplate{input, budget()},
        json{{"status", "queued"}});

    auto source = initial_lineage_publication(source_fixture, "lineage-source");
    source.commands = replacement_checkpoint_entries(source_fixture, handoff);
    const auto lineage_id = source.run_lineage->lineage_id();
    const auto successor_budget = program_replacement_remaining_budget(
        source.run_record, *source.run_lineage, 40);
    auto target =
        initial_publication(target_fixture, "lineage-successor", successor_budget, 40);
    attach_replacement_successor(target, *source.run_lineage, *source.run_generation,
                                 source.run_record, source.commands.back());
    const auto target_generation_id = target.run_generation->id();
    const auto receipt_id = target.run_generation->replacement_receipt()->id();

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle source_transitions = persist_and_bind(store, source_fixture);
        ASSERT_EQ(source_transitions->compare_publish(source_fixture.artifact.owner_scope(), {}, 1,
                                                      source),
                  ProgramTransitionPublishResult::Published);
        TransitionStoreHandle target_transitions = persist_and_bind(store, target_fixture);
        EXPECT_FALSE(source_transitions->process_coordination_key().empty());
        EXPECT_EQ(source_transitions->process_coordination_key(),
                  target_transitions->process_coordination_key());
        store->fail_next_program_transition_for_testing(
            SqliteHarnessProgramFaultPoint::AfterRunWrite);
        EXPECT_THROW((void)target_transitions->compare_publish(
                         target_fixture.artifact.owner_scope(), {}, 1, target),
                      std::runtime_error);
    }

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = require_harness_program_adapter_store(store)
                               ->bind_program_transitions(target_fixture.artifact);
        EXPECT_FALSE(
            transitions->load(target_fixture.artifact.owner_scope(), "lineage-successor"));
        EXPECT_FALSE(transitions->load_generation(target_fixture.artifact.owner_scope(),
                                                   lineage_id, 2));
        EXPECT_FALSE(transitions->load_generation_initial_publication(
            target_fixture.artifact.owner_scope(), lineage_id, 2));
        const auto old_head =
            transitions->load_lineage(target_fixture.artifact.owner_scope(), lineage_id);
        ASSERT_TRUE(old_head);
        EXPECT_EQ(old_head->id(), source.run_lineage->id());
        ASSERT_EQ(transitions->compare_publish(target_fixture.artifact.owner_scope(), {}, 1, target),
                  ProgramTransitionPublishResult::Published);
    }

    sqlite_exec(db.path,
                "DELETE FROM neograph_harness_program_generation_publications; "
                "UPDATE neograph_harness_schema SET version=6 WHERE singleton=1;");

    auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = require_harness_program_adapter_store(store)
                           ->bind_program_transitions(target_fixture.artifact);
    const auto head =
        transitions->load_lineage(target_fixture.artifact.owner_scope(), lineage_id);
    ASSERT_TRUE(head);
    EXPECT_EQ(head->active_generation(), 2U);
    EXPECT_EQ(head->active_generation_id(), target_generation_id);
    const auto generation =
        transitions->load_generation(target_fixture.artifact.owner_scope(), lineage_id, 2);
    ASSERT_TRUE(generation);
    ASSERT_TRUE(generation->replacement_receipt());
    EXPECT_EQ(generation->replacement_receipt()->id(), receipt_id);
    EXPECT_EQ(transitions
                  ->load_run_lineage(target_fixture.artifact.owner_scope(), "lineage-source")
                  ->id(),
              head->id());
    EXPECT_EQ(transitions
                  ->load_run_lineage(target_fixture.artifact.owner_scope(), "lineage-successor")
                  ->id(),
              head->id());
    EXPECT_EQ(transitions
                  ->load(target_fixture.artifact.owner_scope(), "lineage-successor")
                  ->remaining_budget(),
              successor_budget);
    const auto source_initial = transitions->load_generation_initial_publication(
        target_fixture.artifact.owner_scope(), lineage_id, 1);
    const auto target_initial = transitions->load_generation_initial_publication(
        target_fixture.artifact.owner_scope(), lineage_id, 2);
    ASSERT_TRUE(source_initial);
    ASSERT_TRUE(target_initial);
    EXPECT_EQ(source_initial->run_record.id(), source.run_record.id());
    EXPECT_EQ(target_initial->run_record.id(), target.run_record.id());
    const auto chain = inspect_program_replacement_chain(
        *transitions, target_fixture.artifact.owner_scope(), "lineage-source");
    ASSERT_EQ(chain.replacements().size(), 1U);
    EXPECT_EQ(chain.replacements().front().target_generation().id(), target_generation_id);
}

TEST(HarnessProgramStoreTest, SqliteReplacementRejectsMissingPredecessorArtifact) {
    TempDb  db;
    Fixture source_fixture;
    Fixture target_fixture;
    const json handoff{{"cursor", 8}, {"state", "ready"}};
    const json input{{"handoff", handoff}, {"previous_run_id", "lineage-source"}};
    target_fixture.bundle_value = bundle(target_fixture.registry_value, 'a', 'b');
    target_fixture.version_value = ProgramVersion(ProgramVersionData(
        target_fixture.bundle_value.id(), target_fixture.profile_value,
        target_fixture.policy_value, {}, target_fixture.policy_value.owner_scope(),
        CoreMaterializationReceipt{"persist-compiler/v1",
                                   target_fixture.registry_value.fingerprint(),
                                   target_fixture.bundle_value.core_plan_identities(), {}}));
    target_fixture.artifact = HarnessProgramArtifactRecord::create(
        "artifact-two", target_fixture.policy_value.owner_scope(), target_fixture.bundle_value,
        target_fixture.version_value, HarnessInvocationTemplate{input, budget()},
        json{{"status", "queued"}});

    auto source = initial_lineage_publication(source_fixture, "lineage-source");
    source.commands = replacement_checkpoint_entries(source_fixture, handoff);
    const auto successor_budget = program_replacement_remaining_budget(
        source.run_record, *source.run_lineage, 40);
    auto target = initial_publication(target_fixture, "lineage-successor", successor_budget, 40);
    attach_replacement_successor(target, *source.run_lineage, *source.run_generation,
                                 source.run_record, source.commands.back());

    auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle source_transitions = persist_and_bind(store, source_fixture);
    ASSERT_EQ(source_transitions->compare_publish(source_fixture.artifact.owner_scope(), {}, 1, source),
              ProgramTransitionPublishResult::Published);
    TransitionStoreHandle target_transitions = persist_and_bind(store, target_fixture);
    sqlite_exec(db.path,
                "PRAGMA foreign_keys=OFF; DELETE FROM neograph_harness_artifacts "
                "WHERE artifact_id='artifact-one';");

    EXPECT_THROW((void)target_transitions->compare_publish(
                     target_fixture.artifact.owner_scope(), {}, 1, target),
                 std::invalid_argument);
    EXPECT_FALSE(
        target_transitions->load_generation(target_fixture.artifact.owner_scope(),
                                            source.run_lineage->lineage_id(), 2));
    const auto head = target_transitions->load_lineage(target_fixture.artifact.owner_scope(),
                                                       source.run_lineage->lineage_id());
    ASSERT_TRUE(head);
    EXPECT_EQ(head->id(), source.run_lineage->id());
}

TEST(HarnessProgramStoreTest, SqliteForkAtomicallyDebitsSourceAndCreatesTargetLineage) {
    TempDb  db;
    Fixture fixture;
    auto    source_start = initial_lineage_publication(fixture, "fork-source");
    source_start.context_publication = context_publication("fork-source", 1);
    std::string source_lineage_id;
    std::string debited_source_head_id;
    std::string target_lineage_id;
    RunBudget   expected_source_budget;

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, source_start),
                  ProgramTransitionPublishResult::Published);
        auto source = publication_with_effect(fixture, source_start);
        source.context_publication.reset();
        attach_same_generation_lineage(source, *source_start.run_lineage);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(),
                                               source_start.journal_record.id, 1, source),
                  ProgramTransitionPublishResult::Published);

        // The fork takes the whole of every amount the source had; its
        // max_concurrency is a limit the source keeps (#414).
        RunBudget debited_source;
        debited_source.max_concurrency = source.run_lineage->remaining_budget().max_concurrency;
        expected_source_budget         = debited_source;

        auto dropped = initial_publication(fixture, "fork-dropped-pending");
        attach_fork_receipt(dropped, source.run_record, false);
        dropped.migration_plan =
            MigrationPlan::create(MigrationPlanData{fixture.version_value.id(),
                                                    fixture.version_value.id(),
                                                    fixture.artifact.owner_scope(),
                                                    MigrationCompatibility::ForkCompatible,
                                                    {},
                                                    {},
                                                    {}});
        attach_initial_lineage(dropped);
        dropped.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            source.run_lineage->owner_scope(), source.run_lineage->lineage_id(),
            source.run_lineage->root_run_id(), source.run_lineage->active_generation(),
            source.run_lineage->active_generation_id(), source.run_lineage->active_run_record_id(),
            source.run_lineage->active_journal_head(), debited_source,
            source.run_lineage->inflight_reservation(), source.run_lineage->id(),
            source.run_lineage->created_at_ms(), dropped.run_record.updated_at_ms(),
            source.run_lineage->committed_descendant_budget()});
        EXPECT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, dropped),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_FALSE(transitions->load(fixture.artifact.owner_scope(), "fork-dropped-pending"));

        auto target = initial_publication(fixture, "fork-target");
        target.context_publication = context_publication("fork-target", 1);
        attach_fork_receipt(target, source.run_record);
        target.migration_plan = MigrationPlan::create(MigrationPlanData{
            fixture.version_value.id(), fixture.version_value.id(),
            fixture.artifact.owner_scope(), MigrationCompatibility::ForkCompatible, {}, {}, {}});
        attach_initial_lineage(target);
        target.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            source.run_lineage->owner_scope(), source.run_lineage->lineage_id(),
            source.run_lineage->root_run_id(), source.run_lineage->active_generation(),
            source.run_lineage->active_generation_id(),
            source.run_lineage->active_run_record_id(), source.run_lineage->active_journal_head(),
            debited_source, source.run_lineage->inflight_reservation(), source.run_lineage->id(),
            source.run_lineage->created_at_ms(), target.run_record.updated_at_ms(),
            source.run_lineage->committed_descendant_budget()});

        source_lineage_id      = source.run_lineage->lineage_id();
        debited_source_head_id = target.fork_source_lineage->id();
        target_lineage_id      = target.run_lineage->lineage_id();
        ASSERT_NE(source_lineage_id, target_lineage_id);
        store->fail_next_program_transition_for_testing(
            SqliteHarnessProgramFaultPoint::AfterRunWrite);
        EXPECT_THROW((void)transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, target),
                     std::runtime_error);
        EXPECT_FALSE(transitions->load(fixture.artifact.owner_scope(), "fork-target"));
        EXPECT_EQ(transitions
                      ->load_run_lineage(fixture.artifact.owner_scope(), "fork-source")
                      ->id(),
                  source.run_lineage->id());
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, target),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, target),
                  ProgramTransitionPublishResult::AlreadyPresent);
    }

    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
    TransitionStoreHandle transitions = require_harness_program_adapter_store(reopened)
                           ->bind_program_transitions(fixture.artifact);
    const auto source =
        transitions->load_run_lineage(fixture.artifact.owner_scope(), "fork-source");
    const auto target =
        transitions->load_run_lineage(fixture.artifact.owner_scope(), "fork-target");
    ASSERT_TRUE(source);
    ASSERT_TRUE(target);
    EXPECT_EQ(source->lineage_id(), source_lineage_id);
    EXPECT_EQ(source->id(), debited_source_head_id);
    EXPECT_EQ(source->remaining_budget(), expected_source_budget);
    EXPECT_EQ(target->lineage_id(), target_lineage_id);
    EXPECT_NE(source->lineage_id(), target->lineage_id());
    EXPECT_EQ(source->active_generation(), 1U);
    EXPECT_EQ(target->active_generation(), 1U);
    const auto target_contexts = transitions->load_context_publications(
        fixture.artifact.owner_scope(), "fork-target");
    ASSERT_EQ(target_contexts.size(), 1U);
    EXPECT_EQ(target_contexts.front().epoch.run_id(), "fork-target");
    ASSERT_TRUE(transitions->load_migration_plan(fixture.artifact.owner_scope(), "fork-target"));
}
TEST(HarnessProgramStoreTest, SqliteReopenSurvivesNewProcessExec) {
#if !defined(__linux__)
    GTEST_SKIP() << "The exec-based SQLite restart proof is Linux-only";
#else
    if (const auto* child_db = std::getenv("NEOGRAPH_SQLITE_REOPEN_DB")) {
        Fixture fixture;
        auto    store = std::make_shared<SqliteHarnessRecordStore>(child_db);
        auto    capability = require_harness_program_adapter_store(store);
        const auto resolved =
            capability->resolve_program_run(fixture.artifact.owner_scope(), "run-exec");
        ASSERT_TRUE(resolved);
        EXPECT_EQ(resolved->run_record().run_id(), "run-exec");
        TransitionStoreHandle transitions = capability->bind_program_transitions(fixture.artifact);
        ASSERT_TRUE(transitions->load(fixture.artifact.owner_scope(), "run-exec"));
        EXPECT_EQ(transitions->load_events(fixture.artifact.owner_scope(), "run-exec").size(), 1U);
        return;
    }

    TempDb  db;
    Fixture fixture;
    auto    initial = initial_publication(fixture, "run-exec");
    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
    }

    const auto quote_shell = [](std::string value) {
        std::string quoted = "'";
        for (const char character : value) {
            if (character == '\'') quoted += "'\\''";
            else quoted += character;
        }
        quoted += '\'';
        return quoted;
    };
    const auto executable = std::filesystem::read_symlink("/proc/self/exe").string();

    const auto command =
        "/usr/bin/env NEOGRAPH_SQLITE_REOPEN_DB=" + quote_shell(db.path.string()) +
        " NEOGRAPH_SQLITE_REOPEN_CHILD=1 " + quote_shell(executable) + " "
        "--gtest_color=no "
        "--gtest_filter=HarnessProgramStoreTest.SqliteReopenSurvivesNewProcessExec";
    EXPECT_EQ(std::system(command.c_str()), 0);
#endif
}

TEST(HarnessProgramStoreTest, SqliteCrashDuringTransitionReopensWithCommittedPrefix) {
#if !defined(__linux__)
    GTEST_SKIP() << "The SIGKILL SQLite crash proof is Linux-only";
#else
    if (const auto* child_db = std::getenv("NEOGRAPH_SQLITE_CRASH_DB")) {
        Fixture fixture;
        auto    store = std::make_shared<SqliteHarnessRecordStore>(child_db, v2_options());
        TransitionStoreHandle    transitions = persist_and_bind(store, fixture);
        const auto initial = initial_publication(fixture, "run-crash");
        auto terminal = terminal_publication(
            fixture, initial, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        store->crash_next_program_transition_for_testing(
            SqliteHarnessProgramFaultPoint::AfterEventWrite);
        const auto before = transitions->load(fixture.artifact.owner_scope(), "run-crash");
        ASSERT_TRUE(before);
        ASSERT_EQ(before->journal_head(), initial.journal_record.id);
        const auto result = transitions->compare_publish(
            fixture.artifact.owner_scope(), initial.journal_record.id, 1, std::move(terminal));
        ASSERT_EQ(result, ProgramTransitionPublishResult::Published);
        FAIL() << "SIGKILL crash hook returned";
    }

    TempDb  db;
    Fixture fixture;
    const auto initial = initial_publication(fixture, "run-crash");
    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
    }

    const auto quote_shell = [](std::string value) {
        std::string quoted = "'";
        for (const char character : value) {
            if (character == '\'') quoted += "'\\''";
            else quoted += character;
        }
        quoted += '\'';
        return quoted;
    };
    const auto executable = std::filesystem::read_symlink("/proc/self/exe").string();
    const auto command = "/usr/bin/env NEOGRAPH_SQLITE_CRASH_DB=" + quote_shell(db.path.string()) +
                         " " + quote_shell(executable) +
                         " --gtest_color=no "
                         "--gtest_filter=HarnessProgramStoreTest."
                         "SqliteCrashDuringTransitionReopensWithCommittedPrefix";
    const int status = std::system(command.c_str());
    ASSERT_NE(status, -1);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 128 + SIGKILL);

    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
    TransitionStoreHandle transitions = persist_and_bind(reopened, fixture);
    const auto latest = transitions->latest(fixture.artifact.owner_scope(), "run-crash");
    ASSERT_TRUE(latest);
    EXPECT_EQ(latest->id, initial.journal_record.id);
    EXPECT_FALSE(transitions->load(fixture.artifact.owner_scope(), "run-crash")
                     ->terminal_result());
    EXPECT_EQ(transitions->load_events(fixture.artifact.owner_scope(), "run-crash").size(), 1U);

    EXPECT_EQ(transitions->compare_publish(
                  fixture.artifact.owner_scope(), initial.journal_record.id, 1,
                  terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                       ContinuationState::Completed, 20)),
              ProgramTransitionPublishResult::Published);
    ASSERT_TRUE(transitions->load(fixture.artifact.owner_scope(), "run-crash")->terminal_result());
#endif
}

TEST(HarnessProgramStoreTest, SqliteProgramTransitionsEnforceOwnerScope) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle    transitions = persist_and_bind(store, fixture);
    auto    initial     = initial_publication(fixture);

    ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);

    // A run ID is only meaningful inside its admitted owner scope. Wrong-owner
    // reads must be indistinguishable from absence, and publication must not
    // cross the owner boundary.
    EXPECT_FALSE(transitions->load("tenant-other", "run-one").has_value());
    EXPECT_FALSE(transitions->latest("tenant-other", "run-one").has_value());
    EXPECT_TRUE(transitions->load_events("tenant-other", "run-one").empty());
    EXPECT_TRUE(transitions->load_effects("tenant-other", "run-one").empty());
    EXPECT_EQ(transitions->compare_publish("tenant-other", {}, 1, initial),
              ProgramTransitionPublishResult::Conflict);
}

TEST(HarnessProgramStoreTest, SqliteCommandlessRunningCheckpointRequiresHostEvidence) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle    transitions = persist_and_bind(store, fixture);
    auto    initial     = initial_lineage_publication(fixture);
    ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    const auto lineage = transitions->load_run_lineage(
        fixture.artifact.owner_scope(), initial.run_record.run_id());
    ASSERT_TRUE(lineage);

    EXPECT_EQ(transitions->compare_publish(
                  fixture.artifact.owner_scope(), initial.journal_record.id, 1,
                  commandless_running_checkpoint_publication(fixture, initial, *lineage)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(transitions->latest(fixture.artifact.owner_scope(),
                                  initial.run_record.run_id())
                  ->id,
              initial.journal_record.id);
}

// The limits of a publication's text bind the Harness store as they bind every transition store: a publication over a
// stored document's nesting limit raises the typed limit error, never a Conflict, and nothing is stored.
namespace {
json nested_input(std::size_t levels) {
    std::string text(levels, '[');
    text += "1";
    text += std::string(levels, ']');
    return json::parse(text, levels + 1);
}

ProgramTransitionPublication lineage_publication_with_input(const Fixture& fixture, const json& input) {
    auto publication = initial_publication(fixture, "run-one", budget(), 10, input);
    attach_initial_lineage(publication);
    return publication;
}

// The deepest input whose first publication the writer accepts.
std::size_t deepest_accepted_input(const Fixture& fixture) {
    const auto accepts = [&](std::size_t levels) {
        try {
            (void)lineage_publication_with_input(fixture, nested_input(levels)).serialize_canonical();
            return true;
        } catch (const std::invalid_argument&) {
            return false;
        }
    };
    std::size_t low = 1, high = 2 * neograph::detail::MAX_JSON_DEPTH;
    while (high - low > 1) {
        const std::size_t middle = low + (high - low) / 2;
        (accepts(middle) ? low : high) = middle;
    }
    return low;
}

template <class Fn>
void expect_depth_limit(Fn&& fn) {
    try {
        fn();
        ADD_FAILURE() << "expected the typed depth limit";
    } catch (const neograph::detail::JsonLimitExceeded& limit) {
        EXPECT_EQ(limit.limit(), neograph::detail::JsonLimit::Depth);
    } catch (const std::exception& error) {
        ADD_FAILURE() << "expected the typed depth limit, caught: " << error.what();
    }
}
}  // namespace

TEST(HarnessProgramStoreTest, SqliteFirstPublicationOverTheDepthLimitRaisesTheTypedLimitAndStoresNothing) {
    TempDb                db;
    Fixture               fixture;
    auto                  store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto&           owner       = fixture.artifact.owner_scope();
    const auto over = lineage_publication_with_input(fixture, nested_input(deepest_accepted_input(fixture) + 1));
    {
        SCOPED_TRACE("the publication's text");
        expect_depth_limit([&] { (void)over.serialize_canonical(); });
    }
    {
        SCOPED_TRACE("the store's answer");
        expect_depth_limit([&] { (void)transitions->compare_publish(owner, {}, 1, over); });
    }
    EXPECT_FALSE(transitions->load(owner, "run-one").has_value());
    EXPECT_FALSE(transitions->latest(owner, "run-one").has_value());
}

// A publication whose records each fit but whose assembled text exceeds the byte limit (the same content in the run's
// input and in a command's arguments) is refused with the typed byte limit, and nothing is stored.
TEST(HarnessProgramStoreTest, SqlitePublicationWhosePartsTogetherExceedTheByteLimitRaisesTheTypedLimit) {
    TempDb                db;
    Fixture               fixture;
    auto                  store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto&           owner       = fixture.artifact.owner_scope();
    const json            half(std::string(neograph::detail::MAX_JSON_BYTES / 2 + 1, 'a'));
    auto                  over = lineage_publication_with_input(fixture, half);
    over.commands = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, fixture.bundle_value.id(), 1, JavaScriptCommand::call_core("journal:store", "main", half), digest('8'),
        std::nullopt})};
    try {
        (void)transitions->compare_publish(owner, {}, 1, over);
        ADD_FAILURE() << "expected the typed byte limit";
    } catch (const neograph::detail::JsonLimitExceeded& limit) {
        EXPECT_EQ(limit.limit(), neograph::detail::JsonLimit::Bytes);
    } catch (const std::exception& error) {
        ADD_FAILURE() << "expected the typed byte limit, caught: " << error.what();
    }
    EXPECT_FALSE(transitions->load(owner, "run-one").has_value());
    EXPECT_FALSE(transitions->latest(owner, "run-one").has_value());
}

TEST(HarnessProgramStoreTest, SqliteLaterPublicationOverTheDepthLimitRaisesTheTypedLimitAndLeavesTheRunUnchanged) {
    TempDb                db;
    Fixture               fixture;
    auto                  store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto&           owner       = fixture.artifact.owner_scope();
    const auto            initial     = initial_lineage_publication(fixture);
    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);
    const auto over = lineage_publication_with_input(fixture, nested_input(deepest_accepted_input(fixture) + 1));
    expect_depth_limit([&] { (void)transitions->compare_publish(owner, initial.journal_record.id, 1, over); });
    const auto run = transitions->load(owner, "run-one");
    ASSERT_TRUE(run.has_value());
    EXPECT_EQ(run->id(), initial.run_record.id());
    const auto latest = transitions->latest(owner, "run-one");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, initial.journal_record.id);
}

TEST(HarnessProgramStoreTest, SqliteExecutionLeasePersistsAndFencesOrdinaryPublication) {
    TempDb db;
    Fixture fixture;
    auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    auto initial = initial_lineage_publication(fixture);
    const auto lease = execution_lease(initial);
    ASSERT_EQ(transitions->compare_publish_execution(
                  fixture.artifact.owner_scope(), {}, 1, initial, std::nullopt, lease),
              ProgramTransitionPublishResult::Published);

    transitions.reset();
    store.reset();
    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    transitions = require_harness_program_adapter_store(reopened)
                      ->bind_program_transitions(fixture.artifact);
    const auto durable_lease = transitions->load_execution_lease(
        fixture.artifact.owner_scope(), initial.run_record.run_id());
    ASSERT_TRUE(durable_lease);
    EXPECT_EQ(durable_lease->id(), lease.id());

    auto terminal = terminal_publication(
        fixture, initial, ProgramTerminalStatus::Completed,
        ContinuationState::Completed, 20);
    attach_same_generation_lineage(terminal, *initial.run_lineage);
    EXPECT_EQ(transitions->compare_publish(
                  fixture.artifact.owner_scope(), initial.journal_record.id, 1, terminal),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(transitions->compare_publish_execution(
                  fixture.artifact.owner_scope(), initial.journal_record.id, 1, terminal,
                  lease, std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(transitions->load_execution_lease(
        fixture.artifact.owner_scope(), initial.run_record.run_id()));
}


TEST(HarnessProgramStoreTest, SqlitePublishesAnInitiallyAmbiguousEffect) {
    TempDb db;
    Fixture fixture;
    auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto initial = initial_publication(fixture);
    ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    const auto ambiguous = publication_with_effect(fixture, initial, true);
    ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(),
                                           initial.journal_record.id, 1, ambiguous),
              ProgramTransitionPublishResult::Published);
    const auto run = transitions->load(fixture.artifact.owner_scope(), "run-one");
    ASSERT_TRUE(run);
    EXPECT_EQ(run->continuation().state, ContinuationState::AmbiguousEffect);
    ASSERT_TRUE(run->pending_effect());
    EXPECT_EQ(run->pending_effect()->state(), ProgramPendingState::Ambiguous);
    const auto effects = transitions->load_effects(fixture.artifact.owner_scope(), "run-one");
    ASSERT_EQ(effects.size(), 1U);
    EXPECT_EQ(effects.front().effect().state(), ProgramPendingState::Ambiguous);
}

TEST(HarnessProgramStoreTest, SqliteLatestKeepsOneSnapshotAcrossConcurrentPublication) {
    TempDb db;
    Fixture fixture;
    auto writer_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle writer = persist_and_bind(writer_store, fixture);
    const auto initial = initial_publication(fixture);
    ASSERT_EQ(writer->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);
    const auto completed = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                                ContinuationState::Completed, 20);

    auto reader_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle reader = reader_store->bind_program_transitions(fixture.artifact);
    {
        // Commit through another WAL connection while latest() holds a run row.
        // The reader must finish on that snapshot, then see the new head on its
        // next call. No sleeps or scheduler luck are needed to hit the race.
        bool published = false;
        reader_store->after_next_program_run_read_for_testing([&] {
            EXPECT_EQ(writer->compare_publish(fixture.artifact.owner_scope(),
                                              initial.journal_record.id, 1, completed),
                      ProgramTransitionPublishResult::Published);
            published = true;
        });
        const auto journal = reader->latest(fixture.artifact.owner_scope(), "run-one");
        ASSERT_TRUE(published);
        ASSERT_TRUE(journal);
        EXPECT_EQ(journal->id, initial.journal_record.id);
    }
    const auto journal = reader->latest(fixture.artifact.owner_scope(), "run-one");
    ASSERT_TRUE(journal);
    EXPECT_EQ(journal->id, completed.journal_record.id);
}

TEST(HarnessProgramStoreTest, SqliteLatestRejectsMissingOrMisboundJournal) {
    for (const auto* mutation : {
             "DELETE FROM neograph_harness_program_journal",
             "UPDATE neograph_harness_program_journal SET owner_scope='different-owner'"}) {
        TempDb db;
        Fixture fixture;
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        const auto initial = initial_publication(fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        EXPECT_FALSE(transitions->latest("different-owner", "run-one"));
        EXPECT_FALSE(transitions->latest(fixture.artifact.owner_scope(), "missing-run"));
        sqlite_exec(db.path, mutation);
        EXPECT_THROW((void)transitions->latest(fixture.artifact.owner_scope(), "run-one"),
                     std::invalid_argument);
    }
}

TEST(HarnessProgramStoreTest, TwoSqliteInstancesHaveOneCasWinnerAndRollbackInvalidBatch) {
    TempDb  db;
    Fixture fixture;
    auto    first_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle    first       = persist_and_bind(first_store, fixture);
    auto    initial     = initial_publication(fixture);
    ASSERT_EQ(first->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
              ProgramTransitionPublishResult::Published);

    auto invalid = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                        ContinuationState::Completed, 15);
    invalid.events.front().sequence = 7;
    EXPECT_EQ(
        first->compare_publish(fixture.artifact.owner_scope(), initial.journal_record.id, 1, invalid),
        ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(first->load_events(fixture.artifact.owner_scope(), "run-one").size(), 1U);
    EXPECT_EQ(first->latest(fixture.artifact.owner_scope(), "run-one")->id,
              initial.journal_record.id);

    auto second_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle second       = require_harness_program_adapter_store(second_store)
                      ->bind_program_transitions(fixture.artifact);
    auto completed = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                          ContinuationState::Completed, 20);
    auto failed    = terminal_publication(fixture, initial, ProgramTerminalStatus::Failed,
                                          ContinuationState::Failed, 21);
    std::barrier ready(3);
    auto         publish = [&](const TransitionStoreHandle& store,
                       ProgramTransitionPublication  value) {
        ready.arrive_and_wait();
        return store->compare_publish(fixture.artifact.owner_scope(), initial.journal_record.id, 1,
                                              std::move(value));
    };
    auto a = std::async(std::launch::async, [&] { return publish(first, completed); });
    auto b = std::async(std::launch::async, [&] { return publish(second, failed); });
    ready.arrive_and_wait();
    const auto result_a = a.get();
    const auto result_b = b.get();
    EXPECT_TRUE((result_a == ProgramTransitionPublishResult::Published &&
                 result_b == ProgramTransitionPublishResult::Conflict) ||
                (result_b == ProgramTransitionPublishResult::Published &&
                 result_a == ProgramTransitionPublishResult::Conflict));

    first.reset();
    second.reset();
    first_store.reset();
    second_store.reset();
    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions =
        require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
    const auto run = transitions->load(fixture.artifact.owner_scope(), "run-one");
    ASSERT_TRUE(run);
    ASSERT_TRUE(run->terminal_result());
    EXPECT_EQ(transitions->load_events(fixture.artifact.owner_scope(), "run-one").size(), 2U);
    EXPECT_EQ(transitions->latest(fixture.artifact.owner_scope(), "run-one")->sequence, 2U);
}

TEST(HarnessProgramStoreTest, SqlitePublicationFaultsRollbackAllRowsAcrossReconnect) {
    Fixture fixture;
    const auto points = {
        SqliteHarnessProgramFaultPoint::AfterBegin,
        SqliteHarnessProgramFaultPoint::AfterRunWrite,
        SqliteHarnessProgramFaultPoint::AfterJournalWrite,
        SqliteHarnessProgramFaultPoint::AfterEventWrite,
        SqliteHarnessProgramFaultPoint::AfterEffectWrite,
        SqliteHarnessProgramFaultPoint::BeforeCommit,
    };

    for (const auto point : points) {
        TempDb db;
        auto   store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        auto initial     = initial_publication(fixture, "run-effect");
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        auto publication = publication_with_effect(fixture, initial);
        store->fail_next_program_transition_for_testing(point);

        EXPECT_THROW(
            (void)transitions->compare_publish(fixture.artifact.owner_scope(),
                                                initial.journal_record.id, 1, publication),
            std::runtime_error);

        transitions.reset();
        store.reset();
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle recovered =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(
                fixture.artifact);
        EXPECT_TRUE(recovered->load(fixture.artifact.owner_scope(), "run-effect"));
        EXPECT_EQ(recovered->latest(fixture.artifact.owner_scope(), "run-effect")->id,
                  initial.journal_record.id);
        EXPECT_EQ(recovered->load_events(fixture.artifact.owner_scope(), "run-effect").size(), 1U);
        EXPECT_TRUE(recovered->load_effects(fixture.artifact.owner_scope(), "run-effect").empty());

        EXPECT_EQ(
            recovered->compare_publish(fixture.artifact.owner_scope(),
                                       initial.journal_record.id, 1, publication),
            ProgramTransitionPublishResult::Published);
        EXPECT_EQ(recovered->load_events(fixture.artifact.owner_scope(), "run-effect").size(), 2U);
        EXPECT_EQ(recovered->load_effects(fixture.artifact.owner_scope(), "run-effect").size(), 1U);
        EXPECT_EQ(
            recovered->compare_publish(fixture.artifact.owner_scope(),
                                       initial.journal_record.id, 1, publication),
            ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(recovered->load_events(fixture.artifact.owner_scope(), "run-effect").size(), 2U);
        EXPECT_EQ(recovered->load_effects(fixture.artifact.owner_scope(), "run-effect").size(), 1U);
    }
}

TEST(HarnessProgramStoreTest, ReopenRejectsTamperAndMissingPublishedOutbox) {
    Fixture fixture;
    {
        TempDb db;
        {
            auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);
            auto initial     = initial_publication(fixture);
            ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                      ProgramTransitionPublishResult::Published);
        }
        sqlite_exec(db.path,
                    "UPDATE neograph_harness_runs SET record_json='{}' "
                    "WHERE program_run_id<>''");
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        EXPECT_THROW((void)reopened->resolve_program_run(fixture.artifact.owner_scope(), "run-one"),
                     std::invalid_argument);
    }
    {
        TempDb db;
        {
            auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);
            auto initial     = initial_publication(fixture);
            ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                      ProgramTransitionPublishResult::Published);
        }
        sqlite_exec(db.path, "DELETE FROM neograph_harness_program_events");
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(
                fixture.artifact);
        EXPECT_THROW((void)transitions->load(fixture.artifact.owner_scope(), "run-one"),
                     std::invalid_argument);
    }
}

TEST(HarnessProgramStoreTest, SqliteDurablyLoadsJavaScriptCommandJournalByOwnerAndSequence) {
    TempDb  db;
    Fixture fixture;
    auto    initial = initial_publication(fixture, "run-command");
    initial.commands.emplace_back(ProgramJavaScriptCommandJournalEntryData{
        .sequence        = 1,
        .bundle_id       = fixture.bundle_value.id(),
        .command_ordinal = 1,
        .command         = JavaScriptCommand::emit("store:command:1", json{{"value", "first"}}),
    });
    const auto expected = initial.commands.front().serialize_canonical();

    {
        auto store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
    }

    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions =
        require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
    const auto commands =
        transitions->load_javascript_commands(fixture.artifact.owner_scope(), "run-command");
    ASSERT_EQ(commands.size(), 1U);
    EXPECT_EQ(commands.front().serialize_canonical(), expected);
    EXPECT_TRUE(
        transitions->load_javascript_commands(fixture.artifact.owner_scope(), "run-command", 1)
            .empty());
    EXPECT_TRUE(transitions->load_javascript_commands("tenant-other", "run-command").empty());
}

// ---- Release of an interrupted callCore reservation & command history append ----

TEST(HarnessProgramStoreTest,
     SqliteReleasesAnInterruptedCallCoreReservationThatCountsAnEarlierCommandsUsage) {
    const auto              granted            = budget();
    constexpr std::uint64_t reservation_wall   = 200;
    constexpr std::uint64_t c1_usage_wall      = 150U;
    constexpr std::uint64_t c2_usage_wall      = 50U;
    const std::uint64_t     whole_wall         = granted.wall_time_ms - c1_usage_wall;
    const std::uint64_t     attempt_usage_wall = c1_usage_wall + c2_usage_wall;
    const auto              run_case           = [&](std::string run_id, std::uint64_t released_wall) {
        for (const std::int64_t format : {2, 3}) {
            SCOPED_TRACE("run_id=" + run_id + ", write_format=" + std::to_string(format));
            TempDb     db;
            Fixture    fixture;
            const auto owner   = fixture.artifact.owner_scope();
            const auto options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
            auto       store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
            ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);

            const auto initial = initial_publication(fixture, run_id, granted, 10);
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                      ProgramTransitionPublishResult::Published);

            auto c1_remaining                   = granted;
            c1_remaining.wall_time_ms           = granted.wall_time_ms - reservation_wall;
            c1_remaining.max_program_operations = granted.max_program_operations - 1;
            RunBudget reservation{};
            reservation.wall_time_ms = reservation_wall;
            const auto c1_pending    = command_publication(
                fixture, initial, call_core_entry(fixture, 1, 1), c1_remaining, reservation, 20);
            ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                      ProgramTransitionPublishResult::Published);

            const json c1_terminal = {{"status", "completed"},
                                      {"usage", json{{"wall_time_ms", c1_usage_wall},
                                                     {"model_tokens", 0U},
                                                     {"monetary_microunits", 0U},
                                                     {"program_operations", 1U},
                                                     {"core_steps", 0U},
                                                     {"peak_concurrency", 0U}}}};
            auto c1_settled                   = granted;
            c1_settled.wall_time_ms           = whole_wall;
            c1_settled.max_program_operations = c1_remaining.max_program_operations;
            const auto c1_completed           = command_publication(
                fixture, c1_pending, call_core_entry(fixture, 2, 1, c1_terminal), c1_settled,
                RunBudget{}, 24);
            ASSERT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, c1_completed),
                      ProgramTransitionPublishResult::Published);

            auto c2_remaining                   = granted;
            c2_remaining.wall_time_ms           = whole_wall - reservation_wall;
            c2_remaining.max_program_operations = c1_settled.max_program_operations;
            const auto c2_pending               = command_publication(
                fixture, c1_completed, call_core_entry(fixture, 3, 2), c2_remaining, reservation, 26);
            ASSERT_EQ(
                transitions->compare_publish(owner, c1_completed.journal_record.id, 1, c2_pending),
                ProgramTransitionPublishResult::Published);

            auto released                   = granted;
            released.wall_time_ms           = released_wall;
            released.max_program_operations = c2_remaining.max_program_operations;
            const ProgramUsage usage{attempt_usage_wall, 0, 0, 0, 0, 0};
            const auto         release = interrupted_release(
                fixture, c2_pending, 2, usage, released, command_checkpoint(run_id, 2));
            EXPECT_EQ(transitions->compare_publish(owner, c2_pending.journal_record.id, 1, release),
                      ProgramTransitionPublishResult::Published);

            transitions.reset();
            store.reset();
            auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
            ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*reopened), format);
            transitions   = require_harness_program_adapter_store(reopened)->bind_program_transitions(
                fixture.artifact);
            const auto latest = transitions->latest(owner, run_id);
            ASSERT_TRUE(latest);
            EXPECT_EQ(latest->remaining_budget, released);
            EXPECT_EQ(latest->inflight_reservation, RunBudget{});
            const auto run = transitions->load(owner, run_id);
            ASSERT_TRUE(run);
            EXPECT_EQ(run->continuation().state, ContinuationState::Interrupted);
            EXPECT_EQ(transitions->load_javascript_commands(owner, run_id).size(), 3U);
        }
    };

    run_case("run-release-two", whole_wall - c2_usage_wall);
    run_case("run-release-two-window", (whole_wall - attempt_usage_wall) + c2_usage_wall);
}

TEST(HarnessProgramStoreTest,
     SqliteReleasesAnInterruptedCallCoreReservationWithTheRetryCeilingLoweredByTheRetriesUsed) {
    constexpr std::uint64_t granted_ceiling  = 5;
    constexpr std::uint64_t retries_used     = 2;
    constexpr std::uint64_t reservation_wall = 200;
    constexpr std::uint64_t call_usage_wall  = 50;
    const std::uint64_t     lowered_ceiling  = granted_ceiling - retries_used;
    const auto              run_case         = [&](std::string run_id, std::uint64_t released_ceiling) {
        for (const std::int64_t format : {2, 3}) {
            SCOPED_TRACE("run_id=" + run_id + ", write_format=" + std::to_string(format));
            TempDb     db;
            Fixture    fixture;
            const auto owner   = fixture.artifact.owner_scope();
            const auto options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
            auto       store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
            ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);

            auto granted             = budget();
            granted.max_node_retries = granted_ceiling;
            const auto initial       = initial_publication(fixture, run_id, granted, 10);
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                      ProgramTransitionPublishResult::Published);

            auto pending_remaining                   = granted;
            pending_remaining.wall_time_ms           = granted.wall_time_ms - reservation_wall;
            pending_remaining.max_program_operations = granted.max_program_operations - 1;
            RunBudget reservation{};
            reservation.wall_time_ms = reservation_wall;
            const auto c1_pending    = command_publication(
                fixture, initial, call_core_entry(fixture, 1, 1), pending_remaining, reservation, 20);
            ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                      ProgramTransitionPublishResult::Published);

            ProgramUsage usage{call_usage_wall, 0, 0, 0, 0, 0};
            usage.node_retries              = retries_used;
            auto released                   = budget();
            released.wall_time_ms           = granted.wall_time_ms - call_usage_wall;
            released.max_program_operations = pending_remaining.max_program_operations;
            released.max_node_retries       = released_ceiling;
            const auto release              = interrupted_release(
                fixture, c1_pending, 1, usage, released, command_checkpoint(run_id, 1));
            EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, release),
                      ProgramTransitionPublishResult::Published);

            transitions.reset();
            store.reset();
            auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
            ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*reopened), format);
            transitions   = require_harness_program_adapter_store(reopened)->bind_program_transitions(
                fixture.artifact);
            const auto latest = transitions->latest(owner, run_id);
            ASSERT_TRUE(latest);
            EXPECT_EQ(latest->remaining_budget, released);
            EXPECT_EQ(latest->remaining_budget.max_node_retries,
                      std::optional<std::uint64_t>(released_ceiling));
            EXPECT_EQ(latest->inflight_reservation, RunBudget{});
        }
    };

    run_case("run-release-retries", lowered_ceiling);
    run_case("run-release-retries-window", (lowered_ceiling + granted_ceiling) / 2);
}

TEST(HarnessProgramStoreTest,
     SqliteStillAcceptsTheExactReleaseOfAnInterruptedCallCoreReservation) {
    for (const std::int64_t format : {2, 3}) {
        SCOPED_TRACE("write_format=" + std::to_string(format));
        TempDb            db;
        Fixture           fixture;
        const auto        owner   = fixture.artifact.owner_scope();
        const std::string run_id  = "run-release-exact";
        const auto        options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        auto              store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);

        const auto initial = initial_publication(fixture, run_id, budget(), 10);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);

        auto pending_remaining                   = budget();
        pending_remaining.wall_time_ms           = 800;
        pending_remaining.max_program_operations = 9;
        RunBudget reservation{};
        reservation.wall_time_ms = 200;
        const auto c1_pending = command_publication(
            fixture, initial, call_core_entry(fixture, 1, 1), pending_remaining, reservation, 20);
        ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        auto released                   = budget();
        released.wall_time_ms           = 950;
        released.max_program_operations = 9;
        const ProgramUsage usage{50, 0, 0, 0, 0, 0};
        const auto         release = interrupted_release(
            fixture, c1_pending, 1, usage, released, command_checkpoint(run_id, 1));
        EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, release),
                  ProgramTransitionPublishResult::Published);

        transitions.reset();
        store.reset();
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*reopened), format);
        transitions   = require_harness_program_adapter_store(reopened)->bind_program_transitions(
            fixture.artifact);
        const auto latest = transitions->latest(owner, run_id);
        ASSERT_TRUE(latest);
        EXPECT_EQ(latest->remaining_budget, released);
        EXPECT_EQ(latest->inflight_reservation, RunBudget{});
        const auto run = transitions->load(owner, run_id);
        ASSERT_TRUE(run);
        EXPECT_EQ(run->continuation().state, ContinuationState::Interrupted);
        EXPECT_EQ(transitions->load_javascript_commands(owner, run_id).size(), 1U);
    }
}

TEST(HarnessProgramStoreTest,
     SqliteRefusesAnInterruptedCallCoreReleaseThatTheSharedRuleRefuses) {
    struct Case {
        const char*                  name;
        std::optional<std::uint64_t> granted_ceiling;
        std::uint64_t                usage_retries;
        std::uint64_t                released_wall;
        std::uint64_t                released_dynamic_compiles;
        std::optional<std::uint64_t> released_ceiling;
        bool                         wrong_thread;
        bool                         with_checkpoint_event;
        bool                         initial_at_release_checkpoint;
    };
    const Case cases[] = {
        {"a-wall-above-whole", std::nullopt, 0, 1001, 1, std::nullopt, false, true, false},
        {"b-wall-below-floor", std::nullopt, 0, 949, 1, std::nullopt, false, true, false},
        {"c-dynamic-compiles-changed", std::nullopt, 0, 950, 0, std::nullopt, false, true, false},
        {"d-sibling-command-thread", std::nullopt, 0, 950, 1, std::nullopt, true, true, false},
        {"e-missing-checkpoint-event", std::nullopt, 0, 950, 1, std::nullopt, false, false, false},
        {"f-ceiling-above-granted", 5, 2, 950, 1, 6, false, true, false},
        {"g-ceiling-below-floor", 5, 2, 950, 1, 2, false, true, false},
        {"h-ceiling-removed", 5, 2, 950, 1, std::nullopt, false, true, false},
        {"i-checkpoint-unchanged", std::nullopt, 0, 950, 1, std::nullopt, false, true, true},
    };
    for (const std::int64_t format : {2, 3}) {
        const auto options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        for (const auto& tc : cases) {
            SCOPED_TRACE(std::string(tc.name) + ", write_format=" + std::to_string(format));
            TempDb            db;
            Fixture           fixture;
            const auto        owner  = fixture.artifact.owner_scope();
            const std::string run_id = std::string("run-refused-") + tc.name;
            auto              store  = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
            ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);

            auto granted             = budget();
            granted.max_node_retries = tc.granted_ceiling;
            const auto initial =
                tc.initial_at_release_checkpoint
                    ? initial_publication_at(fixture, run_id, granted, command_checkpoint(run_id, 1))
                    : initial_publication(fixture, run_id, granted, 10);
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                      ProgramTransitionPublishResult::Published);

            auto pending_remaining                   = granted;
            pending_remaining.wall_time_ms           = 800;
            pending_remaining.max_program_operations = 9;
            RunBudget reservation{};
            reservation.wall_time_ms = 200;
            const auto c1_pending = command_publication(
                fixture, initial, call_core_entry(fixture, 1, 1), pending_remaining, reservation, 20);
            ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                      ProgramTransitionPublishResult::Published);

            ProgramUsage usage{50, 0, 0, 0, 0, 0};
            usage.node_retries = tc.usage_retries;

            auto released                   = budget();
            released.wall_time_ms           = tc.released_wall;
            released.max_program_operations = 9;
            released.max_dynamic_compiles   = tc.released_dynamic_compiles;
            released.max_node_retries       = tc.released_ceiling;

            auto release_checkpoint = command_checkpoint(run_id, 1);
            if (tc.wrong_thread) {
                release_checkpoint.core_thread_id = "sibling-command-thread";
            }
            const auto release = interrupted_release(fixture, c1_pending, 1, usage, released,
                                                     release_checkpoint, tc.with_checkpoint_event);
            EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, release),
                      ProgramTransitionPublishResult::Conflict);

            const auto latest = transitions->latest(owner, run_id);
            ASSERT_TRUE(latest);
            EXPECT_EQ(latest->id, c1_pending.journal_record.id);
            EXPECT_EQ(latest->inflight_reservation, reservation);
        }
    }
}

TEST(HarnessProgramStoreTest, SqliteSettlesACompletedCallCoreReservationExactly) {
    for (const std::int64_t format : {2, 3}) {
        SCOPED_TRACE("write_format=" + std::to_string(format));
        TempDb            db;
        Fixture           fixture;
        const auto        owner   = fixture.artifact.owner_scope();
        const std::string run_id  = "run-settle-completed";
        const auto        options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        auto              store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);

        const auto initial = initial_publication(fixture, run_id, budget(), 10);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);

        auto pending_remaining                   = budget();
        pending_remaining.wall_time_ms           = 800;
        pending_remaining.max_program_operations = 9;
        RunBudget reservation{};
        reservation.wall_time_ms = 200;
        const auto c1_pending = command_publication(
            fixture, initial, call_core_entry(fixture, 1, 1), pending_remaining, reservation, 20);
        ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        const json c1_terminal = {{"status", "completed"},
                                  {"usage", json{{"wall_time_ms", 50U},
                                                 {"model_tokens", 0U},
                                                 {"monetary_microunits", 0U},
                                                 {"program_operations", 1U},
                                                 {"core_steps", 0U},
                                                 {"peak_concurrency", 0U}}}};
        const auto completed_entry = call_core_entry(fixture, 2, 1, c1_terminal);

        auto over_refund                   = budget();
        over_refund.wall_time_ms           = 951;
        over_refund.max_program_operations = 9;
        const auto invalid =
            command_publication(fixture, c1_pending, completed_entry, over_refund, RunBudget{}, 30);
        EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, invalid),
                  ProgramTransitionPublishResult::Conflict);

        auto settled                   = budget();
        settled.wall_time_ms           = 950;
        settled.max_program_operations = 9;
        const auto completed =
            command_publication(fixture, c1_pending, completed_entry, settled, RunBudget{}, 30);
        EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, completed),
                  ProgramTransitionPublishResult::Published);

        transitions.reset();
        store.reset();
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*reopened), format);
        transitions   = require_harness_program_adapter_store(reopened)->bind_program_transitions(
            fixture.artifact);
        const auto latest = transitions->latest(owner, run_id);
        ASSERT_TRUE(latest);
        EXPECT_EQ(latest->remaining_budget, settled);
        EXPECT_EQ(latest->inflight_reservation, RunBudget{});
    }
}

TEST(HarnessProgramStoreTest,
     SqliteAcceptsPendingCommandAwaitStartAndSettledJoinMembersBeforeCompletion) {
    for (const std::int64_t format : {2, 3}) {
        SCOPED_TRACE("write_format=" + std::to_string(format));
        TempDb            db;
        Fixture           fixture;
        const auto        owner   = fixture.artifact.owner_scope();
        const std::string run_id  = "run-command-progress";
        const auto        options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        auto              store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);

        const auto granted = budget();
        const auto initial = initial_publication(fixture, run_id, granted, 10);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);

        auto c1_remaining                   = granted;
        c1_remaining.wall_time_ms           = 800;
        c1_remaining.max_program_operations = 9;
        RunBudget reservation{};
        reservation.wall_time_ms = 200;
        const auto c1_pending = command_publication(
            fixture, initial, call_core_entry(fixture, 1, 1), c1_remaining, reservation, 20);
        ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        const json c1_terminal = {{"status", "completed"},
                                  {"usage", json{{"wall_time_ms", 50U},
                                                 {"model_tokens", 0U},
                                                 {"monetary_microunits", 0U},
                                                 {"program_operations", 1U},
                                                 {"core_steps", 0U},
                                                 {"peak_concurrency", 0U}}}};
        auto c1_settled                   = granted;
        c1_settled.wall_time_ms           = 950;
        c1_settled.max_program_operations = 9;
        const auto c1_completed           = command_publication(
            fixture, c1_pending, call_core_entry(fixture, 2, 1, c1_terminal), c1_settled, RunBudget{},
            24);
        ASSERT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, c1_completed),
                  ProgramTransitionPublishResult::Published);

        auto c2_remaining                   = c1_settled;
        c2_remaining.wall_time_ms           = 750;
        c2_remaining.max_program_operations = 8;
        const auto c2_pending               = command_publication(
            fixture, c1_completed, join_entry(fixture, 3, 2), c2_remaining, reservation, 26);
        ASSERT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1, c2_pending),
                  ProgramTransitionPublishResult::Published);

        const json await_starts    = {{"0", 25}};
        const json settled_members = {
            {"1",
             {{"kind", "settled"},
              {"returned", false},
              {"result", {{"status", "completed"}, {"output", {{"branch", 1}}}}}}}};

        const auto c2_await_started = command_publication(
            fixture, c2_pending, join_entry(fixture, 4, 2, std::nullopt, std::nullopt, await_starts),
            c2_remaining, reservation, 28);
        ASSERT_EQ(transitions->compare_publish(owner, c2_pending.journal_record.id, 1, c2_await_started),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(transitions->compare_publish(owner, c2_pending.journal_record.id, 1, c2_await_started),
                  ProgramTransitionPublishResult::AlreadyPresent);

        const auto c2_settled_member = command_publication(
            fixture, c2_await_started,
            join_entry(fixture, 5, 2, std::nullopt, settled_members, await_starts), c2_remaining,
            reservation, 30);
        ASSERT_EQ(transitions->compare_publish(owner, c2_await_started.journal_record.id, 1,
                                               c2_settled_member),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(transitions->compare_publish(owner, c2_await_started.journal_record.id, 1,
                                               c2_settled_member),
                  ProgramTransitionPublishResult::AlreadyPresent);

        auto c2_settled                   = c1_settled;
        c2_settled.wall_time_ms           = 900;
        c2_settled.max_program_operations = 8;
        const auto c2_completed           = command_publication(
            fixture, c2_settled_member, join_entry(fixture, 6, 2, c1_terminal), c2_settled,
            RunBudget{}, 34);
        ASSERT_EQ(transitions->compare_publish(owner, c2_settled_member.journal_record.id, 1,
                                               c2_completed),
                  ProgramTransitionPublishResult::Published);

        // A pending update on ordinal = 2 may also record settled_members before any await_started_at,
        // both on an incremental publication and in an initial command history.
        {
            const auto s_initial = initial_publication(fixture, "run-settled-only", granted, 10);
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, s_initial),
                      ProgramTransitionPublishResult::Published);
            const auto s_c1_pending = command_publication(
                fixture, s_initial, call_core_entry(fixture, 1, 1), c1_remaining, reservation, 20);
            ASSERT_EQ(transitions->compare_publish(owner, s_initial.journal_record.id, 1, s_c1_pending),
                      ProgramTransitionPublishResult::Published);
            const auto s_c1_completed = command_publication(
                fixture, s_c1_pending, call_core_entry(fixture, 2, 1, c1_terminal), c1_settled,
                RunBudget{}, 24);
            ASSERT_EQ(
                transitions->compare_publish(owner, s_c1_pending.journal_record.id, 1, s_c1_completed),
                ProgramTransitionPublishResult::Published);
            const auto s_c2_pending = command_publication(
                fixture, s_c1_completed, join_entry(fixture, 3, 2), c2_remaining, reservation, 26);
            ASSERT_EQ(transitions->compare_publish(owner, s_c1_completed.journal_record.id, 1,
                                                   s_c2_pending),
                      ProgramTransitionPublishResult::Published);
            const auto s_c2_settled = command_publication(
                fixture, s_c2_pending,
                join_entry(fixture, 4, 2, std::nullopt, settled_members, std::nullopt), c2_remaining,
                reservation, 28);
            ASSERT_EQ(
                transitions->compare_publish(owner, s_c2_pending.journal_record.id, 1, s_c2_settled),
                ProgramTransitionPublishResult::Published);
            const auto s_c2_completed = command_publication(
                fixture, s_c2_settled, join_entry(fixture, 5, 2, c1_terminal), c2_settled, RunBudget{},
                30);
            ASSERT_EQ(
                transitions->compare_publish(owner, s_c2_settled.journal_record.id, 1, s_c2_completed),
                ProgramTransitionPublishResult::Published);

            auto initial_history     = initial_publication(fixture, "run-initial-history", granted, 10);
            initial_history.commands = {
                call_core_entry(fixture, 1, 1),
                call_core_entry(fixture, 2, 1, c1_terminal),
                join_entry(fixture, 3, 2),
                join_entry(fixture, 4, 2, std::nullopt, std::nullopt, await_starts),
                join_entry(fixture, 5, 2, std::nullopt, settled_members, std::nullopt),
                join_entry(fixture, 6, 2, std::nullopt, settled_members, await_starts),
                join_entry(fixture, 7, 2, c1_terminal)};
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial_history),
                      ProgramTransitionPublishResult::Published);
        }

        transitions.reset();
        store.reset();
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*reopened), format);
        transitions   = require_harness_program_adapter_store(reopened)->bind_program_transitions(
            fixture.artifact);
        const auto entries = transitions->load_javascript_commands(owner, run_id);
        ASSERT_EQ(entries.size(), 6U);
        EXPECT_EQ(entries[0].sequence(), 1U);
        EXPECT_TRUE(entries[0].pending());
        EXPECT_EQ(entries[1].sequence(), 2U);
        EXPECT_TRUE(entries[1].completed());
        EXPECT_EQ(entries[2].sequence(), 3U);
        EXPECT_TRUE(entries[2].pending());
        EXPECT_FALSE(entries[2].settled_members());
        EXPECT_FALSE(entries[2].await_started_at());
        EXPECT_EQ(entries[3].sequence(), 4U);
        EXPECT_TRUE(entries[3].pending());
        EXPECT_FALSE(entries[3].settled_members());
        ASSERT_TRUE(entries[3].await_started_at());
        EXPECT_EQ(*entries[3].await_started_at(), await_starts);
        EXPECT_EQ(entries[4].sequence(), 5U);
        EXPECT_TRUE(entries[4].pending());
        ASSERT_TRUE(entries[4].settled_members());
        EXPECT_EQ(*entries[4].settled_members(), settled_members);
        ASSERT_TRUE(entries[4].await_started_at());
        EXPECT_EQ(*entries[4].await_started_at(), await_starts);
        EXPECT_EQ(entries[5].sequence(), 6U);
        EXPECT_TRUE(entries[5].completed());
        EXPECT_FALSE(entries[5].settled_members());
        EXPECT_FALSE(entries[5].await_started_at());
    }
}

TEST(HarnessProgramStoreTest,
     SqliteRefusesANewCommandCoordinateThatAlreadyCarriesAwaitStartOrSettledMembers) {
    for (const std::int64_t format : {2, 3}) {
        SCOPED_TRACE("write_format=" + std::to_string(format));
        TempDb                db;
        Fixture               fixture;
        const auto            owner   = fixture.artifact.owner_scope();
        const auto            options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        auto                  store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);

        // (a) Initial publication with a new coordinate carrying await_started_at or settled_members.
        auto initial_with_await     = initial_publication(fixture, "run-initial-await", budget(), 10);
        initial_with_await.commands = {
            join_entry(fixture, 1, 1, std::nullopt, std::nullopt, json{{"0", 10}})};
        EXPECT_EQ(transitions->compare_publish(owner, {}, 1, initial_with_await),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_FALSE(transitions->load(owner, "run-initial-await"));

        auto initial_with_settled = initial_publication(fixture, "run-initial-settled", budget(), 10);
        initial_with_settled.commands = {
            join_entry(fixture, 1, 1, std::nullopt, json{{"0", {{"kind", "settled"}}}}, std::nullopt)};
        EXPECT_EQ(transitions->compare_publish(owner, {}, 1, initial_with_settled),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_FALSE(transitions->load(owner, "run-initial-settled"));

        // (b) Incremental publication with a new coordinate (ordinal = 2) carrying await_started_at or
        // settled_members.
        const std::string run_id  = "run-increment-new-coordinate";
        const auto        granted = budget();
        const auto        initial = initial_publication(fixture, run_id, granted, 10);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);

        auto c1_remaining                   = granted;
        c1_remaining.wall_time_ms           = 800;
        c1_remaining.max_program_operations = 9;
        RunBudget reservation{};
        reservation.wall_time_ms = 200;
        const auto c1_pending = command_publication(
            fixture, initial, call_core_entry(fixture, 1, 1), c1_remaining, reservation, 20);
        ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        const json c1_terminal = {{"status", "completed"},
                                  {"usage", json{{"wall_time_ms", 50U},
                                                 {"model_tokens", 0U},
                                                 {"monetary_microunits", 0U},
                                                 {"program_operations", 1U},
                                                 {"core_steps", 0U},
                                                 {"peak_concurrency", 0U}}}};
        auto c1_settled                   = granted;
        c1_settled.wall_time_ms           = 950;
        c1_settled.max_program_operations = 9;
        const auto c1_completed           = command_publication(
            fixture, c1_pending, call_core_entry(fixture, 2, 1, c1_terminal), c1_settled, RunBudget{},
            24);
        ASSERT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, c1_completed),
                  ProgramTransitionPublishResult::Published);

        auto c2_remaining                   = c1_settled;
        c2_remaining.wall_time_ms           = 750;
        c2_remaining.max_program_operations = 8;
        const auto c2_with_await            = command_publication(
            fixture, c1_completed,
            join_entry(fixture, 3, 2, std::nullopt, std::nullopt, json{{"0", 30}}), c2_remaining,
            reservation, 28);
        EXPECT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1, c2_with_await),
                  ProgramTransitionPublishResult::Conflict);

        const auto c2_with_settled = command_publication(
            fixture, c1_completed,
            join_entry(fixture, 3, 2, std::nullopt, json{{"0", {{"kind", "settled"}}}}, std::nullopt),
            c2_remaining, reservation, 28);
        EXPECT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1,
                                               c2_with_settled),
                  ProgramTransitionPublishResult::Conflict);

        EXPECT_EQ(transitions->load_javascript_commands(owner, run_id).size(), 2U);
        const auto latest = transitions->latest(owner, run_id);
        ASSERT_TRUE(latest);
        EXPECT_EQ(latest->sequence, 3U);
        EXPECT_EQ(latest->id, c1_completed.journal_record.id);
    }
}

TEST(HarnessProgramStoreTest,
     SqliteRefusesPendingCommandUpdateWithNoProgressOrChangedCoordinateOrAfterCompletion) {
    for (const std::int64_t format : {2, 3}) {
        SCOPED_TRACE("write_format=" + std::to_string(format));
        TempDb            db;
        Fixture           fixture;
        const auto        owner   = fixture.artifact.owner_scope();
        const std::string run_id  = "run-refused-command-updates";
        const auto        options = (format == 2) ? v2_options() : SqliteHarnessRecordStore::Options{};
        auto              store   = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), options);
        ASSERT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), format);
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);

        const auto granted = budget();
        const auto initial = initial_publication(fixture, run_id, granted, 10);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);

        auto c1_remaining                   = granted;
        c1_remaining.wall_time_ms           = 800;
        c1_remaining.max_program_operations = 9;
        RunBudget reservation{};
        reservation.wall_time_ms = 200;
        const auto c1_pending = command_publication(
            fixture, initial, join_entry(fixture, 1, 1), c1_remaining, reservation, 20);
        ASSERT_EQ(transitions->compare_publish(owner, initial.journal_record.id, 1, c1_pending),
                  ProgramTransitionPublishResult::Published);

        // (1) Plain pending entry with no progress on an existing coordinate.
        const auto no_progress = command_publication(
            fixture, c1_pending, join_entry(fixture, 2, 1), c1_remaining, reservation, 22);
        EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, no_progress),
                  ProgramTransitionPublishResult::Conflict);

        // (2) Pending update with progress but a changed command coordinate.
        const auto changed_coordinate = command_publication(
            fixture, c1_pending,
            join_entry(fixture, 2, 1, std::nullopt, json{{"0", {{"kind", "settled"}}}}, std::nullopt,
                       "other"),
            c1_remaining, reservation, 23);
        EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1,
                                               changed_coordinate),
                  ProgramTransitionPublishResult::Conflict);

        // (3) Settle ordinal = 1, then refuse any further pending or completed entry for ordinal = 1.
        const json c1_terminal = {{"status", "completed"},
                                  {"usage", json{{"wall_time_ms", 50U},
                                                 {"model_tokens", 0U},
                                                 {"monetary_microunits", 0U},
                                                 {"program_operations", 1U},
                                                 {"core_steps", 0U},
                                                 {"peak_concurrency", 0U}}}};
        auto c1_settled                   = granted;
        c1_settled.wall_time_ms           = 950;
        c1_settled.max_program_operations = 9;

        for (const auto& [suffix, third_entry] :
             std::vector<std::pair<std::string, ProgramJavaScriptCommandJournalEntry>>{
                 {"await", join_entry(fixture, 3, 1, std::nullopt, std::nullopt, json{{"0", 40}})},
                 {"settled",
                  join_entry(fixture, 3, 1, std::nullopt, json{{"0", {{"kind", "settled"}}}},
                             std::nullopt)},
                 {"completed", join_entry(fixture, 3, 1, c1_terminal)}}) {
            SCOPED_TRACE(suffix);
            auto batched_after_complete = command_publication(
                fixture, c1_pending, join_entry(fixture, 2, 1, c1_terminal), c1_settled, RunBudget{},
                24);
            batched_after_complete.commands.push_back(third_entry);
            EXPECT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1,
                                                   batched_after_complete),
                      ProgramTransitionPublishResult::Conflict);
        }

        const auto c1_completed = command_publication(
            fixture, c1_pending, join_entry(fixture, 2, 1, c1_terminal), c1_settled, RunBudget{}, 24);
        ASSERT_EQ(transitions->compare_publish(owner, c1_pending.journal_record.id, 1, c1_completed),
                  ProgramTransitionPublishResult::Published);

        const auto after_completed_await = command_publication(
            fixture, c1_completed,
            join_entry(fixture, 3, 1, std::nullopt, std::nullopt, json{{"0", 40}}), c1_settled,
            RunBudget{}, 26);
        EXPECT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1,
                                               after_completed_await),
                  ProgramTransitionPublishResult::Conflict);

        const auto after_completed_settled = command_publication(
            fixture, c1_completed,
            join_entry(fixture, 3, 1, std::nullopt, json{{"0", {{"kind", "settled"}}}}, std::nullopt),
            c1_settled, RunBudget{}, 27);
        EXPECT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1,
                                               after_completed_settled),
                  ProgramTransitionPublishResult::Conflict);

        const auto second_completed = command_publication(
            fixture, c1_completed, join_entry(fixture, 3, 1, c1_terminal), c1_settled, RunBudget{}, 28);
        EXPECT_EQ(transitions->compare_publish(owner, c1_completed.journal_record.id, 1,
                                               second_completed),
                  ProgramTransitionPublishResult::Conflict);

        const auto commands = transitions->load_javascript_commands(owner, run_id);
        ASSERT_EQ(commands.size(), 2U);
        EXPECT_TRUE(commands[0].pending());
        EXPECT_TRUE(commands[1].completed());

        // An initial publication whose command history appends a third entry for ordinal = 1 after
        // sequence = 1 (pending) and sequence = 2 (completed) is also refused.
        for (const auto& [suffix, third_entry] :
             std::vector<std::pair<std::string, ProgramJavaScriptCommandJournalEntry>>{
                 {"await", join_entry(fixture, 3, 1, std::nullopt, std::nullopt, json{{"0", 40}})},
                 {"settled",
                  join_entry(fixture, 3, 1, std::nullopt, json{{"0", {{"kind", "settled"}}}},
                             std::nullopt)},
                 {"completed", join_entry(fixture, 3, 1, c1_terminal)}}) {
            SCOPED_TRACE(suffix);
            auto bad_initial     = initial_publication(fixture, "run-after-complete-" + suffix, granted, 10);
            bad_initial.commands = {join_entry(fixture, 1, 1),
                                    join_entry(fixture, 2, 1, c1_terminal), third_entry};
            EXPECT_EQ(transitions->compare_publish(owner, {}, 1, bad_initial),
                      ProgramTransitionPublishResult::Conflict);
        }
    }
}

TEST(HarnessProgramStoreTest, SqliteHarnessTransitionStoreEnforcesOwnershipFenceAndTakeover) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto            owner       = fixture.artifact.owner_scope();
    auto    initial     = initial_lineage_publication(fixture, "run-fenced");

    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);
    const auto lineage_before = transitions->load_run_lineage(owner, "run-fenced");
    ASSERT_TRUE(lineage_before);
    ASSERT_EQ(lineage_before->active_run_record_id(), initial.run_record.id());
    ASSERT_EQ(lineage_before->active_journal_head(), initial.journal_record.id);

    EXPECT_EQ(transitions->compare_publish_takeover(owner, "run-fenced", initial.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(transitions->compare_publish_takeover(owner, "run-fenced", initial.journal_record.id, 1),
              ProgramTransitionPublishResult::Stale);

    const auto taken_over = transitions->load(owner, "run-fenced");
    ASSERT_TRUE(taken_over);
    EXPECT_EQ(taken_over->continuation().fence, 2U);
    EXPECT_EQ(taken_over->continuation().attempt, 1U);
    const auto taken_over_journal = transitions->latest(owner, "run-fenced");
    ASSERT_TRUE(taken_over_journal);
    EXPECT_EQ(taken_over_journal->continuation.fence, 2U);
    EXPECT_EQ(taken_over_journal->sequence, 2U);

    // The takeover moves the run's lineage head to the taken-over record and journal head in the same transaction; the
    // head it replaced stays in the history, and the next publication chains from the new head.
    const auto lineage_1 = transitions->load_run_lineage(owner, "run-fenced");
    ASSERT_TRUE(lineage_1);
    EXPECT_EQ(lineage_1->active_run_record_id(), taken_over->id());
    EXPECT_EQ(lineage_1->active_journal_head(), taken_over_journal->id);
    EXPECT_EQ(lineage_1->active_generation_id(), lineage_before->active_generation_id());
    ASSERT_TRUE(lineage_1->predecessor_head_id().has_value());
    EXPECT_EQ(*lineage_1->predecessor_head_id(), lineage_before->id());
    const auto by_lineage_id = transitions->load_lineage(owner, lineage_1->lineage_id());
    ASSERT_TRUE(by_lineage_id);
    EXPECT_EQ(by_lineage_id->id(), lineage_1->id());
    EXPECT_TRUE(transitions->load_lineage_head(owner, lineage_before->lineage_id(), lineage_before->id()));
    EXPECT_TRUE(transitions->load_lineage_head(owner, lineage_1->lineage_id(), lineage_1->id()));

    // Every publication below carries the lineage a real owner would send (a same-generation head built on the stored
    // head), so a refusal is down to the one thing that differs between it and the accepted publication.
    auto stale = terminal_publication(
        fixture, initial, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
    attach_same_generation_lineage(stale, *lineage_before);
    EXPECT_EQ(transitions->compare_publish(owner, taken_over->journal_head(), 1, stale),
              ProgramTransitionPublishResult::Stale);

    // A publication of the new owner (fence 2) that builds on the lineage head the takeover replaced is refused.
    auto on_old_lineage = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                               ContinuationState::Completed, 20, &*taken_over_journal, 2);
    attach_same_generation_lineage(on_old_lineage, *lineage_before);
    EXPECT_EQ(transitions->compare_publish(owner, taken_over->journal_head(), 2, on_old_lineage),
              ProgramTransitionPublishResult::Conflict);

    // A stale writer that reloaded the new head but still writes fence 1 is refused, whether it names its own fence or
    // the stored one.
    auto stale_on_new_head = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                                  ContinuationState::Completed, 20, &*taken_over_journal, 1);
    attach_same_generation_lineage(stale_on_new_head, *lineage_1);
    ASSERT_EQ(stale_on_new_head.journal_record.previous_id, taken_over_journal->id);
    EXPECT_EQ(transitions->compare_publish(owner, taken_over->journal_head(), 1, stale_on_new_head),
              ProgramTransitionPublishResult::Stale);
    EXPECT_EQ(transitions->compare_publish(owner, taken_over->journal_head(), 2, stale_on_new_head),
              ProgramTransitionPublishResult::Conflict);

    // A second takeover moves the fence to 3. A writer that still holds fence 2 writes the same schema as the new
    // owner, so only the stored fence tells them apart: it is refused on the new head, whichever fence it names, and
    // the same publication carrying fence 3 is accepted.
    ASSERT_EQ(transitions->compare_publish_takeover(owner, "run-fenced", taken_over->journal_head(), 2),
              ProgramTransitionPublishResult::Published);
    const auto second_journal = transitions->latest(owner, "run-fenced");
    ASSERT_TRUE(second_journal);
    ASSERT_EQ(second_journal->continuation.fence, 3U);
    const auto lineage_2 = transitions->load_run_lineage(owner, "run-fenced");
    ASSERT_TRUE(lineage_2);
    EXPECT_EQ(lineage_2->active_journal_head(), second_journal->id);
    ASSERT_TRUE(lineage_2->predecessor_head_id().has_value());
    EXPECT_EQ(*lineage_2->predecessor_head_id(), lineage_1->id());
    auto fence_2_on_new_head = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                                    ContinuationState::Completed, 20, &*second_journal, 2);
    attach_same_generation_lineage(fence_2_on_new_head, *lineage_2);
    EXPECT_EQ(transitions->compare_publish(owner, second_journal->id, 2, fence_2_on_new_head),
              ProgramTransitionPublishResult::Stale);
    EXPECT_EQ(transitions->compare_publish(owner, second_journal->id, 3, fence_2_on_new_head),
              ProgramTransitionPublishResult::Conflict);
    // A publication that raises the fence by one, naming the raised fence, is a takeover written as an ordinary
    // publication: refused, because only compare_publish_takeover moves the fence.
    auto raised = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                       ContinuationState::Completed, 20, &*second_journal, 4);
    attach_same_generation_lineage(raised, *lineage_2);
    EXPECT_EQ(transitions->compare_publish(owner, second_journal->id, 4, raised),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(transitions->compare_publish(owner, second_journal->id, 3, raised),
              ProgramTransitionPublishResult::Conflict);
    auto fence_3_on_new_head = terminal_publication(fixture, initial, ProgramTerminalStatus::Completed,
                                                    ContinuationState::Completed, 20, &*second_journal, 3);
    attach_same_generation_lineage(fence_3_on_new_head, *lineage_2);
    EXPECT_EQ(transitions->compare_publish(owner, second_journal->id, 3, fence_3_on_new_head),
              ProgramTransitionPublishResult::Published);
    const auto final_lineage = transitions->load_run_lineage(owner, "run-fenced");
    ASSERT_TRUE(final_lineage);
    EXPECT_EQ(final_lineage->active_run_record_id(), fence_3_on_new_head.run_record.id());

    // Explicit write_format=2 keeps legacy Conflict semantics on below-stored fence.
    TempDb v2_db;
    auto   v2_store = std::make_shared<SqliteHarnessRecordStore>(v2_db.path.string(), v2_options());
    TransitionStoreHandle v2_transitions = persist_and_bind(v2_store, fixture);
    auto v2_initial = initial_lineage_publication(fixture, "run-fenced-v2");
    ASSERT_EQ(v2_transitions->compare_publish(owner, {}, 1, v2_initial),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(v2_transitions->compare_publish_takeover(owner, "run-fenced-v2",
                                                       v2_initial.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(v2_transitions->compare_publish_takeover(owner, "run-fenced-v2",
                                                       v2_initial.journal_record.id, 1),
              ProgramTransitionPublishResult::Conflict);
}

// Only the fence compares of the Harness store refuse this one: both records carry the stored fence plus one and the
// writer names that fence, and the step is the one a takeover makes, so no record-transition rule objects. The fence
// moves through compare_publish_takeover alone; the same publication at the stored fence is accepted.
TEST(HarnessProgramStoreTest, SqliteHarnessTransitionStoreRefusesAnOrdinaryPublicationThatRaisesTheFence) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto            owner       = fixture.artifact.owner_scope();
    auto    initial     = initial_lineage_publication(fixture, "run-raised");

    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(transitions->compare_publish_takeover(owner, "run-raised", initial.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto journal = transitions->latest(owner, "run-raised");
    const auto lineage = transitions->load_run_lineage(owner, "run-raised");
    ASSERT_TRUE(journal);
    ASSERT_TRUE(lineage);
    ASSERT_EQ(journal->continuation.fence, 2U);

    auto raised = takeover_shaped_publication(fixture, initial, *journal, 3, 20);
    attach_same_generation_lineage(raised, *lineage);
    EXPECT_EQ(transitions->compare_publish(owner, journal->id, 3, raised), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(transitions->compare_publish(owner, journal->id, 2, raised), ProgramTransitionPublishResult::Conflict);
    const auto unchanged = transitions->load(owner, "run-raised");
    ASSERT_TRUE(unchanged);
    EXPECT_EQ(unchanged->continuation().fence, 2U);
    EXPECT_EQ(unchanged->journal_head(), journal->id);
    EXPECT_EQ(transitions->load_run_lineage(owner, "run-raised")->id(), lineage->id());

    auto same = takeover_shaped_publication(fixture, initial, *journal, 2, 20);
    attach_same_generation_lineage(same, *lineage);
    EXPECT_EQ(transitions->compare_publish(owner, journal->id, 2, same), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(transitions->load(owner, "run-raised")->continuation().fence, 2U);
}

namespace {
RunBudget relation_child_grant() { return {100, 10, 10, 1, 1, 1, 0, 0, 0}; }

ProgramChildRecord relation_child(std::string id, ProgramChildState state = ProgramChildState::Publishing) {
    return ProgramChildRecord{
        std::move(id), digest('7'), "link-receipt",
        ProgramPersistedInvocation{json{{"child", true}}, relation_child_grant(), "child-trace", "run-one", 1},
        state};
}

ProgramResult relation_child_result(const Fixture& fixture, const std::string& child_id) {
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Completed;
    data.run_id             = child_id;
    data.program_version_id = fixture.version_value.id();
    data.bundle_id          = fixture.bundle_value.id();
    data.operation_id       = "root";
    data.attempt            = 1;
    data.output             = json{{"child", true}};
    data.remaining_budget   = relation_child_grant();
    return ProgramResult::create(std::move(data));
}

// The first publication of a child run of "run-one", with the spawn part naming `state`.
ProgramTransitionPublication relation_spawn_publication(const Fixture& fixture, const std::string& child_id,
                                                        std::uint64_t parent_fence) {
    auto publication = initial_publication(fixture, child_id, relation_child_grant(), 20);
    ProgramRunRecordData data;
    const auto&          run = publication.run_record;
    data.owner_scope         = run.owner_scope();
    data.run_id              = run.run_id();
    data.program_version_id  = run.program_version_id();
    data.bundle_id           = run.bundle_id();
    data.binding_fingerprint = run.binding_fingerprint();
    auto invocation          = run.invocation();
    invocation.parent_run_id = "run-one";
    data.invocation          = std::move(invocation);
    data.child_depth         = 1;
    data.continuation        = run.continuation();
    data.remaining_budget    = run.remaining_budget();
    data.journal_head        = run.journal_head();
    data.event_sequence      = run.event_sequence();
    data.created_at_ms       = run.created_at_ms();
    data.updated_at_ms       = run.updated_at_ms();
    publication.run_record   = ProgramRunRecord::create(std::move(data));
    ProgramChildRelationPart part;
    part.spawn = ProgramChildRelationSpawn{"run-one", parent_fence,
                                           relation_child(child_id, ProgramChildState::Dispatched)};
    publication.child_relations = std::move(part);
    return publication;
}
}  // namespace

TEST(HarnessProgramStoreTest, SqliteHarnessChildRelationsFollowTheStoreContractAndSurviveReopen) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto            owner       = fixture.artifact.owner_scope();
    const auto            parent      = initial_publication(fixture, "run-one");
    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    EXPECT_FALSE(transitions->load_child_relation_head(owner, "run-one").has_value());

    const auto first = transitions->insert_child_relation(owner, "run-one", 1, relation_child("child-one"));
    ASSERT_EQ(first.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(first.head->epoch(), 1U);
    EXPECT_EQ(first.head->committed_budget().max_total_children, 1U);
    EXPECT_EQ(transitions->insert_child_relation(owner, "run-one", 1, relation_child("child-one")).status,
              ProgramChildRelationStatus::AlreadyPresent);
    // A stranger's fence, an unknown parent and a grant beyond the parent's remainder are each refused.
    EXPECT_EQ(transitions->insert_child_relation(owner, "run-one", 2, relation_child("child-two")).refusal,
              ProgramChildRelationRefusal::FenceMismatch);
    EXPECT_EQ(transitions->insert_child_relation(owner, "run-nine", 1, relation_child("child-two")).refusal,
              ProgramChildRelationRefusal::ParentAbsent);
    auto too_much = relation_child("child-two");
    too_much.invocation.granted_budget.wall_time_ms = budget().wall_time_ms + 1;
    EXPECT_EQ(transitions->insert_child_relation(owner, "run-one", 1, too_much).refusal,
              ProgramChildRelationRefusal::BudgetExceeded);

    auto dispatched = relation_child("child-one", ProgramChildState::Dispatched);
    const auto dispatch = transitions->update_child_relation(owner, "run-one", 1, 1, dispatched);
    ASSERT_EQ(dispatch.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(dispatch.relation->row_version(), 2U);
    auto completed   = dispatched;
    completed.state  = ProgramChildState::Completed;
    completed.terminal_result = relation_child_result(fixture, "child-one");
    ASSERT_EQ(transitions->update_child_relation(owner, "run-one", 1, std::nullopt, completed).status,
              ProgramChildRelationStatus::Applied);
    EXPECT_EQ(transitions->update_child_relation(owner, "run-one", 1, std::nullopt, dispatched).refusal,
              ProgramChildRelationRefusal::InvalidTransition);

    // A second connection reads the same rows.
    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle again = persist_and_bind(reopened, fixture);
    const auto head = again->load_child_relation_head(owner, "run-one");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->epoch(), 3U);
    EXPECT_EQ(head->open_count(), 0U);
    const auto rows = again->load_child_relations(owner, "run-one");
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_EQ(rows[0].child().state, ProgramChildState::Completed);

    // The parent's final publication closes the head; the rows stay.
    ASSERT_EQ(again->compare_publish(
                  owner, parent.journal_record.id, 1,
                  terminal_publication(fixture, parent, ProgramTerminalStatus::Completed,
                                       ContinuationState::Completed, 30)),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(again->load_child_relation_head(owner, "run-one")->closed());
    EXPECT_EQ(again->insert_child_relation(owner, "run-one", 1, relation_child("child-three")).refusal,
              ProgramChildRelationRefusal::Closed);
}

// A pause is the result of a run, and the Harness store hosts no child run: a row takes no pause here, and its end is
// still written by the parent's process under the parent's fence.
TEST(HarnessProgramStoreTest, SqliteHarnessRefusesAChildPauseThatNamesARunItDoesNotHold) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto            owner       = fixture.artifact.owner_scope();
    const auto            parent      = initial_publication(fixture, "run-one");
    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    const auto dispatched = relation_child("child-one", ProgramChildState::Dispatched);
    ASSERT_EQ(transitions->insert_child_relation(owner, "run-one", 1, dispatched).status,
              ProgramChildRelationStatus::Applied);

    ProgramPendingEffectData pending_data;
    pending_data.operation_id         = "root";
    pending_data.call_id              = "effect-call";
    pending_data.effect_id            = "effect-one";
    pending_data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    pending_data.payload              = {{"kind", "publish"}};
    pending_data.expires_at_unix_ms   = 5000;
    pending_data.effect_mode          = EffectMode::Brokered;
    pending_data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    pending_data.core_node            = "main";
    pending_data.core_interrupt_value = {{"value", "effect"}};
    const ProgramPendingEffect pending(std::move(pending_data));
    ProgramResultData          paused_data;
    paused_data.status             = ProgramTerminalStatus::Interrupted;
    paused_data.run_id             = "child-one";
    paused_data.program_version_id = fixture.version_value.id();
    paused_data.bundle_id          = fixture.bundle_value.id();
    paused_data.operation_id       = "root";
    paused_data.attempt            = 1;
    paused_data.remaining_budget   = relation_child_grant();
    paused_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};
    auto paused             = dispatched;
    paused.terminal_result  = ProgramResult::create(std::move(paused_data));
    EXPECT_EQ(transitions->update_child_relation(owner, "run-one", 1, std::nullopt, paused).refusal,
              ProgramChildRelationRefusal::InvalidTransition);
    EXPECT_FALSE(transitions->load_child_relation(owner, "run-one", "child-one")->child().terminal_result.has_value());

    auto completed            = dispatched;
    completed.state           = ProgramChildState::Completed;
    completed.terminal_result = relation_child_result(fixture, "child-one");
    EXPECT_EQ(transitions->update_child_relation(owner, "run-one", 1, std::nullopt, completed).status,
              ProgramChildRelationStatus::Applied);
}

// The Harness store hosts the runs of its one artifact, and those have no parent: a child run is not one of them. A
// spawn publication is therefore refused, and it writes no relation row.
TEST(HarnessProgramStoreTest, SqliteHarnessRefusesAChildSpawnWithoutWritingARelationRow) {
    TempDb  db;
    Fixture fixture;
    auto    store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    TransitionStoreHandle transitions = persist_and_bind(store, fixture);
    const auto            owner       = fixture.artifact.owner_scope();
    ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial_publication(fixture, "run-one")),
              ProgramTransitionPublishResult::Published);

    for (const std::uint64_t fence : {2U, 1U})
        EXPECT_EQ(transitions->compare_publish(owner, {}, 1, relation_spawn_publication(fixture, "child-one", fence)),
                  ProgramTransitionPublishResult::Conflict);
    EXPECT_FALSE(transitions->load(owner, "child-one").has_value());
    EXPECT_FALSE(transitions->load_child_relation_head(owner, "run-one").has_value());
    EXPECT_FALSE(transitions->load_child_relation(owner, "run-one", "child-one").has_value());
}

namespace {
// The run record of `run` as an earlier version stored it: the same body with the children inside it, under the id of
// that body. The record of a run that is stored carries no children any more.
std::string legacy_run_record_bytes(const ProgramRunRecord& run, const std::vector<ProgramChildRecord>& children,
                                    std::string& legacy_id) {
    json legacy = json::object();
    for (const auto& [key, value] : json::parse(run.serialize_canonical()).items())
        if (key != "id") legacy[key] = value;
    legacy["children"] = json::array();
    for (const auto& child : children) legacy["children"].push_back(json::parse(serialize_program_child_record(child)));
    legacy["id"] = program::detail::sha256_identity("program-run-record/v1",
                                                    program::detail::canonical_json_bytes(legacy));
    legacy_id = legacy["id"].get<std::string>();
    return program::detail::canonical_json_bytes(legacy);
}

// Turns the one stored Program run of a database into a record of the earlier schema (children inside the record, no
// relation tables, schema version 9). The record id changes, so the wrapper, its row and the publication that binds
// the record follow it.
void rewrite_as_earlier_schema(const std::filesystem::path& path, const std::vector<ProgramChildRecord>& children) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(path.string().c_str(), &db), SQLITE_OK);
    neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(db);
    std::string wrapper_text;
    std::string publication_text;
    {
        sqlite3_stmt* select = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "SELECT record_json, program_publication_json FROM neograph_harness_runs "
                                         "WHERE program_run_id<>''", -1, &select, nullptr), SQLITE_OK);
        ASSERT_EQ(sqlite3_step(select), SQLITE_ROW);
        wrapper_text     = reinterpret_cast<const char*>(sqlite3_column_text(select, 0));
        publication_text = reinterpret_cast<const char*>(sqlite3_column_text(select, 1));
        ASSERT_EQ(sqlite3_step(select), SQLITE_DONE);
        sqlite3_finalize(select);
    }
    auto        wrapper = json::parse(wrapper_text);
    auto        publication = ProgramTransitionPublication::parse(publication_text);
    std::string legacy_id;
    const auto  bytes = legacy_run_record_bytes(publication.run_record, children, legacy_id);
    ASSERT_EQ(ProgramRunRecord::parse(bytes).legacy_children_for_migration().size(), children.size());
    wrapper["program_run"]    = bytes;
    wrapper["program_run_id"] = legacy_id;
    publication.run_record    = ProgramRunRecord::parse(bytes);
    {
        sqlite3_stmt* update = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE neograph_harness_runs SET program_run_id=?1, record_json=?2, "
                                         "program_publication_json=?3 WHERE program_run_id<>''",
                                     -1, &update, nullptr), SQLITE_OK);
        const auto record = wrapper.dump();
        const auto stored = publication.serialize_canonical();
        sqlite3_bind_text(update, 1, legacy_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(update, 2, record.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(update, 3, stored.c_str(), -1, SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(update), SQLITE_DONE);
        sqlite3_finalize(update);
    }
    sqlite3_close(db);
    sqlite_exec(path, "DROP TABLE neograph_harness_program_child_relations;"
                      "DROP TABLE neograph_harness_program_child_relation_heads;"
                      "UPDATE neograph_harness_schema SET version = 9 WHERE singleton = 1;");
}
}  // namespace

// A database written before the children left the run record: the children inside the stored record become relation
// rows and a head when the store opens, whether the parent is still running or has ended, and the record itself is
// not rewritten.
TEST(HarnessProgramStoreTest, SqliteOpenMaterializesTheChildrenOfAStoredRecord) {
    for (const bool ended : {false, true}) {
        TempDb  db;
        Fixture fixture;
        RunBudget one_child;
        {
            auto                  store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);
            const auto            owner       = fixture.artifact.owner_scope();
            const auto            parent      = initial_publication(fixture, "run-one");
            ASSERT_EQ(transitions->compare_publish(owner, {}, 1, parent), ProgramTransitionPublishResult::Published);
            // What one stored child holds, as the store itself counts it.
            const auto inserted = transitions->insert_child_relation(owner, "run-one", 1, relation_child("child-a"));
            ASSERT_EQ(inserted.status, ProgramChildRelationStatus::Applied);
            one_child = inserted.head->committed_budget();
            if (ended)
                ASSERT_EQ(transitions->compare_publish(
                              owner, parent.journal_record.id, 1,
                              terminal_publication(fixture, parent, ProgramTerminalStatus::Completed,
                                                   ContinuationState::Completed, 30)),
                          ProgramTransitionPublishResult::Published);
        }
        // The relation tables of a fresh database hold the child that was inserted above; the legacy rewrite drops them.
        rewrite_as_earlier_schema(db.path, {relation_child("child-a", ProgramChildState::Dispatched),
                                            relation_child("child-b", ProgramChildState::Publishing)});
        for (int open = 0; open < 2; ++open) {  // the second open finds version 10 and writes nothing
            auto                  store       = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle transitions = persist_and_bind(store, fixture);
            const auto            owner       = fixture.artifact.owner_scope();
            const auto            head        = transitions->load_child_relation_head(owner, "run-one");
            ASSERT_TRUE(head.has_value()) << "ended " << ended;
            EXPECT_EQ(head->count(), 2U);
            EXPECT_EQ(head->open_count(), 2U);
            EXPECT_EQ(head->closed(), ended);
            EXPECT_EQ(head->epoch(), ended ? 3U : 2U);
            RunBudget both = one_child;
            both.wall_time_ms *= 2;
            both.model_tokens *= 2;
            both.monetary_microunits *= 2;
            both.max_program_operations *= 2;
            both.max_core_steps *= 2;
            both.max_total_children *= 2;
            EXPECT_EQ(head->committed_budget(), both);
            const auto rows = transitions->load_child_relations(owner, "run-one");
            ASSERT_EQ(rows.size(), 2U);
            EXPECT_EQ(rows[0].child().child_run_id, "child-a");
            EXPECT_EQ(rows[0].child().state, ProgramChildState::Dispatched);
            EXPECT_EQ(rows[1].child().child_run_id, "child-b");
            EXPECT_EQ(rows[1].ordinal(), 1U);
            // The stored record is as the earlier version wrote it, and it still loads.
            const auto run = transitions->load(owner, "run-one");
            ASSERT_TRUE(run.has_value());
            EXPECT_EQ(run->legacy_children_for_migration().size(), 2U);
        }
    }
}

namespace {

// A synchronous transition store that answers its next publication with a verdict of its own, writing nothing of it.
// Before a Stale answer another attempt takes the stored run over, so the stored fence is one higher than the
// writer's. An Unknown answer is returned, or thrown as ProgramTransitionOutcomeUnknown when `throws` is set.
class AnsweringCompareAppendJournal final : public SyncProgramTransitionStore {
public:
    NG_FORWARD_RELATION_BLOCKING(*inner_)
    AnsweringCompareAppendJournal(std::shared_ptr<ProgramTransitionStore> inner,
                                  ProgramTransitionPublishResult verdict, bool throws = false)
        : inner_(std::make_shared<BlockingProgramTransitionStore>(std::move(inner))),
          verdict_(verdict),
          throws_(throws) {}

    mutable std::atomic<int>           answers{0};
    /// Every publication that reached the store, the answered one included.
    mutable std::atomic<int>           compares{0};
    mutable std::atomic<std::uint64_t> stored_fence{0};
    /// The journal head the store held when it answered.
    std::string                        answered_head;

    std::optional<ProgramRunRecord> load_sync(std::string_view owner,
                                              std::string_view run_id) const override {
        return inner_->load(owner, run_id);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner,
                                                    std::string_view run_id) const override {
        return inner_->latest(owner, run_id);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run_id,
                                               std::uint64_t sequence) const override {
        return inner_->load_events(owner, run_id, sequence);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner,
                                                            std::string_view run_id,
                                                            std::uint64_t sequence) const override {
        return inner_->load_effects(owner, run_id, sequence);
    }
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
        ProgramTransitionPublication publication) override {
        ++compares;
        if (answered_) return inner_->compare_publish(owner, expected, expected_fence, std::move(publication));
        answered_                = true;
        const std::string run_id = publication.run_record.run_id();
        if (verdict_ == ProgramTransitionPublishResult::Stale) {
            if (const auto head = inner_->load_run_publication_head(owner, run_id))
                (void)inner_->compare_publish_takeover(owner, run_id, head->journal_record.id,
                                                       head->run_record.continuation().fence);
        }
        const auto stored = inner_->load(owner, run_id);
        stored_fence.store(stored ? stored->continuation().fence : 0);
        const auto latest = inner_->latest(owner, run_id);
        answered_head     = latest ? latest->id : std::string{};
        ++answers;
        if (throws_) throw ProgramTransitionOutcomeUnknown("Program transition publication outcome is unknown");
        return verdict_;
    }

private:
    std::shared_ptr<BlockingProgramTransitionStore> inner_;
    ProgramTransitionPublishResult                  verdict_;
    bool                                            throws_;
    bool                                            answered_ = false;
};

}  // namespace

TEST(HarnessProgramStoreTest, StaleJournalAppendLeavesTheRunUnappended) {
    Fixture                         fixture;
    auto                            memory = std::make_shared<InMemoryProgramTransitionStore>();
    BlockingProgramTransitionStore  seeded(memory);
    const auto                      owner   = fixture.artifact.owner_scope();
    const auto                      initial = initial_publication(fixture);
    ASSERT_EQ(seeded.compare_publish(owner, {}, 1, initial),
              ProgramTransitionPublishResult::Published);

    auto journal = std::make_shared<AnsweringCompareAppendJournal>(memory, ProgramTransitionPublishResult::Stale);
    HarnessBoundedProgramJournal  appender(journal, owner);
    auto next = ProgramJournalRecord::create(
        {initial.journal_record.id, "run-one", fixture.version_value.id(),
         fixture.bundle_value.id(), 2, {"root", ContinuationState::Running, 1}, budget(), {},
         std::nullopt, 20});

    EXPECT_EQ(appender.compare_append(initial.journal_record.id, next),
              JournalAppendResult::Conflict);
    EXPECT_EQ(journal->answers.load(), 1);
    EXPECT_EQ(journal->compares.load(), 1);
    EXPECT_EQ(journal->stored_fence.load(), 2U);
    const auto stored = seeded.load(owner, "run-one");
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->continuation().fence, 2U);
    const auto head = seeded.latest(owner, "run-one");
    ASSERT_TRUE(head);
    EXPECT_NE(head->id, next.id);
    // The head is the takeover's: the writer published nothing after the answer.
    EXPECT_FALSE(journal->answered_head.empty());
    EXPECT_EQ(head->id, journal->answered_head);
}

TEST(HarnessProgramStoreTest, CollectedJournalAppendLeavesTheRunUnappended) {
    Fixture                        fixture;
    auto                           memory = std::make_shared<InMemoryProgramTransitionStore>();
    BlockingProgramTransitionStore seeded(memory);
    const auto                     owner   = fixture.artifact.owner_scope();
    const auto                     initial = initial_publication(fixture);
    ASSERT_EQ(seeded.compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);

    auto journal = std::make_shared<AnsweringCompareAppendJournal>(memory, ProgramTransitionPublishResult::Collected);
    HarnessBoundedProgramJournal appender(journal, owner);
    auto next = ProgramJournalRecord::create(
        {initial.journal_record.id, "run-one", fixture.version_value.id(), fixture.bundle_value.id(), 2,
         {"root", ContinuationState::Running, 1}, budget(), {}, std::nullopt, 20});

    EXPECT_EQ(appender.compare_append(initial.journal_record.id, next), JournalAppendResult::Conflict);
    EXPECT_EQ(journal->answers.load(), 1);
    EXPECT_EQ(journal->compares.load(), 1);
    const auto stored = seeded.load(owner, "run-one");
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->continuation().fence, 1U);
    const auto head = seeded.latest(owner, "run-one");
    ASSERT_TRUE(head);
    EXPECT_NE(head->id, next.id);
    EXPECT_EQ(head->id, journal->answered_head);
}

TEST(HarnessProgramStoreTest, RetryableConflictJournalAppendLeavesTheRunUnappended) {
    Fixture                        fixture;
    auto                           memory = std::make_shared<InMemoryProgramTransitionStore>();
    BlockingProgramTransitionStore seeded(memory);
    const auto                     owner   = fixture.artifact.owner_scope();
    const auto                     initial = initial_publication(fixture);
    ASSERT_EQ(seeded.compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);

    auto journal =
        std::make_shared<AnsweringCompareAppendJournal>(memory, ProgramTransitionPublishResult::RetryableConflict);
    HarnessBoundedProgramJournal appender(journal, owner);
    auto next = ProgramJournalRecord::create(
        {initial.journal_record.id, "run-one", fixture.version_value.id(), fixture.bundle_value.id(), 2,
         {"root", ContinuationState::Running, 1}, budget(), {}, std::nullopt, 20});

    EXPECT_EQ(appender.compare_append(initial.journal_record.id, next), JournalAppendResult::Conflict);
    EXPECT_EQ(journal->answers.load(), 1);
    EXPECT_EQ(journal->compares.load(), 1);
    const auto stored = seeded.load(owner, "run-one");
    ASSERT_TRUE(stored);
    EXPECT_EQ(stored->continuation().fence, 1U);
    const auto head = seeded.latest(owner, "run-one");
    ASSERT_TRUE(head);
    EXPECT_NE(head->id, next.id);
    EXPECT_EQ(head->id, journal->answered_head);
}

TEST(HarnessProgramStoreTest, UnknownJournalAppendThrowsTheUnknownOutcomeLikeAThrowingStore) {
    struct Outcome {
        bool          threw_unknown = false;
        int           compares      = 0;
        std::uint64_t stored_fence  = 0;
        bool          head_is_initial = false;
        std::uint64_t head_sequence   = 0;
    };
    const auto observe = [](bool store_throws) {
        Outcome                        outcome;
        Fixture                        fixture;
        auto                           memory = std::make_shared<InMemoryProgramTransitionStore>();
        BlockingProgramTransitionStore seeded(memory);
        const auto                     owner   = fixture.artifact.owner_scope();
        const auto                     initial = initial_publication(fixture);
        EXPECT_EQ(seeded.compare_publish(owner, {}, 1, initial), ProgramTransitionPublishResult::Published);

        auto journal = std::make_shared<AnsweringCompareAppendJournal>(
            memory, ProgramTransitionPublishResult::Unknown, store_throws);
        HarnessBoundedProgramJournal appender(journal, owner);
        auto next = ProgramJournalRecord::create(
            {initial.journal_record.id, "run-one", fixture.version_value.id(), fixture.bundle_value.id(), 2,
             {"root", ContinuationState::Running, 1}, budget(), {}, std::nullopt, 20});
        try {
            (void)appender.compare_append(initial.journal_record.id, next);
        } catch (const ProgramTransitionOutcomeUnknown&) {
            outcome.threw_unknown = true;
        }
        outcome.compares = journal->compares.load();
        if (const auto stored = seeded.load(owner, "run-one")) outcome.stored_fence = stored->continuation().fence;
        if (const auto head = seeded.latest(owner, "run-one")) {
            outcome.head_is_initial = head->id == initial.journal_record.id;
            outcome.head_sequence   = head->sequence;
        }
        return outcome;
    };

    const auto returned = observe(false);
    const auto thrown   = observe(true);

    EXPECT_TRUE(returned.threw_unknown);
    EXPECT_EQ(returned.compares, 1);
    EXPECT_EQ(returned.stored_fence, 1U);
    EXPECT_TRUE(returned.head_is_initial);
    EXPECT_EQ(thrown.threw_unknown, returned.threw_unknown);
    EXPECT_EQ(thrown.compares, returned.compares);
    EXPECT_EQ(thrown.stored_fence, returned.stored_fence);
    EXPECT_EQ(thrown.head_is_initial, returned.head_is_initial);
    EXPECT_EQ(thrown.head_sequence, returned.head_sequence);
}

namespace {

// A store that answers every publishing operation with one verdict and records which operation it was asked.
class VerdictPublishStore final : public SyncProgramTransitionStore {
public:
    NG_FORWARD_RELATION_BLOCKING(*inner_)
    VerdictPublishStore(std::shared_ptr<ProgramTransitionStore> inner, ProgramTransitionPublishResult verdict)
        : inner_(std::make_shared<BlockingProgramTransitionStore>(std::move(inner))), verdict_(verdict) {}

    std::vector<std::string> calls;

    std::optional<ProgramRunRecord> load_sync(std::string_view owner, std::string_view run_id) const override {
        return inner_->load(owner, run_id);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner, std::string_view run_id) const override {
        return inner_->latest(owner, run_id);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run_id,
                                               std::uint64_t sequence) const override {
        return inner_->load_events(owner, run_id, sequence);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner, std::string_view run_id,
                                                            std::uint64_t sequence) const override {
        return inner_->load_effects(owner, run_id, sequence);
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view, std::string_view, std::uint64_t,
                                                        ProgramTransitionPublication) override {
        calls.emplace_back("compare_publish");
        return verdict_;
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view, std::string_view, std::uint64_t, ProgramTransitionPublication,
        std::optional<ProgramExecutionLease>, std::optional<ProgramExecutionLease>) override {
        calls.emplace_back("compare_publish_execution");
        return verdict_;
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view, std::string_view,
                                                                 std::string_view, std::uint64_t) override {
        calls.emplace_back("compare_publish_takeover");
        return verdict_;
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view, std::string_view, std::string_view, std::uint64_t, ProgramExecutionLease) override {
        calls.emplace_back("compare_publish_takeover_execution");
        return verdict_;
    }

private:
    std::shared_ptr<BlockingProgramTransitionStore> inner_;
    ProgramTransitionPublishResult                  verdict_;
};

}  // namespace

TEST(HarnessProgramStoreTest, CheckedPublisherThrowsUnknownAndPassesEveryOtherVerdictThrough) {
    Fixture    fixture;
    const auto owner       = fixture.artifact.owner_scope();
    const auto publication = initial_publication(fixture);
    const auto lease       = execution_lease(publication);
    const std::vector<ProgramTransitionPublishResult> verdicts{
        ProgramTransitionPublishResult::Published,
        ProgramTransitionPublishResult::AlreadyPresent,
        ProgramTransitionPublishResult::Conflict,
        ProgramTransitionPublishResult::Stale,
        ProgramTransitionPublishResult::Unknown,
        ProgramTransitionPublishResult::Collected,
        ProgramTransitionPublishResult::RetryableConflict};
    for (const auto verdict : verdicts) {
        auto store = std::make_shared<VerdictPublishStore>(std::make_shared<InMemoryProgramTransitionStore>(), verdict);
        const program::detail::CheckedTransitions        awaited(store);
        const program::detail::CheckedBlockingTransitions blocking(store);
        const auto expect = [verdict](const auto& call) {
            if (verdict == ProgramTransitionPublishResult::Unknown)
                EXPECT_THROW((void)call(), ProgramTransitionOutcomeUnknown);
            else
                EXPECT_EQ(call(), verdict);
        };
        expect([&] { return async::run_sync(awaited.publish(owner, "head", 1, publication)); });
        expect([&] {
            return async::run_sync(awaited.publish_execution(owner, "head", 1, publication, std::nullopt, lease));
        });
        expect([&] { return async::run_sync(awaited.publish_takeover(owner, "run-one", "head", 1)); });
        expect([&] {
            return async::run_sync(awaited.publish_takeover_execution(owner, "run-one", "head", 1, lease));
        });
        expect([&] { return blocking.publish(owner, "head", 1, publication); });
        expect([&] { return blocking.publish_execution(owner, "head", 1, publication, std::nullopt, lease); });
        expect([&] { return blocking.publish_takeover(owner, "run-one", "head", 1); });
        expect([&] { return blocking.publish_takeover_execution(owner, "run-one", "head", 1, lease); });
        // Each operation of the handle reaches the operation of the store that has its name, once.
        const std::vector<std::string> expected{
            "compare_publish",  "compare_publish_execution",  "compare_publish_takeover",
            "compare_publish_takeover_execution", "compare_publish", "compare_publish_execution",
            "compare_publish_takeover", "compare_publish_takeover_execution"};
        EXPECT_EQ(store->calls, expected);
    }
}

TEST(HarnessProgramStoreTest, TransitionStoreRoundTripsShallowRunRecordAndChildRelation) {
    TempDb  db;
    Fixture fixture;
    const auto owner = fixture.artifact.owner_scope();

    const auto make_shallow_start = [&](const std::string& run_id, const std::string& trace_id) {
        auto journal = ProgramJournalRecord::create({{},
                                                     run_id,
                                                     fixture.version_value.id(),
                                                     fixture.bundle_value.id(),
                                                     1,
                                                     {"root", ContinuationState::Running, 1},
                                                     budget(),
                                                     {},
                                                     std::nullopt,
                                                     10});
        auto inv = bind_harness_invocation(fixture.artifact.invocation_template(), owner,
                                           fixture.version_value.id(), run_id, trace_id);
        inv.budget = budget();

        ProgramRunRecordData run_data;
        run_data.owner_scope         = owner;
        run_data.run_id              = run_id;
        run_data.program_version_id  = fixture.version_value.id();
        run_data.bundle_id           = fixture.bundle_value.id();
        run_data.binding_fingerprint = digest('6');
        run_data.invocation          = std::move(inv);
        run_data.continuation        = journal.continuation;
        run_data.remaining_budget    = journal.remaining_budget;
        run_data.journal_head        = journal.id;
        run_data.event_sequence      = 1;
        run_data.created_at_ms       = 10;
        run_data.updated_at_ms       = 10;
        auto shallow_run = ProgramRunRecord::create(std::move(run_data), IdentityRule::Shallow);
        return ProgramTransitionPublication{
            std::move(shallow_run),
            std::move(journal),
            {event(fixture, run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{budget()}, 10)},
            {}};
    };

    const auto initial   = make_shallow_start("run-v8", "trace-one");
    const auto initial_b = make_shallow_start("run-v8-b", "trace-two");

    const RunBudget          child_grant = relation_child_grant();
    const ProgramChildRecord child_open{
        "child-v2-open",
        digest('7'),
        "link-receipt-1",
        ProgramPersistedInvocation{json{{"child", 1}}, child_grant, "trace-c1", "run-v8", 1},
        ProgramChildState::Publishing,
        std::nullopt,
        0,
    };
    const ProgramChildRecord child_disp{
        "child-v2-done",
        digest('8'),
        "link-receipt-2",
        ProgramPersistedInvocation{json{{"child", 2}}, child_grant, "trace-c2", "run-v8-b", 1},
        ProgramChildState::Dispatched,
        std::nullopt,
        0,
    };
    ProgramResultData done_res;
    done_res.status             = ProgramTerminalStatus::Completed;
    done_res.run_id             = "child-v2-done";
    done_res.program_version_id = fixture.version_value.id();
    done_res.bundle_id          = fixture.bundle_value.id();
    done_res.operation_id       = "root";
    done_res.attempt            = 1;
    done_res.output             = json{{"done", true}};
    done_res.remaining_budget   = child_grant;
    ProgramChildRecord child_done = child_disp;
    child_done.state              = ProgramChildState::Completed;
    child_done.terminal_result    = ProgramResult::create(std::move(done_res));

    std::vector<ProgramChildRelation> expected_v2_rows;
    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle transitions(persist_and_bind(store, fixture));
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial),
                  ProgramTransitionPublishResult::AlreadyPresent);
        ASSERT_EQ(transitions->compare_publish(owner, {}, 1, initial_b),
                  ProgramTransitionPublishResult::Published);

        const auto resolved = store->resolve_program_run(owner, "run-v8");
        ASSERT_TRUE(resolved.has_value());
        EXPECT_EQ(resolved->run_record().id(), initial.run_record.id());
        EXPECT_EQ(resolved->run_record().serialize_canonical(),
                  initial.run_record.serialize_canonical());

        ASSERT_EQ(transitions->insert_child_relation(owner, "run-v8", 1, child_open).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(transitions->insert_child_relation(owner, "run-v8-b", 1, child_disp).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(transitions->update_child_relation(owner, "run-v8-b", 1, 1, child_done).status,
                  ProgramChildRelationStatus::Applied);

        const auto stored_open = transitions->load_child_relations(owner, "run-v8");
        const auto stored_done = transitions->load_child_relations(owner, "run-v8-b");
        ASSERT_EQ(stored_open.size(), 1U);
        ASSERT_EQ(stored_done.size(), 1U);
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_open[0].data(), IdentityRule::Shallow));
        expected_v2_rows.push_back(
            ProgramChildRelation::create(stored_done[0].data(), IdentityRule::Shallow));
    }

    {
        sqlite3* db_handle = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &db_handle), SQLITE_OK);
        neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(db_handle);
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      db_handle,
                      "UPDATE neograph_harness_program_child_relations SET record_json = ?1 "
                      "WHERE owner_scope = ?2 AND parent_run_id = ?3 AND child_run_id = ?4",
                      -1, &stmt, nullptr),
                  SQLITE_OK);
        for (const auto& v2_row : expected_v2_rows) {
            const auto bytes = v2_row.serialize_canonical();
            ASSERT_EQ(sqlite3_reset(stmt), SQLITE_OK);
            ASSERT_EQ(sqlite3_clear_bindings(stmt), SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_text(stmt, 1, bytes.data(), static_cast<int>(bytes.size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_text(stmt, 2, owner.c_str(), static_cast<int>(owner.size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_text(stmt, 3, v2_row.parent_run_id().c_str(),
                                        static_cast<int>(v2_row.parent_run_id().size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_bind_text(stmt, 4, v2_row.child_run_id().c_str(),
                                        static_cast<int>(v2_row.child_run_id().size()),
                                        SQLITE_TRANSIENT),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            EXPECT_EQ(sqlite3_changes(db_handle), 1);
        }
        sqlite3_finalize(stmt);
        sqlite3_close(db_handle);
    }

    {
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        auto reopened_transitions =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(
                fixture.artifact);
        const TransitionStoreHandle handle(reopened_transitions);

        const auto loaded_run = handle->load(owner, "run-v8");
        ASSERT_TRUE(loaded_run.has_value());
        EXPECT_EQ(loaded_run->id(), initial.run_record.id());
        EXPECT_EQ(loaded_run->serialize_canonical(), initial.run_record.serialize_canonical());

        const auto loaded_run_b = handle->load(owner, "run-v8-b");
        ASSERT_TRUE(loaded_run_b.has_value());
        EXPECT_EQ(loaded_run_b->id(), initial_b.run_record.id());
        EXPECT_EQ(loaded_run_b->serialize_canonical(), initial_b.run_record.serialize_canonical());

        const auto resolved = reopened->resolve_program_run(owner, "run-v8");
        ASSERT_TRUE(resolved.has_value());
        EXPECT_EQ(resolved->run_record().id(), initial.run_record.id());

        const auto open_parent_rows = handle->load_child_relations(owner, "run-v8");
        ASSERT_EQ(open_parent_rows.size(), 1U);
        EXPECT_EQ(open_parent_rows[0].id(), expected_v2_rows[0].id());
        EXPECT_EQ(open_parent_rows[0].serialize_canonical(),
                  expected_v2_rows[0].serialize_canonical());
        EXPECT_EQ(json::parse(open_parent_rows[0].serialize_canonical())
                      .at("storage_schema_version")
                      .get<int>(),
                  2);

        const auto open_rows = handle->load_child_relations(owner, "run-v8", true);
        ASSERT_EQ(open_rows.size(), 1U);
        EXPECT_EQ(open_rows.front().id(), expected_v2_rows[0].id());

        const auto done_parent_rows = handle->load_child_relations(owner, "run-v8-b");
        ASSERT_EQ(done_parent_rows.size(), 1U);
        EXPECT_EQ(done_parent_rows[0].id(), expected_v2_rows[1].id());
        EXPECT_EQ(done_parent_rows[0].serialize_canonical(),
                  expected_v2_rows[1].serialize_canonical());
        EXPECT_EQ(json::parse(done_parent_rows[0].serialize_canonical())
                      .at("storage_schema_version")
                      .get<int>(),
                  2);

        const auto done_open_rows = handle->load_child_relations(owner, "run-v8-b", true);
        EXPECT_TRUE(done_open_rows.empty());
    }
}

namespace {

std::string harness_storage_run_id_for_test(std::string_view owner_scope, std::string_view run_id) {
    return "program/" + std::to_string(owner_scope.size()) + "/" + std::string(owner_scope) + "/" +
           std::to_string(run_id.size()) + "/" + std::string(run_id);
}

std::int64_t raw_query_i64(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK) << sqlite3_errmsg(db);
    std::int64_t value = 0;
    if (stmt != nullptr && sqlite3_step(stmt) == SQLITE_ROW) {
        value = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return value;
}

std::pair<int, std::string> raw_exec_rc(sqlite3* db, const char* sql) {
    char*       err = nullptr;
    const int   rc  = sqlite3_exec(db, sql, nullptr, nullptr, &err);
    std::string msg = err ? err : (rc == SQLITE_OK ? "" : sqlite3_errmsg(db));
    sqlite3_free(err);
    return {rc, msg};
}

Fixture wide_v3_fixture() {
    Fixture f;
    f.registry_value = registry();
    f.bundle_value   = bundle(f.registry_value);
    f.profile_value  = profile(f.registry_value);
    PolicySnapshotBuilder builder;
    builder.id("persist-policy-v3")
        .semantic_version("1.0.0")
        .owner_scope("tenant-persist")
        .admission_profile(f.profile_value)
        .budget_ceiling({1000, 100, 100, 2, 10, 100, 2, 2, 4});
    f.policy_value  = std::move(builder).build();
    f.version_value = ProgramVersion(ProgramVersionData(
        f.bundle_value.id(), f.profile_value, f.policy_value, {}, f.policy_value.owner_scope(),
        CoreMaterializationReceipt{"persist-compiler/v1", f.registry_value.fingerprint(),
                                   f.bundle_value.core_plan_identities(), {}}));
    f.artifact = HarnessProgramArtifactRecord::create(
        "artifact-v3", f.policy_value.owner_scope(), f.bundle_value, f.version_value,
        HarnessInvocationTemplate{json{{"request", "hello"}}, RunBudget{1000, 100, 100, 2, 10, 100, 2, 2, 4}},
        json{{"status", "queued"}});
    return f;
}

std::pair<Fixture, ContractManifest> contract_v3_fixture() {
    Fixture            f = wide_v3_fixture();
    ContractManifestSpec spec;
    spec.manifest_id  = "contract-v3-test";
    spec.owner_scope  = f.policy_value.owner_scope();
    spec.scope        = "program-runtime";
    spec.assumptions  = {"core-is-the-only-executor"};
    spec.requirements = {{"execute", "Execute admitted program"}};
    spec.non_goals    = {"generic-bytecode-vm"};
    spec.acceptance   = {
        {"execute-ok", "Independent run completes", true, json{{"value", 42}}}};
    spec.fixed_test_vectors = {
        {"happy-path", json{{"input", 40}}, json{{"value", 42}}}};
    spec.independent_oracles = {"oracle-v3"};
    spec.risk_register       = {
        {"side-effect", "Worker self-report only", "Use independent oracle", true}};
    spec.permissions  = {"program-read"};
    spec.retry_policy = ContractRetryPolicy{2, 100, 1000};
    auto manifest     = ContractManifest::propose(std::move(spec))
                        .review(ContractReview{"reviewer", "scope and gates checked", true})
                        .freeze();
    f.artifact = HarnessProgramArtifactRecord::create(
        f.artifact.artifact_id(), f.artifact.owner_scope(), f.bundle_value, f.version_value,
        f.artifact.invocation_template(),
        json{{"status", "queued"},
             {"contract_manifest", json::parse(manifest.serialize_canonical())},
             {"contract_manifest_hash", manifest.content_hash()}});
    return {std::move(f), std::move(manifest)};
}

ContractRun make_verified_published_contract_run(
    const ContractManifest&             manifest,
    const HarnessProgramArtifactRecord& artifact,
    const ProgramRunRecord&             run_record) {
    ContractRun run(manifest);
    run.begin_attempt();
    run.record_worker_report("completed", true);
    run.record_evidence(ContractEvidence{
        "ev-exec-1",
        "execute-ok",
        ContractEvidenceKind::DeterministicRun,
        manifest.content_hash(),
        run_record.program_version_id(),
        run_record.run_id(),
        artifact.version().id(),
        "ctest",
        "clang",
        run_record.bundle_id(),
        true,
        true,
        {},
        json::object()});
    run.record_evidence(ContractEvidence{
        "ev-oracle-1",
        "",
        ContractEvidenceKind::IndependentOracle,
        manifest.content_hash(),
        run_record.program_version_id(),
        run_record.run_id(),
        artifact.version().id(),
        "oracle",
        "clang",
        run_record.bundle_id(),
        true,
        true,
        {},
        json{{"oracle_id", "oracle-v3"}}});
    const auto v = run.verify(
        run_record.program_version_id(), run_record.run_id(), artifact.version().id());
    if (!v.publishable) {
        throw std::logic_error("Contract verification failed in test helper");
    }
    run.publish();
    return run;
}

void raw_insert_v3_wrapper_row(const std::filesystem::path&        db_path,
                                 const HarnessProgramArtifactRecord& artifact,
                                 std::string_view                    run_id,
                                 const json&                         projection) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open(db_path.string().c_str(), &db), SQLITE_OK);
    neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(db);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(
                  db,
                  "INSERT INTO neograph_harness_runs "
                  "(run_id, artifact_id, owner_scope, bundle_id, program_version_id, "
                  "program_run_id, journal_head, program_publication_json, record_json, updated_at_ms) "
                  "VALUES(?1, ?2, ?3, ?4, ?5, '', '', '', ?6, 10);",
                  -1, &stmt, nullptr),
              SQLITE_OK)
        << sqlite3_errmsg(db);
    const std::string storage_id  = harness_storage_run_id_for_test(artifact.owner_scope(), run_id);
    const std::string record_text = json{{"artifact_id", artifact.artifact_id()},
                                         {"owner_scope", artifact.owner_scope()},
                                         {"run_id", std::string(run_id)},
                                         {"projection", projection}}
                                        .dump();
    sqlite3_bind_text(stmt, 1, storage_id.c_str(), static_cast<int>(storage_id.size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, artifact.artifact_id().c_str(),
                      static_cast<int>(artifact.artifact_id().size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, artifact.owner_scope().c_str(),
                      static_cast<int>(artifact.owner_scope().size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, artifact.bundle().id().c_str(),
                      static_cast<int>(artifact.bundle().id().size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, artifact.version().id().c_str(),
                      static_cast<int>(artifact.version().id().size()), SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 6, record_text.c_str(), static_cast<int>(record_text.size()), SQLITE_TRANSIENT);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    ASSERT_EQ(rc, SQLITE_DONE);
}

struct V3WriteFlags {
    std::optional<ProgramChildRelationHead> parent_rel_before;
    std::optional<ProgramChildRelationHead> own_rel_before;
    bool                                    run_lineage_recorded       = false;
    bool                                    lineage_head_exists        = false;
    bool                                    seed_run_from_v2           = false;
    bool                                    seed_own_lineage_from_v2   = false;
    bool                                    raise_store_write_format   = false;
    std::optional<ProgramResult>            v2_head_terminal_result;
};

ProgramRunRecordData run_record_data(const ProgramRunRecord& r) {
    ProgramRunRecordData d;
    d.owner_scope                      = r.owner_scope();
    d.run_id                           = r.run_id();
    d.program_version_id               = r.program_version_id();
    d.bundle_id                        = r.bundle_id();
    d.binding_fingerprint              = r.binding_fingerprint();
    d.invocation                       = r.invocation();
    d.child_depth                      = r.child_depth();
    d.continuation                     = r.continuation();
    d.remaining_budget                 = r.remaining_budget();
    d.exact_checkpoint                 = r.exact_checkpoint();
    d.exact_checkpoint_content_id      = r.exact_checkpoint_content_id();
    d.pending_input                    = r.pending_input();
    d.pending_effect                   = r.pending_effect();
    d.terminal_result                  = r.terminal_result();
    d.fork_receipt                     = r.fork_receipt();
    d.journal_head                     = r.journal_head();
    d.fork_source_run_id               = r.fork_source_run_id();
    d.fork_source_program_version_id   = r.fork_source_program_version_id();
    d.fork_source_checkpoint_id        = r.fork_source_checkpoint_id();
    d.recorded_binding_set_fingerprint = r.recorded_binding_set_fingerprint();
    d.event_sequence                   = r.event_sequence();
    d.effect_sequence                  = r.effect_sequence();
    d.created_at_ms                    = r.created_at_ms();
    d.updated_at_ms                    = r.updated_at_ms();
    d.logical_run_id                   = r.logical_run_id();
    d.attempt_resume                   = r.attempt_resume();
    d.settled_branches                 = r.settled_branches();
    return d;
}

program::detail::sqlite_v3::SqliteCommitResult commit_v3_pub_to_harness(
    SqliteHarnessRecordStore&             store,
    const ProgramTransitionPublication&   pub,
    std::string_view                      expected_journal_head,
    std::uint64_t                         expected_fence,
    const V3WriteFlags&                   flags     = {},
    const ProgramExecutionLease*          exp_lease = nullptr,
    const ProgramExecutionLease*          nxt_lease = nullptr,
    const GraphMigrationCapsule*          capsule   = nullptr) {
    const std::string bytes = pub.serialize_canonical();
    const program::detail::transition::TransitionRequest req{
        pub.run_record.owner_scope(),
        expected_journal_head,
        expected_fence,
        pub,
        bytes,
        nullptr,
        capsule,
        exp_lease,
        nxt_lease,
        true};
    program::detail::transition::TransitionPlan plan;
    plan.run_lineage_recorded = flags.run_lineage_recorded;
    plan.lineage_head_exists  = flags.lineage_head_exists;
    plan.own_relation_read    = program::detail::transition::TransitionPlan::RelationHeadRead{flags.own_rel_before};

    program::detail::memory_v3::PublicationWrite pw{req, plan, flags.parent_rel_before, flags.own_rel_before};
    pw.seed_run_from_v2         = flags.seed_run_from_v2;
    pw.seed_own_lineage_from_v2 = flags.seed_own_lineage_from_v2;
    pw.v2_head_terminal_result  = flags.v2_head_terminal_result;

    const auto&                                   sql   = neograph::mcp::detail::SqliteHarnessV3Access::statements();
    const program::detail::sqlite_v3::SqliteLayoutSource layout(store.connection_for_testing(), 1, sql);
    program::detail::sqlite_v3::SqliteStage       stage(store.connection_for_testing(), layout, 0, sql);
    const auto&                                   codec = neograph::mcp::detail::SqliteHarnessV3Access::v3_codec(store);
    const auto                                    wp = program::detail::memory_v3::with_v3_read_scope(
        layout, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
            return program::detail::memory_v3::plan_v3_publication(stage, scoped_layout, codec.write_env(), pw);
        });
    return neograph::mcp::detail::SqliteHarnessV3Access::apply_v3_write_plan_for_testing(
        store, stage, wp, flags.raise_store_write_format);
}

void write_v3_pub_to_harness(
    SqliteHarnessRecordStore&             store,
    const ProgramTransitionPublication&   pub,
    std::string_view                      expected_journal_head,
    std::uint64_t                         expected_fence,
    const V3WriteFlags&                   flags     = {},
    const ProgramExecutionLease*          exp_lease = nullptr,
    const ProgramExecutionLease*          nxt_lease = nullptr,
    const GraphMigrationCapsule*          capsule   = nullptr) {
    const auto res = commit_v3_pub_to_harness(
        store, pub, expected_journal_head, expected_fence, flags, exp_lease, nxt_lease, capsule);
    ASSERT_TRUE(res.ok()) << res.verdict.detail;
}

void write_v3_relation_to_harness(
    SqliteHarnessRecordStore&                           store,
    std::string_view                                    owner_scope,
    const ProgramChildRelation&                         row,
    const ProgramChildRelationHead&                     head,
    const std::optional<ProgramChildRelationHead>&      head_before,
    const std::optional<program::detail::transition::RunRefRead>& parent_run,
    bool                                                seed_relation_from_v2 = false) {
    const program::detail::memory_v3::RelationWrite rw{
        owner_scope, row, head, head_before, parent_run, seed_relation_from_v2, false};
    const auto&                                     sql   = neograph::mcp::detail::SqliteHarnessV3Access::statements();
    const program::detail::sqlite_v3::SqliteLayoutSource layout(store.connection_for_testing(), 1, sql);
    program::detail::sqlite_v3::SqliteStage         stage(store.connection_for_testing(), layout, 0, sql);
    const auto&                                     codec = neograph::mcp::detail::SqliteHarnessV3Access::v3_codec(store);
    const auto wp = program::detail::memory_v3::with_v3_read_scope(
        layout, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
            return program::detail::memory_v3::plan_v3_relation(stage, scoped_layout, codec.write_env(), rw);
        });
    const auto res = neograph::mcp::detail::SqliteHarnessV3Access::apply_v3_write_plan_for_testing(
        store, stage, wp, false);
    ASSERT_TRUE(res.ok()) << res.verdict.detail;
}

HookOutboxEntry make_harness_hook_pending(std::string_view owner_scope, std::string_view run_id) {
    const auto ev = RuntimeEvent::create(
        {{}, 1, HookPhase::BeforeTerminalPublication, "program_terminal", std::string(owner_scope),
         std::string(run_id), json{{"step", 1}}});
    const auto inv = HookInvocation::create(
        {{}, digest('f'), ev.id(), "audit", HookPhase::BeforeTerminalPublication,
         HookDelivery::BlockingMandatory, HookFailureMode::FailClosed, HookIdempotency::NonIdempotent,
         ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    InMemoryHookJournal journal;
    (void)journal.enqueue(inv, ev, 2, std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)));
    return journal.publish(inv.id());
}

HookOutboxEntry advance_harness_hook_dispatched(const HookOutboxEntry& pending) {
    auto d            = pending.data();
    d.state           = HookExecutionState::Dispatched;
    d.attempt_count   = 1;
    d.fencing_token   = 1;
    d.lease_expires_at = d.deadline;
    return HookOutboxEntry::create(std::move(d));
}

class HarnessV3CapsuleNode final : public graph::GraphNode {
public:
    explicit HarnessV3CapsuleNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<graph::NodeOutput> run(graph::NodeInput) override {
        graph::NodeOutput out;
        out.writes.push_back(graph::ChannelWrite{"value", json("captured")});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

graph::GraphSafePoint capture_harness_v3_safe_point(std::string thread_id) {
    static std::once_flag reg_once;
    std::call_once(reg_once, [] {
        graph::NodeFactory::instance().register_type(
            "harness_v3_capsule_node",
            [](const std::string& name, const json&, const graph::NodeContext&) {
                return std::make_unique<HarnessV3CapsuleNode>(name);
            });
    });
    auto       store = std::make_shared<graph::InMemoryCheckpointStore>();
    const json def   = {{"name", "main"},
                        {"channels", {{"value", {{"reducer", "overwrite"}}}}},
                        {"nodes", {{"capture", {{"type", "harness_v3_capsule_node"}}}}},
                        {"edges",
                         json::array({{{"from", "__start__"}, {"to", "capture"}},
                                      {{"from", "capture"}, {"to", "__end__"}}})}};
    auto compiled = graph::GraphCompiler::compile(def, graph::NodeContext{});
    graph::EngineConfig ecfg;
    ecfg.checkpoint_store = store;
    const graph::GraphGenerationIdentity identity{"main", digest('4')};
    auto engine  = graph::GraphEngine::link(std::move(compiled), std::move(ecfg), {}, identity);
    auto request = std::make_shared<graph::GraphSafePointRequest>(identity);
    if (!request->request()) throw std::runtime_error("failed to arm harness v3 safe point");
    graph::RunConfig rcfg;
    rcfg.thread_id = std::move(thread_id);
    graph::RunResources res;
    res.checkpoint_store = store;
    asio::io_context io;
    auto             fut = asio::co_spawn(
        io, engine->run_until_safe_point_async(rcfg, request, {}, {}, res), asio::use_future);
    io.run();
    const auto result = fut.get();
    if (result.status() != graph::RunStatus::SafePoint || !request->safe_point()) {
        throw std::runtime_error("harness v3 safe point was not captured");
    }
    return *request->safe_point();
}

}  // namespace

TEST(HarnessProgramStoreTest, O7OlderBinaryGuardAndV3StoreHeaderValidation) {
    TempDb  db;
    Fixture fixture;
    const auto initial = initial_publication(fixture, "guard-run");
    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));
        TransitionStoreHandle transitions = persist_and_bind(store, fixture);
        ASSERT_EQ(transitions->compare_publish(fixture.artifact.owner_scope(), {}, 1, initial),
                  ProgramTransitionPublishResult::Published);
    }

    sqlite_exec(
        db.path,
        "INSERT INTO neograph_harness_program_execution_leases "
        "(owner_scope, program_run_id, lease_id, lease_json) "
        "VALUES('guard-o', 'guard-seed', 'lease-0', '{}');");

    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READWRITE, nullptr),
                  SQLITE_OK);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND "
                           "name LIKE 'neograph_harness_guard_v2_%'"),
                  48);
        {
            const std::array<std::string_view, 16> kExpectedTables = {
                "neograph_harness_runs",
                "neograph_harness_program_journal",
                "neograph_harness_program_events",
                "neograph_harness_program_effects",
                "neograph_harness_program_javascript_commands",
                "neograph_harness_program_context_publications",
                "neograph_harness_program_hook_outbox",
                "neograph_harness_program_lineage_heads",
                "neograph_harness_program_lineage_history",
                "neograph_harness_program_generations",
                "neograph_harness_program_generation_publications",
                "neograph_harness_program_lineage_runs",
                "neograph_harness_program_graph_migration_capsules",
                "neograph_harness_program_execution_leases",
                "neograph_harness_program_child_relation_heads",
                "neograph_harness_program_child_relations",
            };
            std::map<std::string, std::int64_t> counts_by_table;
            sqlite3_stmt*                       tbl_stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT tbl_name, COUNT(*) FROM sqlite_master WHERE type='trigger' AND "
                          "name LIKE 'neograph_harness_guard_v2_%' GROUP BY tbl_name;",
                          -1, &tbl_stmt, nullptr),
                      SQLITE_OK);
            while (sqlite3_step(tbl_stmt) == SQLITE_ROW) {
                counts_by_table.emplace(
                    reinterpret_cast<const char*>(sqlite3_column_text(tbl_stmt, 0)),
                    sqlite3_column_int64(tbl_stmt, 1));
            }
            sqlite3_finalize(tbl_stmt);
            EXPECT_EQ(counts_by_table.size(), kExpectedTables.size());
            for (const auto tbl : kExpectedTables) {
                EXPECT_EQ(counts_by_table[std::string(tbl)], 3) << tbl;
            }
        }
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT format_version FROM neograph_harness_v3_store_header WHERE id=1"),
                  3);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                  2);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT metadata_version FROM neograph_harness_v3_store_header WHERE id=1"),
                  1);
        EXPECT_GE(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_v3_codec_profile"), 1);

        const char* kInsertLease =
            "INSERT INTO neograph_harness_program_execution_leases "
            "(owner_scope, program_run_id, lease_id, lease_json) "
            "VALUES('guard-o', 'guard-r', 'lease-1', '{}');";
        const char* kUpdateRun =
            "UPDATE neograph_harness_runs SET status='tampered' WHERE owner_scope='tenant-persist';";
        const char* kDeleteLease =
            "DELETE FROM neograph_harness_program_execution_leases;";

        // (a) Unstamped connection without neograph_writer_generation() fails.
        for (const char* sql : {kInsertLease, kUpdateRun, kDeleteLease}) {
            const auto [rc, err] = raw_exec_rc(raw, sql);
            EXPECT_EQ(rc & 0xff, SQLITE_ERROR) << sql << " (" << err << ")";
        }

        // (b) Stale generation (0) fails with SQLITE_CONSTRAINT + guard message.
        const std::string fn(program::detail::sqlite_v3::schema::kWriterGenerationFunctionName);
        ASSERT_EQ(sqlite3_create_function_v2(
                      raw, fn.c_str(), 0, SQLITE_UTF8, nullptr,
                      [](sqlite3_context* ctx, int, sqlite3_value**) { sqlite3_result_int64(ctx, 0); },
                      nullptr, nullptr, nullptr),
                  SQLITE_OK);
        for (const char* sql : {kInsertLease, kUpdateRun, kDeleteLease}) {
            const auto [rc, err] = raw_exec_rc(raw, sql);
            EXPECT_EQ(rc & 0xff, SQLITE_CONSTRAINT) << sql << " (" << err << ")";
            EXPECT_NE(err.find("neograph: database requires a newer NeoGraph binary"), std::string::npos) << err;
        }

        // (c) Current generation succeeds; restore and drop triggers to prove self-healing on reopen.
        neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(raw);
        {
            const auto [rc, err] = raw_exec_rc(raw, kInsertLease);
            EXPECT_EQ(rc, SQLITE_OK) << err;
        }
        {
            const auto [rc, err] = raw_exec_rc(
                raw, "UPDATE neograph_harness_program_execution_leases SET lease_id='lease-2' "
                     "WHERE owner_scope='guard-o';");
            EXPECT_EQ(rc, SQLITE_OK) << err;
        }
        {
            const auto [rc, err] = raw_exec_rc(raw, kDeleteLease);
            EXPECT_EQ(rc, SQLITE_OK) << err;
        }

        std::vector<std::string> trig_names;
        sqlite3_stmt*            q = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(
                      raw,
                      "SELECT name FROM sqlite_master WHERE type='trigger' AND "
                      "name LIKE 'neograph_harness_guard_v2_%'",
                      -1, &q, nullptr),
                  SQLITE_OK);
        while (sqlite3_step(q) == SQLITE_ROW) {
            trig_names.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(q, 0)));
        }
        sqlite3_finalize(q);
        for (const auto& name : trig_names) {
            const auto [rc, err] = raw_exec_rc(raw, ("DROP TRIGGER " + name + ";").c_str());
            ASSERT_EQ(rc, SQLITE_OK) << err;
        }
        sqlite3_close(raw);
    }

    {
        SqliteHarnessRecordStore reopened(db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(reopened));
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                  SQLITE_OK);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT COUNT(*) FROM sqlite_master WHERE type='trigger' AND "
                           "name LIKE 'neograph_harness_guard_v2_%'"),
                  48);
        {
            const std::array<std::string_view, 16> kExpectedTables = {
                "neograph_harness_runs",
                "neograph_harness_program_journal",
                "neograph_harness_program_events",
                "neograph_harness_program_effects",
                "neograph_harness_program_javascript_commands",
                "neograph_harness_program_context_publications",
                "neograph_harness_program_hook_outbox",
                "neograph_harness_program_lineage_heads",
                "neograph_harness_program_lineage_history",
                "neograph_harness_program_generations",
                "neograph_harness_program_generation_publications",
                "neograph_harness_program_lineage_runs",
                "neograph_harness_program_graph_migration_capsules",
                "neograph_harness_program_execution_leases",
                "neograph_harness_program_child_relation_heads",
                "neograph_harness_program_child_relations",
            };
            std::map<std::string, std::int64_t> counts_by_table;
            sqlite3_stmt*                       tbl_stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT tbl_name, COUNT(*) FROM sqlite_master WHERE type='trigger' AND "
                          "name LIKE 'neograph_harness_guard_v2_%' GROUP BY tbl_name;",
                          -1, &tbl_stmt, nullptr),
                      SQLITE_OK);
            while (sqlite3_step(tbl_stmt) == SQLITE_ROW) {
                counts_by_table.emplace(
                    reinterpret_cast<const char*>(sqlite3_column_text(tbl_stmt, 0)),
                    sqlite3_column_int64(tbl_stmt, 1));
            }
            sqlite3_finalize(tbl_stmt);
            EXPECT_EQ(counts_by_table.size(), kExpectedTables.size());
            for (const auto tbl : kExpectedTables) {
                EXPECT_EQ(counts_by_table[std::string(tbl)], 3) << tbl;
            }
        }
        sqlite3_close(raw);
    }

    // Raising write_format = 3 is observed by an already-open store via data_version and preserved on reopen.
    {
        SqliteHarnessRecordStore live_store(db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(live_store));
        sqlite_exec(db.path, "UPDATE neograph_harness_v3_store_header SET write_format = 3 WHERE id = 1;");
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(live_store));
    }
    {
        SqliteHarnessRecordStore reopened_v3(db.path.string());
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(reopened_v3));
    }

    // Fail-closed store header & codec_profile validation cases.
    const auto expect_open_error = [&](const char* sql_mutation,
                                       program::detail::sqlite_v3::SqliteV3ErrorReason expected) {
        TempDb bad_db;
        {
            SqliteHarnessRecordStore seed(bad_db.path.string());
        }
        sqlite_exec(bad_db.path, sql_mutation);
        try {
            SqliteHarnessRecordStore fail_open(bad_db.path.string());
            FAIL() << "Expected SqliteV3Error on mutation: " << sql_mutation;
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), expected) << sql_mutation << " -> " << err.what();
        }
    };

    expect_open_error("DELETE FROM neograph_harness_v3_store_header;",
                      program::detail::sqlite_v3::SqliteV3ErrorReason::CorruptStoreHeader);
    expect_open_error("UPDATE neograph_harness_v3_store_header SET format_version = 99 WHERE id = 1;",
                      program::detail::sqlite_v3::SqliteV3ErrorReason::UnknownFormatVersion);
    expect_open_error("UPDATE neograph_harness_v3_store_header SET metadata_version = 99 WHERE id = 1;",
                      program::detail::sqlite_v3::SqliteV3ErrorReason::UnknownMetadataVersion);
    expect_open_error(
        "DROP TABLE neograph_harness_v3_store_header; "
        "CREATE TABLE neograph_harness_v3_store_header "
        "(id INTEGER PRIMARY KEY, format_version INTEGER NOT NULL, "
        "write_format INTEGER NOT NULL, metadata_version INTEGER NOT NULL) STRICT; "
        "INSERT INTO neograph_harness_v3_store_header VALUES(1, 3, 99, 1);",
        program::detail::sqlite_v3::SqliteV3ErrorReason::CorruptStoreHeader);
    expect_open_error("DROP TABLE neograph_harness_v3_codec_profile;",
                      program::detail::sqlite_v3::SqliteV3ErrorReason::CorruptStoreHeader);
}

TEST(HarnessProgramStoreTest, PureV3ReadParityAcrossAllMethodsAndResolveProgramRun) {
    TempDb        db;
    const Fixture fixture = wide_v3_fixture();
    const auto    owner   = fixture.artifact.owner_scope();

    // Build expected records for pure-v3 streams.
    auto p1 = initial_lineage_publication(fixture, "pure-main", fixture.artifact.invocation_template().budget, 10);
    {
        auto d                           = run_record_data(p1.run_record);
        d.fork_source_run_id             = "pure-fork-src";
        d.fork_source_program_version_id = fixture.version_value.id();
        d.fork_source_checkpoint_id      = "ckpt-src";
        d.fork_receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                owner, *d.fork_source_run_id, *d.fork_source_program_version_id, *d.fork_source_checkpoint_id,
                d.program_version_id, ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding(std::nullopt, json::object());
        p1.run_record = ProgramRunRecord::create(std::move(d));
        attach_initial_lineage(p1);
        MigrationPlanData mp;
        mp.source_version_id = fixture.version_value.id();
        mp.target_version_id = fixture.version_value.id();
        mp.owner_scope       = owner;
        mp.compatibility     = MigrationCompatibility::ForkCompatible;
        p1.migration_plan    = MigrationPlan::create(std::move(mp));
    }

    auto p2                    = publication_with_effect(fixture, p1);
    p2.commands                = replacement_checkpoint_entries(fixture, json{{"step", 1}});
    p2.context_publication     = context_publication("pure-main", 1);
    const auto hook_pending    = make_harness_hook_pending(owner, "pure-main");
    p2.hook_outbox_entries     = {hook_pending};
    attach_same_generation_lineage(p2, *p1.run_lineage);

    const RunBudget gen2_budget = program_replacement_remaining_budget(p2.run_record, *p2.run_lineage, 30);
    auto p_gen2 = initial_publication(fixture, "pure-gen2", gen2_budget, 30);
    attach_replacement_successor(p_gen2, *p2.run_lineage, *p1.run_generation, p2.run_record, p2.commands.back());

    auto       lease_pub   = initial_lineage_publication(fixture, "pure-lease");
    const auto active_lease = execution_lease(lease_pub, digest('8'));

    auto       synth_p1   = initial_lineage_publication(fixture, "pure-synth",
                                                        fixture.artifact.invocation_template().budget, 12);
    RunBudget  synth_after = synth_p1.run_record.remaining_budget();
    synth_after.max_dynamic_compiles -= 1;
    const auto synth_j2 = ProgramJournalRecord::create(
        {synth_p1.journal_record.id, "pure-synth", fixture.version_value.id(), fixture.bundle_value.id(), 2,
         {"root", ContinuationState::Running, 1}, synth_after, {}, std::nullopt, 22});
    auto synth_r2_data              = run_record_data(synth_p1.run_record);
    synth_r2_data.remaining_budget  = synth_after;
    synth_r2_data.journal_head      = synth_j2.id;
    synth_r2_data.updated_at_ms     = 22;
    ProgramTransitionPublication synth_p2{ProgramRunRecord::create(std::move(synth_r2_data)), synth_j2, {}, {}};
    attach_same_generation_lineage(synth_p2, *synth_p1.run_lineage);
    const auto synth_js = ProgramSource::from_javascript("child.js", "export function* main() {}");
    const auto proposal = ProgramSynthesisProposal::create(
        {owner, synth_p1.run_lineage->lineage_id(), "pure-synth", std::nullopt, synth_js, {}, {},
         relation_child_grant(), 22});
    const auto grant = ProgramChildSynthesisGrant::create(
        {owner, "pure-synth", fixture.version_value.id(),
         fixture.version_value.policy_snapshot().fingerprint(),
         synth_p1.run_lineage->lineage_id(), synth_p1.run_lineage->id(), digest('a'),
         program_synthesis_source_identity(synth_js), digest('b'), digest('c'), {}, {},
         relation_child_grant(), ExecutionGuarantee::Strict});
    const auto reservation = ProgramSynthesisReservation::create(
        {proposal.id(), synth_p1.run_lineage->lineage_id(), synth_p1.run_lineage->id(),
         synth_p2.run_lineage->id(), synth_p1.run_lineage->remaining_budget(), synth_after});
    const auto synth_rec = ProgramChildSynthesisRecord::create(
        {proposal, grant,
         {fixture.version_value, synth_p1.run_record, *synth_p1.run_lineage, *synth_p1.run_generation, RunBudget{}},
         reservation, "child_0", 1, "", ProgramChildSynthesisState::Reserved, json::object(), ""});
    synth_p2.child_synthesis_records = {synth_rec};

    auto cap_p1     = initial_lineage_publication(fixture, "pure-capsule");
    auto safe_point = capture_harness_v3_safe_point(program_root_core_thread_id("pure-capsule", digest('4')));
    const auto capsule = GraphMigrationCapsule::seal(*cap_p1.run_generation, *cap_p1.run_lineage,
                                                     fixture.version_value, safe_point);
    auto cap_p2 = takeover_shaped_publication(fixture, cap_p1, cap_p1.journal_record, 1, 20);
    attach_same_generation_lineage(cap_p2, *cap_p1.run_lineage);

    auto kid_open_rec = relation_child("pure-kid-open", ProgramChildState::Dispatched);
    kid_open_rec.invocation.parent_run_id = "pure-main";
    auto kid_done_rec = relation_child("pure-kid-closed", ProgramChildState::Completed);
    kid_done_rec.invocation.parent_run_id = "pure-main";
    kid_done_rec.terminal_result          = relation_child_result(fixture, "pure-kid-closed");
    RunBudget perm_one = relation_child_grant();
    perm_one.max_concurrency  = 0;
    perm_one.max_child_depth  = 0;
    perm_one.max_node_retries = std::nullopt;
    RunBudget perm_two{200, 20, 20, 0, 2, 2, 0, 0, 2, std::nullopt};
    const auto rel_head1 = ProgramChildRelationHead::create(
        ProgramChildRelationHeadData{owner, "pure-main", 1, 1, 1, perm_one, false, ""});
    const auto rel_row1 = ProgramChildRelation::create(
        ProgramChildRelationData{owner, "pure-main", 0, kid_open_rec, 1});
    const auto rel_head2 = ProgramChildRelationHead::create(
        ProgramChildRelationHeadData{owner, "pure-main", 2, 2, 1, perm_two, false, ""});
    const auto rel_row2 = ProgramChildRelation::create(
        ProgramChildRelationData{owner, "pure-main", 1, kid_done_rec, 1});

    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        (void)persist_and_bind(store, fixture);

        write_v3_pub_to_harness(*store, p1, {}, 1, {{}, {}, false, false, false, false, true});
        write_v3_pub_to_harness(*store, p2, p1.journal_record.id, 1, {{}, {}, true, true});
        write_v3_pub_to_harness(*store, p_gen2, {}, 1, {{}, {}, false, true});

        write_v3_pub_to_harness(*store, lease_pub, {}, 1, {}, nullptr, &active_lease);
        write_v3_pub_to_harness(*store, synth_p1, {}, 1);
        write_v3_pub_to_harness(*store, synth_p2, synth_p1.journal_record.id, 1, {{}, {}, true, true});
        write_v3_pub_to_harness(*store, cap_p1, {}, 1);
        write_v3_pub_to_harness(*store, cap_p2, cap_p1.journal_record.id, 1, {{}, {}, true, true},
                                nullptr, nullptr, &capsule);

        const program::detail::transition::RunRefRead parent_ref{
            "pure-main", p2.journal_record.sequence, p2.run_record.continuation().fence, p2.journal_record.id};
        write_v3_relation_to_harness(*store, owner, rel_row1, rel_head1, std::nullopt, parent_ref);
        write_v3_relation_to_harness(*store, owner, rel_row2, rel_head2, rel_head1, parent_ref);
    }

    // Pure-v3 wrapper rows have empty v2 head columns (`journal_head = ''`).
    raw_insert_v3_wrapper_row(db.path, fixture.artifact, "pure-main", json{{"status", "v3-only"}});
    raw_insert_v3_wrapper_row(db.path, fixture.artifact, "pure-gen2", json{{"status", "v3-gen2"}});

    // Confirm zero legacy Program head rows exist (`journal_head <> ''`) and reopen cold.
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
        EXPECT_EQ(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_runs WHERE journal_head<>''"), 0);
        sqlite3_close(raw);
    }

    auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
    EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
    TransitionStoreHandle t =
        require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);

    // 1. resolve_program_run (and wrong owner)
    const auto resolved_main = reopened->resolve_program_run(owner, "pure-main");
    ASSERT_TRUE(resolved_main.has_value());
    EXPECT_EQ(resolved_main->run_record().serialize_canonical(), p2.run_record.serialize_canonical());
    EXPECT_EQ(resolved_main->projection(), json({{"status", "v3-only"}}));
    EXPECT_FALSE(reopened->resolve_program_run("other-owner", "pure-main").has_value());

    const auto resolved_gen2 = reopened->resolve_program_run(owner, "pure-gen2");
    ASSERT_TRUE(resolved_gen2.has_value());
    EXPECT_EQ(resolved_gen2->run_record().id(), p_gen2.run_record.id());

    // 2. load + latest + publication heads
    ASSERT_TRUE(t->load(owner, "pure-main").has_value());
    EXPECT_EQ(t->load(owner, "pure-main")->id(), p2.run_record.id());
    EXPECT_FALSE(t->load("other-owner", "pure-main").has_value());

    ASSERT_TRUE(t->latest(owner, "pure-main").has_value());
    EXPECT_EQ(t->latest(owner, "pure-main")->id, p2.journal_record.id);

    const auto pub_head = t->load_run_publication_head(owner, "pure-main");
    ASSERT_TRUE(pub_head.has_value());
    EXPECT_EQ(pub_head->run_record.id(), p2.run_record.id());
    EXPECT_EQ(pub_head->journal_record.id, p2.journal_record.id);

    const auto cmd_head = t->load_command_publication_head(owner, "pure-main");
    ASSERT_TRUE(cmd_head.has_value());
    ASSERT_TRUE(cmd_head->latest_command.has_value());
    EXPECT_EQ(cmd_head->latest_command->sequence(), 2U);

    // 3. events, effects, js commands, context, hook outbox, verify_stored_history, syntheses, migration_plan
    EXPECT_EQ(t->load_events(owner, "pure-main", 0).size(), 2U);
    EXPECT_EQ(t->load_events(owner, "pure-main", 1).size(), 1U);
    EXPECT_TRUE(t->load_events(owner, "pure-main", 100).empty());

    EXPECT_EQ(t->load_effects(owner, "pure-main", 0).size(), 1U);
    EXPECT_TRUE(t->load_effects(owner, "pure-main", 1).empty());

    EXPECT_EQ(t->load_javascript_commands(owner, "pure-main", 0).size(), 2U);
    EXPECT_EQ(t->load_javascript_commands(owner, "pure-main", 1).size(), 1U);
    EXPECT_TRUE(t->load_javascript_commands(owner, "pure-main", 2).empty());

    EXPECT_EQ(t->load_context_publications(owner, "pure-main", 0).size(), 1U);
    EXPECT_TRUE(t->load_context_publications(owner, "pure-main", 1).empty());

    const auto hooks = t->load_hook_outbox_entries(owner, "pure-main");
    ASSERT_EQ(hooks.size(), 1U);
    EXPECT_EQ(hooks[0].id(), hook_pending.id());
    EXPECT_NO_THROW(t->verify_stored_history(owner, "pure-main"));

    const auto synths = t->load_child_syntheses(owner, "pure-synth");
    ASSERT_EQ(synths.size(), 1U);
    EXPECT_EQ(synths[0].id(), synth_rec.id());

    const auto mig = t->load_migration_plan(owner, "pure-main");
    ASSERT_TRUE(mig.has_value());
    EXPECT_EQ(mig->id(), p1.migration_plan->id());

    // 4. lineage, run_lineage, lineage_head, generation, generation_initial_publication
    const auto lin = t->load_lineage(owner, p1.run_lineage->lineage_id());
    ASSERT_TRUE(lin.has_value());
    EXPECT_EQ(lin->id(), p_gen2.run_lineage->id());

    const auto rlin1 = t->load_run_lineage(owner, "pure-main");
    ASSERT_TRUE(rlin1.has_value());
    EXPECT_EQ(rlin1->id(), p_gen2.run_lineage->id());
    const auto rlin2 = t->load_run_lineage(owner, "pure-gen2");
    ASSERT_TRUE(rlin2.has_value());
    EXPECT_EQ(rlin2->id(), p_gen2.run_lineage->id());

    const auto hist1 = t->load_lineage_head(owner, p1.run_lineage->lineage_id(), p1.run_lineage->id());
    ASSERT_TRUE(hist1.has_value());
    EXPECT_EQ(hist1->id(), p1.run_lineage->id());

    const auto gen1 = t->load_generation(owner, p1.run_lineage->lineage_id(), 1);
    const auto gen2 = t->load_generation(owner, p1.run_lineage->lineage_id(), 2);
    ASSERT_TRUE(gen1.has_value());
    ASSERT_TRUE(gen2.has_value());
    EXPECT_EQ(gen1->id(), p1.run_generation->id());
    EXPECT_EQ(gen2->id(), p_gen2.run_generation->id());

    const auto gp1 = t->load_generation_initial_publication(owner, p1.run_lineage->lineage_id(), 1);
    const auto gp2 = t->load_generation_initial_publication(owner, p1.run_lineage->lineage_id(), 2);
    ASSERT_TRUE(gp1.has_value());
    ASSERT_TRUE(gp2.has_value());
    EXPECT_EQ(gp1->journal_record.id, p1.journal_record.id);
    EXPECT_EQ(gp2->journal_record.id, p_gen2.journal_record.id);

    // 5. graph_migration_capsule, execution_lease
    const auto cap_loaded =
        t->load_graph_migration_capsule(owner, "pure-capsule", cap_p1.run_lineage->id());
    ASSERT_TRUE(cap_loaded.has_value());
    EXPECT_EQ(cap_loaded->id(), capsule.id());

    const auto lease_loaded = t->load_execution_lease(owner, "pure-lease");
    ASSERT_TRUE(lease_loaded.has_value());
    EXPECT_EQ(lease_loaded->id(), active_lease.id());

    // 6. child_relation_head, child_relation, child_relations (all vs open_only)
    const auto rhead = t->load_child_relation_head(owner, "pure-main");
    ASSERT_TRUE(rhead.has_value());
    EXPECT_EQ(rhead->id(), rel_head2.id());

    const auto r1 = t->load_child_relation(owner, "pure-main", "pure-kid-open");
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->id(), rel_row1.id());
    EXPECT_FALSE(t->load_child_relation("other-owner", "pure-main", "pure-kid-open").has_value());

    EXPECT_EQ(t->load_child_relations(owner, "pure-main", false).size(), 2U);
    const auto open_kids = t->load_child_relations(owner, "pure-main", true);
    ASSERT_EQ(open_kids.size(), 1U);
    EXPECT_EQ(open_kids[0].child_run_id(), "pure-kid-open");

    // 7. effective runtime state, out-of-range after_sequence parity, and absent alias row.
    const auto eff_state = t->load_effective_runtime_state(owner, "pure-main");
    ASSERT_EQ(eff_state.context_publications.size(), 1U);
    EXPECT_EQ(eff_state.context_publications[0].epoch.id(), p2.context_publication->epoch.id());
    ASSERT_EQ(eff_state.hook_outbox_entries.size(), 1U);
    EXPECT_EQ(eff_state.hook_outbox_entries[0].id(), hook_pending.id());

    constexpr auto kOutOfRangeSeq = static_cast<std::uint64_t>(INT64_MAX) + 1;
    EXPECT_THROW((void)t->load_events(owner, "pure-main", kOutOfRangeSeq), std::invalid_argument);
    EXPECT_THROW((void)t->load_effects(owner, "pure-main", kOutOfRangeSeq), std::invalid_argument);
    EXPECT_THROW((void)t->load_javascript_commands(owner, "pure-main", kOutOfRangeSeq),
                 std::invalid_argument);
    EXPECT_THROW((void)t->load_context_publications(owner, "pure-main", kOutOfRangeSeq),
                 std::invalid_argument);

    EXPECT_FALSE(reopened->resolve_program_run(owner, "pure-synth").has_value());

    // 8. Pure-v3 save_contract_run / load_contract_run (with and without alias row).
    {
        TempDb pure_contract_db;
        const auto [cfix, cmanifest] = contract_v3_fixture();
        const auto c_owner           = cfix.artifact.owner_scope();
        const auto cp1 = initial_lineage_publication(
            cfix, "pure-contract", cfix.artifact.invocation_template().budget, 10);
        auto cp2 = terminal_publication(
            cfix, cp1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(cp2, *cp1.run_lineage);
        const auto cp_no_alias = initial_lineage_publication(
            cfix, "pure-contract-no-alias", cfix.artifact.invocation_template().budget, 10);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(pure_contract_db.path.string());
            (void)persist_and_bind(store, cfix);
            write_v3_pub_to_harness(*store, cp1, {}, 1, {{}, {}, false, false, false, false, true});
            write_v3_pub_to_harness(*store, cp2, cp1.journal_record.id, 1, {{}, {}, true, true});
            write_v3_pub_to_harness(*store, cp_no_alias, {}, 1);
        }
        raw_insert_v3_wrapper_row(
            pure_contract_db.path, cfix.artifact, "pure-contract", json{{"status", "completed"}});

        auto creopened = std::make_shared<SqliteHarnessRecordStore>(pure_contract_db.path.string());
        const auto published_contract =
            make_verified_published_contract_run(cmanifest, cfix.artifact, cp2.run_record);
        EXPECT_NO_THROW(
            creopened->save_contract_run(cfix.artifact, cp2.run_record, published_contract));
        const auto loaded_contract =
            creopened->load_contract_run(cfix.artifact, cp2.run_record);
        ASSERT_TRUE(loaded_contract.has_value());
        EXPECT_EQ(loaded_contract->serialize_canonical(),
                  published_contract.serialize_canonical());

        ContractRun unaliased_contract(cmanifest);
        unaliased_contract.begin_attempt();
        EXPECT_THROW(
            creopened->save_contract_run(cfix.artifact, cp_no_alias.run_record, unaliased_contract),
            std::invalid_argument);
    }

    // 9. Corrupt pure-v3 alias JSON & missing artifact throws from resolve_program_run.
    {
        TempDb alias_db;
        const auto ap1 = initial_lineage_publication(
            fixture, "pure-alias-err", fixture.artifact.invocation_template().budget, 10);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(alias_db.path.string());
            (void)persist_and_bind(store, fixture);
            write_v3_pub_to_harness(*store, ap1, {}, 1, {{}, {}, false, false, false, false, true});
        }
        raw_insert_v3_wrapper_row(alias_db.path, fixture.artifact, "pure-alias-err", json{{"status", "v3"}});
        const std::string storage_id = harness_storage_run_id_for_test(owner, "pure-alias-err");

        sqlite_exec(
            alias_db.path,
            ("UPDATE neograph_harness_runs SET record_json = '{\"owner_scope\":\"" + owner +
             "\"}' WHERE run_id = '" + storage_id + "';")
                .c_str());
        {
            auto rs = std::make_shared<SqliteHarnessRecordStore>(alias_db.path.string());
            EXPECT_THROW((void)rs->resolve_program_run(owner, "pure-alias-err"),
                         std::invalid_argument);
        }

        sqlite_exec(
            alias_db.path,
            ("UPDATE neograph_harness_runs SET record_json = '{\"owner_scope\":\"wrong-owner\","
             "\"projection\":{}}' WHERE run_id = '" + storage_id + "';")
                .c_str());
        {
            auto rs = std::make_shared<SqliteHarnessRecordStore>(alias_db.path.string());
            EXPECT_THROW((void)rs->resolve_program_run(owner, "pure-alias-err"),
                         std::invalid_argument);
        }

        const std::string good_alias =
            json{{"artifact_id", fixture.artifact.artifact_id()},
                 {"owner_scope", owner},
                 {"run_id", "pure-alias-err"},
                 {"projection", json{{"status", "v3"}}}}
                .dump();
        sqlite_exec(alias_db.path,
                    ("UPDATE neograph_harness_runs SET record_json = '" + good_alias +
                     "' WHERE run_id = '" + storage_id + "';")
                        .c_str());
        sqlite_exec(alias_db.path,
                    "PRAGMA foreign_keys=OFF; DELETE FROM neograph_harness_artifacts;");
        {
            auto rs = std::make_shared<SqliteHarnessRecordStore>(alias_db.path.string());
            EXPECT_THROW((void)rs->resolve_program_run(owner, "pure-alias-err"),
                         std::invalid_argument);
        }
    }

    // 10. Multi-byte UTF-8 owner_scope and run_id end-to-end through SqliteHarnessRecordStore.
    {
        TempDb            utf8_db;
        Fixture           uf;
        const std::string utf8_owner = "\xED\x85\x8C\xEB\x84\x8C\xED\x8A\xB8-\xCE\xB1";
        const std::string utf8_run   = "\xEC\x8B\xA4\xED\x96\x89-\xCE\xB2";
        uf.registry_value            = registry();
        uf.bundle_value              = bundle(uf.registry_value);
        uf.profile_value             = profile(uf.registry_value);
        PolicySnapshotBuilder ub;
        ub.id("persist-policy-utf8")
            .semantic_version("1.0.0")
            .owner_scope(utf8_owner)
            .admission_profile(uf.profile_value)
            .budget_ceiling({1000, 100, 100, 1, 10, 100, 1, 1, 1});
        uf.policy_value  = std::move(ub).build();
        uf.version_value = ProgramVersion(ProgramVersionData(
            uf.bundle_value.id(), uf.profile_value, uf.policy_value, {}, uf.policy_value.owner_scope(),
            CoreMaterializationReceipt{"persist-compiler/v1", uf.registry_value.fingerprint(),
                                       uf.bundle_value.core_plan_identities(), {}}));
        uf.artifact = HarnessProgramArtifactRecord::create(
            "artifact-utf8", utf8_owner, uf.bundle_value, uf.version_value,
            HarnessInvocationTemplate{json{{"request", "hello"}}, budget()},
            json{{"status", "queued"}});
        const auto u_pub = initial_lineage_publication(uf, utf8_run);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(utf8_db.path.string());
            (void)persist_and_bind(store, uf);
            write_v3_pub_to_harness(*store, u_pub, {}, 1, {{}, {}, false, false, false, false, true});
        }
        raw_insert_v3_wrapper_row(utf8_db.path, uf.artifact, utf8_run, json{{"status", "utf8"}});

        auto reopened_u = std::make_shared<SqliteHarnessRecordStore>(utf8_db.path.string());
        TransitionStoreHandle tu =
            require_harness_program_adapter_store(reopened_u)->bind_program_transitions(uf.artifact);
        const auto resolved_u = reopened_u->resolve_program_run(utf8_owner, utf8_run);
        ASSERT_TRUE(resolved_u.has_value());
        EXPECT_EQ(resolved_u->run_record().id(), u_pub.run_record.id());
        EXPECT_EQ(resolved_u->owner_scope(), utf8_owner);
        EXPECT_EQ(tu->load(utf8_owner, utf8_run)->id(), u_pub.run_record.id());
        EXPECT_EQ(tu->latest(utf8_owner, utf8_run)->id, u_pub.journal_record.id);
    }

    // 11. Pure-v3 after_next_program_run_read_for_testing snapshot isolation across WAL connections.
    {
        TempDb     snap_db;
        const auto sp1 = initial_lineage_publication(
            fixture, "pure-snap", fixture.artifact.invocation_template().budget, 10);
        auto sp2 = terminal_publication(
            fixture, sp1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(sp2, *sp1.run_lineage);
        auto writer_store = std::make_shared<SqliteHarnessRecordStore>(snap_db.path.string());
        (void)persist_and_bind(writer_store, fixture);
        write_v3_pub_to_harness(*writer_store, sp1, {}, 1, {{}, {}, false, false, false, false, true});

        auto reader_store = std::make_shared<SqliteHarnessRecordStore>(snap_db.path.string());
        TransitionStoreHandle reader = reader_store->bind_program_transitions(fixture.artifact);
        bool                  published = false;
        reader_store->after_next_program_run_read_for_testing([&] {
            write_v3_pub_to_harness(*writer_store, sp2, sp1.journal_record.id, 1, {{}, {}, true, true});
            published = true;
        });
        const auto first_head = reader->latest(owner, "pure-snap");
        EXPECT_TRUE(published);
        ASSERT_TRUE(first_head.has_value());
        EXPECT_EQ(first_head->id, sp1.journal_record.id);

        const auto second_head = reader->latest(owner, "pure-snap");
        ASSERT_TRUE(second_head.has_value());
        EXPECT_EQ(second_head->id, sp2.journal_record.id);
    }

    // 12. Pure-v3 program/% wrapper rows with program_run_id='' and terminal status are excluded from cleanup_retained.
    {
        TempDb     ret_db;
        const auto ret_p1 = initial_lineage_publication(
            fixture, "pure-retained", fixture.artifact.invocation_template().budget, 10);
        const std::string ret_storage_id = harness_storage_run_id_for_test(owner, "pure-retained");
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(ret_db.path.string());
            (void)persist_and_bind(store, fixture);
            write_v3_pub_to_harness(*store, ret_p1, {}, 1, {{}, {}, false, false, false, false, true});
            store->save_artifact(
                "regular_art", {{"artifact_id", "regular_art"}, {"request", json::object()}});
            store->save_run("regular_done", {{"run_id", "regular_done"},
                                             {"artifact_id", "regular_art"},
                                             {"revision_digest", "rev"},
                                             {"protocol_version", "proto"},
                                             {"profile", "prof"},
                                             {"status", "completed"},
                                             {"source_run_id", ""}});
        }
        raw_insert_v3_wrapper_row(
            ret_db.path, fixture.artifact, "pure-retained", json{{"status", "completed"}});
        sqlite_exec(ret_db.path,
                    ("UPDATE neograph_harness_runs SET status = 'completed' WHERE run_id = '" +
                     ret_storage_id + "';")
                        .c_str());

        auto ret_store = std::make_shared<SqliteHarnessRecordStore>(ret_db.path.string());
        HarnessRetentionPolicy ret_policy;
        ret_policy.max_runs      = 0;
        ret_policy.max_artifacts = 0;
        const auto cleaned       = ret_store->cleanup_retained(ret_policy);
        EXPECT_EQ(cleaned.run_ids, std::vector<std::string>({"regular_done"}));
        EXPECT_EQ(cleaned.artifact_ids, std::vector<std::string>({"regular_art"}));
        EXPECT_FALSE(ret_store->load_run("regular_done").has_value());
        const auto resolved_ret = ret_store->resolve_program_run(owner, "pure-retained");
        ASSERT_TRUE(resolved_ret.has_value());
        EXPECT_EQ(resolved_ret->run_record().id(), ret_p1.run_record.id());

        const auto cleaned_again = ret_store->cleanup_retained(ret_policy);
        EXPECT_TRUE(cleaned_again.run_ids.empty());
        EXPECT_TRUE(cleaned_again.artifact_ids.empty());
        const auto resolved_again = ret_store->resolve_program_run(owner, "pure-retained");
        ASSERT_TRUE(resolved_again.has_value());
        EXPECT_EQ(resolved_again->run_record().id(), ret_p1.run_record.id());
    }
}

TEST(HarnessProgramStoreTest, MixedFormatCoexistenceV3SeededSplicedReadsAndDualStreamLayout) {
    TempDb        db;
    const Fixture fixture = wide_v3_fixture();
    const auto    owner   = fixture.artifact.owner_scope();

    // Run A: v2-only.
    const auto v2_only = initial_lineage_publication(
        fixture, "mix-v2-only", fixture.artifact.invocation_template().budget, 10);

    // Run B: pure-v3.
    const auto v3_only = initial_lineage_publication(
        fixture, "mix-v3-only", fixture.artifact.invocation_template().budget, 10);

    // Run C: v2 initial + v3 continuation (V3Seeded).
    const auto seeded1 = initial_lineage_publication(
        fixture, "mix-seeded", fixture.artifact.invocation_template().budget, 10);
    auto seeded2                    = publication_with_effect(fixture, seeded1);
    const auto seeded_cmds          = replacement_checkpoint_entries(fixture, json{{"step", 1}});
    seeded2.commands                = {seeded_cmds.front()};
    seeded2.context_publication     = context_publication("mix-seeded", 1);
    const auto seeded_hook_pending  = make_harness_hook_pending(owner, "mix-seeded");
    seeded2.hook_outbox_entries     = {seeded_hook_pending};
    attach_same_generation_lineage(seeded2, *seeded1.run_lineage);

    const auto lease_seed1 = initial_lineage_publication(
        fixture, "mix-seeded-lease", fixture.artifact.invocation_template().budget, 10);
    const auto seeded_lease_v2 = execution_lease(lease_seed1, digest('8'));
    auto lease_seed2 = commandless_running_checkpoint_publication(
        fixture, lease_seed1, *lease_seed1.run_lineage);
    const auto seeded_lease_v3 = execution_lease(lease_seed2, digest('9'));

    auto mig_src1 = initial_lineage_publication(
        fixture, "mix-seeded-fork-src", fixture.artifact.invocation_template().budget, 10);
    mig_src1.context_publication = context_publication("mix-seeded-fork-src", 1);
    auto mig_src2                = publication_with_effect(fixture, mig_src1);
    mig_src2.context_publication.reset();
    attach_same_generation_lineage(mig_src2, *mig_src1.run_lineage);
    RunBudget debited_mig_src;
    debited_mig_src.max_concurrency = mig_src2.run_lineage->remaining_budget().max_concurrency;
    auto mig_seed1                  = initial_publication(
        fixture, "mix-seeded-mig", mig_src2.run_lineage->remaining_budget(), 20);
    mig_seed1.context_publication = context_publication("mix-seeded-mig", 1);
    attach_fork_receipt(mig_seed1, mig_src2.run_record);
    mig_seed1.migration_plan = MigrationPlan::create(MigrationPlanData{
        fixture.version_value.id(), fixture.version_value.id(), owner,
        MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_initial_lineage(mig_seed1);
    mig_seed1.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        mig_src2.run_lineage->owner_scope(), mig_src2.run_lineage->lineage_id(),
        mig_src2.run_lineage->root_run_id(), mig_src2.run_lineage->active_generation(),
        mig_src2.run_lineage->active_generation_id(), mig_src2.run_lineage->active_run_record_id(),
        mig_src2.run_lineage->active_journal_head(), debited_mig_src,
        mig_src2.run_lineage->inflight_reservation(), mig_src2.run_lineage->id(),
        mig_src2.run_lineage->created_at_ms(), mig_seed1.run_record.updated_at_ms(),
        mig_src2.run_lineage->committed_descendant_budget()});
    auto mig_seed2 = terminal_publication(
        fixture, mig_seed1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 30);
    {
        auto d                           = run_record_data(mig_seed2.run_record);
        d.fork_receipt                   = mig_seed1.run_record.fork_receipt();
        d.fork_source_run_id             = mig_seed1.run_record.fork_source_run_id();
        d.fork_source_program_version_id = mig_seed1.run_record.fork_source_program_version_id();
        d.fork_source_checkpoint_id      = mig_seed1.run_record.fork_source_checkpoint_id();
        mig_seed2.run_record             = ProgramRunRecord::create(std::move(d));
    }
    attach_same_generation_lineage(mig_seed2, *mig_seed1.run_lineage);

    auto seeded_kid_v2 = relation_child("mix-kid-v2", ProgramChildState::Dispatched);
    seeded_kid_v2.invocation.parent_run_id = "mix-seeded";

    auto seeded3 = initial_publication(fixture, "mix-seeded", fixture.artifact.invocation_template().budget, 30);
    {
        auto resumed = seeded2.run_record.pending_effect()->submit(
            seeded2.run_record.pending_effect()->call_id(),
            seeded2.run_record.pending_effect()->effect_id(),
            json{{"ok", true}}, 30);
        ASSERT_EQ(resumed.disposition, ProgramPendingDisposition::Applied);
        ProgramPendingEffectData eff2_fields;
        eff2_fields.operation_id         = "root";
        eff2_fields.call_id              = "effect-call-2";
        eff2_fields.effect_id            = "effect-two";
        eff2_fields.result_schema        = json{{"type", "object"}, {"additionalProperties", true}};
        eff2_fields.payload              = json{{"kind", "publish"}};
        eff2_fields.expires_at_unix_ms   = 5000;
        eff2_fields.effect_mode          = EffectMode::Brokered;
        eff2_fields.idempotency          = ProgramEffectIdempotency::NonIdempotent;
        eff2_fields.core_node            = "main";
        eff2_fields.core_interrupt_value = json{{"value", "effect-2"}};
        const ProgramPendingEffect eff2_data(std::move(eff2_fields));
        const CoreCheckpointIdentity checkpoint{
            "main", digest('5'),
            program_root_core_thread_id("mix-seeded", digest('5')),
            "checkpoint-two", graph::CHECKPOINT_SCHEMA_VERSION};
        const RunBudget seeded3_budget = seeded2.run_record.remaining_budget();
        const auto      j3             = ProgramJournalRecord::create({
            seeded2.journal_record.id, "mix-seeded", fixture.version_value.id(),
            fixture.bundle_value.id(), 3, {"root", ContinuationState::Interrupted, 1},
            seeded3_budget, {}, checkpoint, 30});
        ProgramResultData result_data;
        result_data.status             = ProgramTerminalStatus::Interrupted;
        result_data.run_id             = "mix-seeded";
        result_data.program_version_id = fixture.version_value.id();
        result_data.bundle_id          = fixture.bundle_value.id();
        result_data.attempt            = 1;
        result_data.output             = json::object();
        result_data.remaining_budget   = seeded3_budget;
        result_data.checkpoint         = checkpoint;
        result_data.interrupt = ProgramInterrupt{
            eff2_data.core_node(), eff2_data.core_interrupt_value(), std::nullopt, eff2_data};
        ProgramRunRecordData d = run_record_data(seeded2.run_record);
        d.exact_checkpoint     = checkpoint;
        d.pending_effect       = eff2_data;
        d.terminal_result      = ProgramResult::create(std::move(result_data));
        d.continuation         = j3.continuation;
        d.remaining_budget     = seeded3_budget;
        d.journal_head         = j3.id;
        d.event_sequence       = 3;
        d.effect_sequence      = 2;
        d.updated_at_ms        = 30;
        seeded3.run_record     = ProgramRunRecord::create(std::move(d));
        seeded3.journal_record = j3;
        seeded3.events = {event(fixture, "mix-seeded", 3, ProgramEventKind::Terminal,
                                ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 30)};
        seeded3.effects = {ProgramEffectOutboxEntry(2, eff2_data)};
        seeded3.commands = {seeded_cmds.back()};
        seeded3.context_publication =
            context_publication("mix-seeded", 2, seeded2.context_publication->epoch.id());
        seeded3.hook_outbox_entries = {advance_harness_hook_dispatched(seeded_hook_pending)};
        attach_same_generation_lineage(seeded3, *seeded2.run_lineage);
    }

    ProgramChildRelationHead seeded_rel_head_v2 =
        ProgramChildRelationHead::empty(owner, "mix-seeded");
    std::optional<ProgramChildRelation> seeded_rel_row_v2;
    ProgramChildRelationHead rel_head_v3_close =
        ProgramChildRelationHead::empty(owner, "mix-seeded");
    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle t = persist_and_bind(store, fixture);

        // V2 writes for mix-v2-only, mix-seeded, and mix-seeded-lease.
        ASSERT_EQ(t->compare_publish(owner, {}, 1, v2_only), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, seeded1), ProgramTransitionPublishResult::Published);
        const auto rel_out = t->insert_child_relation(owner, "mix-seeded", 1, seeded_kid_v2);
        ASSERT_EQ(rel_out.status, ProgramChildRelationStatus::Applied);
        seeded_rel_head_v2 = *rel_out.head;
        seeded_rel_row_v2  = rel_out.relation;
        ASSERT_EQ(t->compare_publish(owner, seeded1.journal_record.id, 1, seeded2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish_execution(owner, {}, 1, lease_seed1, std::nullopt, seeded_lease_v2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, mig_src1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, mig_src1.journal_record.id, 1, mig_src2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, mig_seed1), ProgramTransitionPublishResult::Published);

        // V3 write for mix-v3-only (keeping write_format=2 here first to test v2->v3 write guards below,
        // then we test write_format=3 on reopened stores too) -> write mix-v3-only, mix-seeded, mix-seeded-lease, mix-seeded-mig.
        write_v3_pub_to_harness(*store, v3_only, {}, 1, {{}, {}, false, false, false, false, false});
        write_v3_pub_to_harness(*store, seeded3, seeded2.journal_record.id, 1,
                                {{}, {}, true, true, true, true, false, seeded2.run_record.terminal_result()});
        write_v3_pub_to_harness(*store, lease_seed2, lease_seed1.journal_record.id, 1,
                                {{}, {}, true, true, true, true, false},
                                &seeded_lease_v2, &seeded_lease_v3);
        write_v3_pub_to_harness(*store, mig_seed2, mig_seed1.journal_record.id, 1,
                                {{}, {}, true, true, true, true, false});

        auto seeded_kid_v3 = relation_child("mix-kid-v3", ProgramChildState::Publishing);
        seeded_kid_v3.invocation.parent_run_id = "mix-seeded";
        RunBudget perm_seeded = seeded_rel_head_v2.committed_budget();
        perm_seeded.wall_time_ms += seeded_kid_v3.invocation.granted_budget.wall_time_ms;
        perm_seeded.model_tokens += seeded_kid_v3.invocation.granted_budget.model_tokens;
        perm_seeded.monetary_microunits +=
            seeded_kid_v3.invocation.granted_budget.monetary_microunits;
        perm_seeded.max_program_operations +=
            seeded_kid_v3.invocation.granted_budget.max_program_operations;
        perm_seeded.max_core_steps += seeded_kid_v3.invocation.granted_budget.max_core_steps;
        perm_seeded.max_dynamic_compiles +=
            seeded_kid_v3.invocation.granted_budget.max_dynamic_compiles;
        perm_seeded.max_total_children +=
            1 + seeded_kid_v3.invocation.granted_budget.max_total_children;
        const auto rel_head_v3 = ProgramChildRelationHead::create(ProgramChildRelationHeadData{
            owner, "mix-seeded", seeded_rel_head_v2.epoch() + 1,
            seeded_rel_head_v2.count() + 1, seeded_rel_head_v2.open_count() + 1,
            perm_seeded, false, ""});
        const auto rel_row_v3 = ProgramChildRelation::create(
            ProgramChildRelationData{owner, "mix-seeded", 1, seeded_kid_v3, 1});
        const program::detail::transition::RunRefRead parent_ref{
            "mix-seeded", seeded3.journal_record.sequence, seeded3.run_record.continuation().fence,
            seeded3.journal_record.id};
        write_v3_relation_to_harness(*store, owner, rel_row_v3, rel_head_v3, seeded_rel_head_v2,
                                     parent_ref, true);

        // Update/close inherited v2 child row (mix-kid-v2) inside v3 so spliced open_only & row_version override work.
        ASSERT_TRUE(seeded_rel_row_v2.has_value());
        auto closed_v2_child             = seeded_rel_row_v2->child();
        closed_v2_child.state            = ProgramChildState::Completed;
        closed_v2_child.terminal_result  = relation_child_result(fixture, "mix-kid-v2");
        const auto rel_row_v2_close = ProgramChildRelation::create(ProgramChildRelationData{
            owner, "mix-seeded", seeded_rel_row_v2->ordinal(), closed_v2_child,
            seeded_rel_row_v2->row_version() + 1});
        rel_head_v3_close = ProgramChildRelationHead::create(ProgramChildRelationHeadData{
            owner, "mix-seeded", rel_head_v3.epoch() + 1,
            rel_head_v3.count(), rel_head_v3.open_count() - 1,
            rel_head_v3.committed_budget(), false, ""});
        write_v3_relation_to_harness(*store, owner, rel_row_v2_close, rel_head_v3_close, rel_head_v3,
                                     parent_ref, false);
    }
    raw_insert_v3_wrapper_row(db.path, fixture.artifact, "mix-v3-only", json{{"status", "v3"}});

    {
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);

        EXPECT_EQ(t->load(owner, "mix-v2-only")->id(), v2_only.run_record.id());
        EXPECT_EQ(reopened->resolve_program_run(owner, "mix-v2-only")->run_record().id(),
                  v2_only.run_record.id());

        EXPECT_EQ(t->load(owner, "mix-v3-only")->id(), v3_only.run_record.id());
        EXPECT_EQ(reopened->resolve_program_run(owner, "mix-v3-only")->run_record().id(),
                  v3_only.run_record.id());

        // V3Seeded splicing and resolve_program_run (live v3 head, NOT stale v2 head).
        EXPECT_EQ(t->load(owner, "mix-seeded")->id(), seeded3.run_record.id());
        const auto resolved_seeded = reopened->resolve_program_run(owner, "mix-seeded");
        ASSERT_TRUE(resolved_seeded.has_value());
        EXPECT_EQ(resolved_seeded->run_record().id(), seeded3.run_record.id());
        EXPECT_EQ(resolved_seeded->run_record().journal_head(), seeded3.journal_record.id);

        const auto seeded_latest = t->latest(owner, "mix-seeded");
        ASSERT_TRUE(seeded_latest.has_value());
        EXPECT_EQ(seeded_latest->id, seeded3.journal_record.id);
        const auto seeded_pub_head = t->load_run_publication_head(owner, "mix-seeded");
        ASSERT_TRUE(seeded_pub_head.has_value());
        EXPECT_EQ(seeded_pub_head->run_record.id(), seeded3.run_record.id());
        EXPECT_EQ(seeded_pub_head->journal_record.id, seeded3.journal_record.id);

        EXPECT_EQ(t->load_events(owner, "mix-seeded", 0).size(), 3U);
        EXPECT_EQ(t->load_events(owner, "mix-seeded", 2).size(), 1U);
        EXPECT_EQ(t->load_effects(owner, "mix-seeded", 0).size(), 2U);
        EXPECT_EQ(t->load_effects(owner, "mix-seeded", 1).size(), 1U);
        EXPECT_EQ(t->load_javascript_commands(owner, "mix-seeded", 0).size(), 2U);
        EXPECT_EQ(t->load_javascript_commands(owner, "mix-seeded", 1).size(), 1U);
        const auto cmd_head = t->load_command_publication_head(owner, "mix-seeded");
        ASSERT_TRUE(cmd_head.has_value());
        ASSERT_TRUE(cmd_head->latest_command.has_value());
        EXPECT_EQ(cmd_head->latest_command->sequence(), 2U);
        EXPECT_EQ(t->load_context_publications(owner, "mix-seeded", 0).size(), 2U);
        EXPECT_EQ(t->load_context_publications(owner, "mix-seeded", 1).size(), 1U);
        const auto hooks = t->load_hook_outbox_entries(owner, "mix-seeded");
        ASSERT_EQ(hooks.size(), 1U);
        EXPECT_EQ(hooks[0].data().state, HookExecutionState::Dispatched);
        EXPECT_NO_THROW(t->verify_stored_history(owner, "mix-seeded"));

        // Spliced lineage, lineage history (v2 & v3 epochs), generation, lease, migration plan, effective runtime state.
        const auto seeded_lin = t->load_lineage(owner, seeded1.run_lineage->lineage_id());
        ASSERT_TRUE(seeded_lin.has_value());
        EXPECT_EQ(seeded_lin->id(), seeded3.run_lineage->id());
        const auto seeded_run_lin = t->load_run_lineage(owner, "mix-seeded");
        ASSERT_TRUE(seeded_run_lin.has_value());
        EXPECT_EQ(seeded_run_lin->id(), seeded3.run_lineage->id());
        const auto seeded_hist_v2 =
            t->load_lineage_head(owner, seeded1.run_lineage->lineage_id(), seeded1.run_lineage->id());
        ASSERT_TRUE(seeded_hist_v2.has_value());
        EXPECT_EQ(seeded_hist_v2->id(), seeded1.run_lineage->id());
        const auto seeded_hist_v3 =
            t->load_lineage_head(owner, seeded1.run_lineage->lineage_id(), seeded3.run_lineage->id());
        ASSERT_TRUE(seeded_hist_v3.has_value());
        EXPECT_EQ(seeded_hist_v3->id(), seeded3.run_lineage->id());
        const auto seeded_gen1 = t->load_generation(owner, seeded1.run_lineage->lineage_id(), 1);
        ASSERT_TRUE(seeded_gen1.has_value());
        EXPECT_EQ(seeded_gen1->id(), seeded1.run_generation->id());
        const auto seeded_gp1 =
            t->load_generation_initial_publication(owner, seeded1.run_lineage->lineage_id(), 1);
        ASSERT_TRUE(seeded_gp1.has_value());
        EXPECT_EQ(seeded_gp1->journal_record.id, seeded1.journal_record.id);

        const auto loaded_lease = t->load_execution_lease(owner, "mix-seeded-lease");
        ASSERT_TRUE(loaded_lease.has_value());
        EXPECT_EQ(loaded_lease->id(), seeded_lease_v3.id());

        EXPECT_EQ(t->load(owner, "mix-seeded-mig")->id(), mig_seed2.run_record.id());
        const auto loaded_mig = t->load_migration_plan(owner, "mix-seeded-mig");
        ASSERT_TRUE(loaded_mig.has_value());
        EXPECT_EQ(loaded_mig->id(), mig_seed1.migration_plan->id());

        const auto seeded_eff = t->load_effective_runtime_state(owner, "mix-seeded");
        ASSERT_EQ(seeded_eff.context_publications.size(), 2U);
        ASSERT_EQ(seeded_eff.hook_outbox_entries.size(), 1U);
        EXPECT_EQ(seeded_eff.hook_outbox_entries[0].data().state, HookExecutionState::Dispatched);

        constexpr auto kTooBigSeq = static_cast<std::uint64_t>(INT64_MAX) + 1;
        EXPECT_THROW((void)t->load_events(owner, "mix-seeded", kTooBigSeq), std::invalid_argument);
        EXPECT_THROW((void)t->load_effects(owner, "mix-seeded", kTooBigSeq), std::invalid_argument);
        EXPECT_THROW((void)t->load_javascript_commands(owner, "mix-seeded", kTooBigSeq),
                     std::invalid_argument);
        EXPECT_THROW((void)t->load_context_publications(owner, "mix-seeded", kTooBigSeq),
                     std::invalid_argument);

        // Spliced relation head, point lookups, open_only filtering after v3 override closing mix-kid-v2.
        const auto rhead = t->load_child_relation_head(owner, "mix-seeded");
        ASSERT_TRUE(rhead.has_value());
        EXPECT_EQ(rhead->id(), rel_head_v3_close.id());
        EXPECT_EQ(rhead->open_count(), 1U);

        const auto got_kid_v2 = t->load_child_relation(owner, "mix-seeded", "mix-kid-v2");
        ASSERT_TRUE(got_kid_v2.has_value());
        EXPECT_EQ(got_kid_v2->child().state, ProgramChildState::Completed);
        EXPECT_EQ(got_kid_v2->row_version(), 2U);

        const auto got_kid_v3 = t->load_child_relation(owner, "mix-seeded", "mix-kid-v3");
        ASSERT_TRUE(got_kid_v3.has_value());
        EXPECT_EQ(got_kid_v3->child().state, ProgramChildState::Publishing);

        const auto children = t->load_child_relations(owner, "mix-seeded", false);
        ASSERT_EQ(children.size(), 2U);
        EXPECT_EQ(children[0].child_run_id(), "mix-kid-v2");
        EXPECT_EQ(children[0].child().state, ProgramChildState::Completed);
        EXPECT_EQ(children[1].child_run_id(), "mix-kid-v3");

        const auto open_children = t->load_child_relations(owner, "mix-seeded", true);
        ASSERT_EQ(open_children.size(), 1U);
        EXPECT_EQ(open_children[0].child_run_id(), "mix-kid-v3");

        // V3StreamUnderWriteFormat2: v2 write paths fail closed on both pure-v3 and V3Seeded streams,
        // while pure-v2 writes still succeed under write_format=2.
        const auto expect_wf2_refused = [&](auto&& fn) {
            try {
                fn();
                FAIL() << "Expected SqliteV3ErrorReason::V3StreamUnderWriteFormat2";
            } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
                EXPECT_EQ(err.reason(),
                          program::detail::sqlite_v3::SqliteV3ErrorReason::V3StreamUnderWriteFormat2);
            }
        };

        auto v3_next = terminal_publication(
            fixture, v3_only, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(v3_next, *v3_only.run_lineage);
        expect_wf2_refused(
            [&] { (void)t->compare_publish(owner, v3_only.journal_record.id, 1, v3_next); });
        expect_wf2_refused([&] {
            (void)t->compare_publish_takeover(owner, "mix-v3-only", v3_only.journal_record.id, 1);
        });
        auto extra_kid_v3_target = relation_child("mix-kid-blocked-v3", ProgramChildState::Dispatched);
        extra_kid_v3_target.invocation.parent_run_id = "mix-v3-only";
        expect_wf2_refused(
            [&] { (void)t->insert_child_relation(owner, "mix-v3-only", 1, extra_kid_v3_target); });

        auto seeded_next = terminal_publication(
            fixture, seeded3, ProgramTerminalStatus::Completed, ContinuationState::Completed, 40,
            &seeded3.journal_record);
        attach_same_generation_lineage(seeded_next, *seeded3.run_lineage);
        expect_wf2_refused(
            [&] { (void)t->compare_publish(owner, seeded2.journal_record.id, 1, seeded_next); });
        expect_wf2_refused([&] {
            (void)t->compare_publish_takeover(owner, "mix-seeded", seeded2.journal_record.id, 1);
        });
        auto extra_kid_seeded = relation_child("mix-kid-blocked-seeded", ProgramChildState::Dispatched);
        extra_kid_seeded.invocation.parent_run_id = "mix-seeded";
        expect_wf2_refused(
            [&] { (void)t->insert_child_relation(owner, "mix-seeded", 1, extra_kid_seeded); });
        auto closed_update_v2 = seeded_kid_v2;
        closed_update_v2.state = ProgramChildState::Completed;
        expect_wf2_refused(
            [&] { (void)t->update_child_relation(owner, "mix-seeded", 1, 1, closed_update_v2); });

        auto v2_done = terminal_publication(
            fixture, v2_only, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(v2_done, *v2_only.run_lineage);
        EXPECT_EQ(t->compare_publish(owner, v2_only.journal_record.id, 1, v2_done),
                  ProgramTransitionPublishResult::Published);
    }

    // V3Seeded save_contract_run / load_contract_run: legacy v2 row stays frozen Running while v3 holds Completed.
    {
        TempDb seeded_contract_db;
        const auto [cfix, cmanifest] = contract_v3_fixture();
        const auto c_owner           = cfix.artifact.owner_scope();
        const auto sc_p1 = initial_lineage_publication(
            cfix, "mix-seeded-contract", cfix.artifact.invocation_template().budget, 10);
        auto sc_done = terminal_publication(
            cfix, sc_p1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(sc_done, *sc_p1.run_lineage);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(seeded_contract_db.path.string(), v2_options());
            TransitionStoreHandle tc = persist_and_bind(store, cfix);
            ASSERT_EQ(tc->compare_publish(c_owner, {}, 1, sc_p1),
                      ProgramTransitionPublishResult::Published);
            write_v3_pub_to_harness(*store, sc_done, sc_p1.journal_record.id, 1,
                                    {{}, {}, true, true, true, true, true});
        }
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(
                          seeded_contract_db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY,
                          nullptr),
                      SQLITE_OK);
            sqlite3_stmt* q = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw, "SELECT journal_head FROM neograph_harness_runs WHERE run_id = ?1;",
                          -1, &q, nullptr),
                      SQLITE_OK);
            const std::string sid = harness_storage_run_id_for_test(c_owner, "mix-seeded-contract");
            sqlite3_bind_text(q, 1, sid.c_str(), static_cast<int>(sid.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(q), SQLITE_ROW);
            EXPECT_EQ(std::string(reinterpret_cast<const char*>(sqlite3_column_text(q, 0))),
                      sc_p1.journal_record.id);
            sqlite3_finalize(q);
            sqlite3_close(raw);
        }

        auto creopened = std::make_shared<SqliteHarnessRecordStore>(seeded_contract_db.path.string());
        const auto published_contract =
            make_verified_published_contract_run(cmanifest, cfix.artifact, sc_done.run_record);
        EXPECT_NO_THROW(
            creopened->save_contract_run(cfix.artifact, sc_done.run_record, published_contract));
        const auto loaded_contract =
            creopened->load_contract_run(cfix.artifact, sc_done.run_record);
        ASSERT_TRUE(loaded_contract.has_value());
        EXPECT_EQ(loaded_contract->serialize_canonical(),
                  published_contract.serialize_canonical());
    }

    // V3Seeded after_next_program_run_read_for_testing snapshot isolation under write_format=2.
    {
        TempDb     seeded_snap_db;
        const auto s1 = initial_lineage_publication(
            fixture, "seeded-snap", fixture.artifact.invocation_template().budget, 10);
        const auto s2 = commandless_running_checkpoint_publication(fixture, s1, *s1.run_lineage);
        auto       s3 = terminal_publication(
            fixture, s1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 30,
            &s2.journal_record);
        {
            auto d           = run_record_data(s3.run_record);
            d.event_sequence = 3;
            s3.run_record    = ProgramRunRecord::create(std::move(d));
            s3.events        = {event(fixture, "seeded-snap", 3, ProgramEventKind::Terminal,
                                      ProgramTerminalEvent{ProgramTerminalStatus::Completed}, 30)};
        }
        attach_same_generation_lineage(s3, *s2.run_lineage);

        auto                  writer_store = std::make_shared<SqliteHarnessRecordStore>(seeded_snap_db.path.string(), v2_options());
        TransitionStoreHandle wt           = persist_and_bind(writer_store, fixture);
        ASSERT_EQ(wt->compare_publish(owner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        write_v3_pub_to_harness(*writer_store, s2, s1.journal_record.id, 1,
                                {{}, {}, true, true, true, true, false});

        auto reader_store = std::make_shared<SqliteHarnessRecordStore>(seeded_snap_db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reader_store));
        TransitionStoreHandle reader    = reader_store->bind_program_transitions(fixture.artifact);
        bool                  published = false;
        reader_store->after_next_program_run_read_for_testing([&] {
            write_v3_pub_to_harness(*writer_store, s3, s2.journal_record.id, 1, {{}, {}, true, true});
            published = true;
        });
        const auto first_head = reader->latest(owner, "seeded-snap");
        EXPECT_TRUE(published);
        ASSERT_TRUE(first_head.has_value());
        EXPECT_EQ(first_head->id, s2.journal_record.id);

        const auto second_head = reader->latest(owner, "seeded-snap");
        ASSERT_TRUE(second_head.has_value());
        EXPECT_EQ(second_head->id, s3.journal_record.id);
    }

    // DualStreamLayout fail-closed on lineage & relation streams.
    {
        sqlite_exec(
            db.path,
            "UPDATE neograph_harness_v3_lineage_ref SET from_v2 = 0 "
            "WHERE lineage_ordinal = ("
            "  SELECT lineage_ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        try {
            (void)t->load_lineage(owner, seeded1.run_lineage->lineage_id());
            FAIL() << "Expected DualStreamLayout on lineage from_v2=0 with v2 lineage head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        sqlite_exec(
            db.path,
            "UPDATE neograph_harness_v3_lineage_ref SET from_v2 = 1 "
            "WHERE lineage_ordinal = ("
            "  SELECT lineage_ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
    }
    {
        sqlite_exec(
            db.path,
            "UPDATE neograph_harness_v3_relation_ref SET from_v2 = 0 "
            "WHERE parent_run_ordinal = ("
            "  SELECT ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        try {
            (void)t->load_child_relation_head(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout on relation from_v2=0 with v2 relation head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        try {
            (void)t->load_child_relation(owner, "mix-seeded", "mix-kid-v2");
            FAIL() << "Expected DualStreamLayout on relation point lookup from_v2=0 with v2 relation head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        sqlite_exec(
            db.path,
            "UPDATE neograph_harness_v3_relation_ref SET from_v2 = 1 "
            "WHERE parent_run_ordinal = ("
            "  SELECT ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
        sqlite_exec(
            db.path,
            "DELETE FROM neograph_harness_program_child_relation_heads WHERE parent_run_id='mix-seeded';");
        auto reopened_missing_v2 = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t_missing_v2 =
            require_harness_program_adapter_store(reopened_missing_v2)
                ->bind_program_transitions(fixture.artifact);
        try {
            (void)t_missing_v2->load_child_relation_head(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout on relation head from_v2=1 with missing v2 head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        try {
            (void)t_missing_v2->load_child_relations(owner, "mix-seeded", false);
            FAIL() << "Expected DualStreamLayout on relation list(all) from_v2=1 with missing v2 head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        try {
            (void)t_missing_v2->load_child_relations(owner, "mix-seeded", true);
            FAIL() << "Expected DualStreamLayout on relation list(open) from_v2=1 with missing v2 head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
    }

    // DualStreamLayout fail-closed case (a): from_v2=0 with non-empty v2 journal_head.
    sqlite_exec(db.path,
                "UPDATE neograph_harness_v3_run_ref SET from_v2 = 0 "
                "WHERE run_ordinal = (SELECT ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
    {
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        try {
            (void)t->load(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout on from_v2=0 with v2 head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        try {
            (void)reopened->resolve_program_run(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout from resolve_program_run";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
    }

    // DualStreamLayout fail-closed case (b): from_v2=1 with cleared v2 journal_head.
    sqlite_exec(db.path,
                "UPDATE neograph_harness_v3_run_ref SET from_v2 = 1 "
                "WHERE run_ordinal = (SELECT ordinal FROM neograph_harness_v3_run WHERE run_id='mix-seeded');");
    sqlite_exec(db.path,
                ("UPDATE neograph_harness_runs SET journal_head = '' WHERE run_id = '" +
                 harness_storage_run_id_for_test(owner, "mix-seeded") + "';")
                    .c_str());
    {
        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        try {
            (void)t->load(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout on from_v2=1 with empty journal_head";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
        try {
            (void)reopened->resolve_program_run(owner, "mix-seeded");
            FAIL() << "Expected DualStreamLayout from resolve_program_run";
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::DualStreamLayout);
        }
    }
}

TEST(HarnessProgramStoreTest, V3FaultPointsRollbackAllChangesInProcess) {
    Fixture fixture;
    const auto owner  = fixture.artifact.owner_scope();
    const auto points = {
        SqliteHarnessProgramFaultPoint::AfterBegin,
        SqliteHarnessProgramFaultPoint::AfterSegment,
        SqliteHarnessProgramFaultPoint::AfterIndexRows,
        SqliteHarnessProgramFaultPoint::AfterRefMove,
        SqliteHarnessProgramFaultPoint::BeforeCommit,
    };

    for (const auto point : points) {
        TempDb     db;
        const auto v3_p1 = initial_lineage_publication(fixture, "v3-fault");
        auto       v3_p2 = publication_with_effect(fixture, v3_p1);
        attach_same_generation_lineage(v3_p2, *v3_p1.run_lineage);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            (void)persist_and_bind(store, fixture);
            write_v3_pub_to_harness(*store, v3_p1, {}, 1, {{}, {}, false, false, false, false, false});
            EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));

            store->fail_next_program_transition_for_testing(point);
            EXPECT_THROW(
                (void)commit_v3_pub_to_harness(
                    *store, v3_p2, v3_p1.journal_record.id, 1,
                    {{}, {}, true, true, false, false, true}),
                std::runtime_error);
        }

        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            EXPECT_EQ(raw_query_i64(
                          raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                      2);
            sqlite3_close(raw);
        }
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        const auto after_fault = t->latest(owner, "v3-fault");
        ASSERT_TRUE(after_fault.has_value());
        EXPECT_EQ(after_fault->id, v3_p1.journal_record.id);
        const auto lineage_after_fault = t->load_lineage(owner, v3_p1.run_lineage->lineage_id());
        ASSERT_TRUE(lineage_after_fault.has_value());
        EXPECT_EQ(lineage_after_fault->id(), v3_p1.run_lineage->id());
        EXPECT_EQ(t->load_events(owner, "v3-fault").size(), 1U);
        EXPECT_TRUE(t->load_effects(owner, "v3-fault").empty());

        const auto retry_res = commit_v3_pub_to_harness(
            *reopened, v3_p2, v3_p1.journal_record.id, 1,
            {{}, {}, true, true, false, false, true});
        ASSERT_TRUE(retry_res.ok()) << retry_res.verdict.detail;
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            EXPECT_EQ(raw_query_i64(
                          raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                      3);
            sqlite3_close(raw);
        }
        const auto after_retry = t->latest(owner, "v3-fault");
        ASSERT_TRUE(after_retry.has_value());
        EXPECT_EQ(after_retry->id, v3_p2.journal_record.id);
        const auto lineage_after_retry = t->load_lineage(owner, v3_p1.run_lineage->lineage_id());
        ASSERT_TRUE(lineage_after_retry.has_value());
        EXPECT_EQ(lineage_after_retry->id(), v3_p2.run_lineage->id());
        EXPECT_EQ(t->load_events(owner, "v3-fault").size(), 2U);
        EXPECT_EQ(t->load_effects(owner, "v3-fault").size(), 1U);
    }
}

TEST(HarnessProgramStoreTest, V3FaultPointsRollbackAfterLinuxSigkill) {
#if !defined(__linux__)
    GTEST_SKIP() << "The SIGKILL SQLite v3 crash proof is Linux-only";
#else
    const std::array<SqliteHarnessProgramFaultPoint, 5> kPoints = {
        SqliteHarnessProgramFaultPoint::AfterBegin,
        SqliteHarnessProgramFaultPoint::AfterSegment,
        SqliteHarnessProgramFaultPoint::AfterIndexRows,
        SqliteHarnessProgramFaultPoint::AfterRefMove,
        SqliteHarnessProgramFaultPoint::BeforeCommit,
    };

    if (const auto* child_db = std::getenv("NEOGRAPH_SQLITE_V3_CRASH_DB")) {
        const auto* point_env = std::getenv("NEOGRAPH_SQLITE_V3_CRASH_POINT");
        ASSERT_NE(point_env, nullptr);
        const int point_idx = std::stoi(point_env);
        ASSERT_GE(point_idx, 0);
        ASSERT_LT(static_cast<std::size_t>(point_idx), kPoints.size());

        Fixture fixture;
        auto    store = std::make_shared<SqliteHarnessRecordStore>(child_db, v2_options());
        (void)persist_and_bind(store, fixture);
        const auto v3_p1 = initial_lineage_publication(fixture, "v3-crash");
        auto       v3_p2 = publication_with_effect(fixture, v3_p1);
        attach_same_generation_lineage(v3_p2, *v3_p1.run_lineage);
        store->crash_next_program_transition_for_testing(kPoints[static_cast<std::size_t>(point_idx)]);
        (void)commit_v3_pub_to_harness(
            *store, v3_p2, v3_p1.journal_record.id, 1,
            {{}, {}, true, true, false, false, true});
        FAIL() << "SIGKILL v3 crash hook returned";
    }

    const auto quote_shell = [](std::string_view value) {
        std::string quoted = "'";
        for (const char ch : value) {
            if (ch == '\'') quoted += "'\\''";
            else quoted += ch;
        }
        quoted += '\'';
        return quoted;
    };
    const auto executable = std::filesystem::read_symlink("/proc/self/exe").string();

    for (std::size_t idx = 0; idx < kPoints.size(); ++idx) {
        TempDb     db;
        Fixture    fixture;
        const auto owner = fixture.artifact.owner_scope();
        const auto v3_p1 = initial_lineage_publication(fixture, "v3-crash");
        auto       v3_p2 = publication_with_effect(fixture, v3_p1);
        attach_same_generation_lineage(v3_p2, *v3_p1.run_lineage);
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            (void)persist_and_bind(store, fixture);
            write_v3_pub_to_harness(*store, v3_p1, {}, 1, {{}, {}, false, false, false, false, false});
        }

        const auto command =
            "/usr/bin/env NEOGRAPH_SQLITE_V3_CRASH_DB=" + quote_shell(db.path.string()) +
            " NEOGRAPH_SQLITE_V3_CRASH_POINT=" + std::to_string(idx) + " " +
            quote_shell(executable) +
            " --gtest_color=no "
            "--gtest_filter=HarnessProgramStoreTest.V3FaultPointsRollbackAfterLinuxSigkill";
        const int status = std::system(command.c_str());
        ASSERT_NE(status, -1);
        ASSERT_TRUE(WIFEXITED(status));
        EXPECT_EQ(WEXITSTATUS(status), 128 + SIGKILL);

        auto reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            EXPECT_EQ(raw_query_i64(
                          raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                      2);
            sqlite3_close(raw);
        }
        TransitionStoreHandle t =
            require_harness_program_adapter_store(reopened)->bind_program_transitions(fixture.artifact);
        const auto after_crash = t->latest(owner, "v3-crash");
        ASSERT_TRUE(after_crash.has_value());
        EXPECT_EQ(after_crash->id, v3_p1.journal_record.id);
        const auto lineage_after_crash = t->load_lineage(owner, v3_p1.run_lineage->lineage_id());
        ASSERT_TRUE(lineage_after_crash.has_value());
        EXPECT_EQ(lineage_after_crash->id(), v3_p1.run_lineage->id());
        EXPECT_EQ(t->load_events(owner, "v3-crash").size(), 1U);
        EXPECT_TRUE(t->load_effects(owner, "v3-crash").empty());

        const auto res = commit_v3_pub_to_harness(
            *reopened, v3_p2, v3_p1.journal_record.id, 1,
            {{}, {}, true, true, false, false, true});
        ASSERT_TRUE(res.ok()) << res.verdict.detail;
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            EXPECT_EQ(raw_query_i64(
                          raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                      3);
            sqlite3_close(raw);
        }
        const auto after_retry = t->latest(owner, "v3-crash");
        ASSERT_TRUE(after_retry.has_value());
        EXPECT_EQ(after_retry->id, v3_p2.journal_record.id);
        const auto lineage_after_retry = t->load_lineage(owner, v3_p1.run_lineage->lineage_id());
        ASSERT_TRUE(lineage_after_retry.has_value());
        EXPECT_EQ(lineage_after_retry->id(), v3_p2.run_lineage->id());
        EXPECT_EQ(t->load_events(owner, "v3-crash").size(), 2U);
        EXPECT_EQ(t->load_effects(owner, "v3-crash").size(), 1U);
    }
#endif
}

TEST(HarnessProgramStoreTest, Slice12cWriteFormatDefaultAndOptionsValidation) {
    EXPECT_EQ(SqliteHarnessRecordStore::default_write_format(), 3);

    TempDb default_db;
    {
        SqliteHarnessRecordStore store(default_db.path.string());
        EXPECT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(store), 3);
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(store));
        sqlite3* raw = nullptr;
        ASSERT_EQ(
            sqlite3_open_v2(default_db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
            SQLITE_OK);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                  3);
        sqlite3_close(raw);
    }

    TempDb v2_db;
    {
        SqliteHarnessRecordStore::Options opts;
        opts.write_format = 2;
        SqliteHarnessRecordStore store(v2_db.path.string(), opts);
        EXPECT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(store), 2);
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(store));
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open_v2(v2_db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                  SQLITE_OK);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                  2);
        sqlite3_close(raw);
    }

    TempDb v3_db;
    {
        SqliteHarnessRecordStore::Options opts;
        opts.write_format = 3;
        SqliteHarnessRecordStore store(v3_db.path.string(), opts);
        EXPECT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(store), 3);
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(store));
    }

    for (const int invalid_format : {0, 1, 4, -1}) {
        TempDb                            bad_db;
        SqliteHarnessRecordStore::Options opts;
        opts.write_format = invalid_format;
        try {
            SqliteHarnessRecordStore store(bad_db.path.string(), opts);
            FAIL() << "Expected InvalidWriteFormat for write_format=" << invalid_format;
        } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
            EXPECT_EQ(err.reason(), program::detail::sqlite_v3::SqliteV3ErrorReason::InvalidWriteFormat)
                << "write_format=" << invalid_format;
        }
    }
}

TEST(HarnessProgramStoreTest, Slice12cPureV3LifecycleRAdoptedDecodeAndAliasProtection) {
    TempDb db;
    auto [fixture, manifest] = contract_v3_fixture();
    const auto owner         = fixture.artifact.owner_scope();

    auto p1 = initial_lineage_publication(fixture, "p3-run");
    p1.commands            = replacement_checkpoint_entries(fixture, json{{"step", 1}});
    p1.context_publication = context_publication("p3-run", 1);
    const auto lease1      = execution_lease(p1, digest('9'));

    auto p2                  = publication_with_effect(fixture, p1);
    p2.commands.clear();
    p2.context_publication   = context_publication("p3-run", 2, p1.context_publication->epoch.id());
    const auto hook_pending  = make_harness_hook_pending(owner, "p3-run");
    p2.hook_outbox_entries   = {hook_pending};
    attach_same_generation_lineage(p2, *p1.run_lineage);
    const auto published_contract =
        make_verified_published_contract_run(manifest, fixture.artifact, p2.run_record);

    auto pf_src1 = initial_lineage_publication(
        fixture, "p3-fork-src", fixture.artifact.invocation_template().budget, 10);
    pf_src1.context_publication = context_publication("p3-fork-src", 1);
    auto pf_src2                = publication_with_effect(fixture, pf_src1);
    pf_src2.context_publication.reset();
    attach_same_generation_lineage(pf_src2, *pf_src1.run_lineage);
    RunBudget pf_debited_budget;
    pf_debited_budget.max_concurrency = pf_src2.run_lineage->remaining_budget().max_concurrency;
    auto pf_dst = initial_publication(
        fixture, "p3-fork-dst", pf_src2.run_lineage->remaining_budget(), 20);
    pf_dst.context_publication = context_publication("p3-fork-dst", 1);
    attach_fork_receipt(pf_dst, pf_src2.run_record);
    pf_dst.migration_plan = MigrationPlan::create(MigrationPlanData{
        fixture.version_value.id(), fixture.version_value.id(), owner,
        MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_initial_lineage(pf_dst);
    pf_dst.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        pf_src2.run_lineage->owner_scope(), pf_src2.run_lineage->lineage_id(),
        pf_src2.run_lineage->root_run_id(), pf_src2.run_lineage->active_generation(),
        pf_src2.run_lineage->active_generation_id(), pf_src2.run_lineage->active_run_record_id(),
        pf_src2.run_lineage->active_journal_head(), pf_debited_budget,
        pf_src2.run_lineage->inflight_reservation(), pf_src2.run_lineage->id(),
        pf_src2.run_lineage->created_at_ms(), pf_dst.run_record.updated_at_ms(),
        pf_src2.run_lineage->committed_descendant_budget()});

    const auto pt1      = initial_lineage_publication(fixture, "p3-takeover");
    const auto pe1      = initial_lineage_publication(fixture, "p3-exec-takeover");
    const auto pe_lease = execution_lease(pe1, digest('9'));
    const auto pe_lease2 = execution_lease(pe1, digest('a'));

    const auto pp1 = initial_lineage_publication(fixture, "p3-parent");
    auto       kid = relation_child("p3-kid-1", ProgramChildState::Publishing);
    kid.invocation.parent_run_id = "p3-parent";

    {
        auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        EXPECT_EQ(neograph::mcp::detail::SqliteHarnessV3Access::write_format(*store), 3);
        TransitionStoreHandle t = persist_and_bind(store, fixture);

        ASSERT_EQ(t->compare_publish_execution(owner, {}, 1, p1, std::nullopt, lease1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish_execution(owner, p1.journal_record.id, 1, p2, lease1, std::nullopt),
                  ProgramTransitionPublishResult::Published);
        store->save_contract_run(fixture.artifact, p2.run_record, published_contract);

        ASSERT_EQ(t->compare_publish(owner, {}, 1, pf_src1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, pf_src1.journal_record.id, 1, pf_src2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, pf_dst),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(t->compare_publish(owner, {}, 1, pt1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish_takeover(owner, "p3-takeover", pt1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(t->compare_publish_takeover(owner, "p3-takeover", pt1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Stale);

        ASSERT_EQ(t->compare_publish_execution(owner, {}, 1, pe1, std::nullopt, pe_lease),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(t->compare_publish_takeover_execution(
                      owner, "p3-exec-takeover", pe1.journal_record.id, 1, pe_lease2),
                  ProgramTransitionPublishResult::Conflict);
        ASSERT_EQ(t->compare_publish_takeover_execution(
                      owner, "p3-exec-takeover", pe1.journal_record.id, 1, pe_lease),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(t->compare_publish(owner, {}, 1, pp1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->insert_child_relation(owner, "p3-parent", 1, kid).status,
                  ProgramChildRelationStatus::Applied);
        kid.state = ProgramChildState::Dispatched;
        ASSERT_EQ(t->update_child_relation(owner, "p3-parent", 1, 1, kid).status,
                  ProgramChildRelationStatus::Applied);
        kid.state           = ProgramChildState::Completed;
        kid.terminal_result = relation_child_result(fixture, "p3-kid-1");
        ASSERT_EQ(t->update_child_relation(owner, "p3-parent", 1, 2, kid).status,
                  ProgramChildRelationStatus::Applied);

        // save_run defense-in-depth rejects direct overwrites of program/* alias rows.
        const std::string p3_sid = harness_storage_run_id_for_test(owner, "p3-run");
        EXPECT_THROW(
            store->save_run(p3_sid, {{"run_id", p3_sid},
                                     {"artifact_id", fixture.artifact.artifact_id()},
                                     {"revision_digest", fixture.version_value.id()},
                                     {"protocol_version", "v1"},
                                     {"profile", "p"},
                                     {"status", "completed"}}),
            std::invalid_argument);
    }

    // Direct SQLite verification: v3 populated, ALL 15 legacy v2 program tables strictly 0 rows,
    // and pure-v3 alias rows hold empty program_run_id/journal_head/publication_json.
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                  SQLITE_OK);
        EXPECT_EQ(raw_query_i64(
                      raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                  3);
        EXPECT_GT(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_v3_run_segment"), 0);
        EXPECT_GT(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_v3_lineage_segment"),
                  0);
        EXPECT_GT(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_v3_relation_segment"),
                  0);

        constexpr std::array<const char*, 15> kLegacyV2ProgramTables = {
            "neograph_harness_program_journal",
            "neograph_harness_program_events",
            "neograph_harness_program_effects",
            "neograph_harness_program_javascript_commands",
            "neograph_harness_program_context_publications",
            "neograph_harness_program_hook_outbox",
            "neograph_harness_program_lineage_heads",
            "neograph_harness_program_lineage_history",
            "neograph_harness_program_generations",
            "neograph_harness_program_generation_publications",
            "neograph_harness_program_lineage_runs",
            "neograph_harness_program_graph_migration_capsules",
            "neograph_harness_program_execution_leases",
            "neograph_harness_program_child_relation_heads",
            "neograph_harness_program_child_relations",
        };
        for (const char* tbl : kLegacyV2ProgramTables) {
            const std::string sql = std::string("SELECT COUNT(*) FROM ") + tbl;
            EXPECT_EQ(raw_query_i64(raw, sql.c_str()), 0) << tbl;
        }
        EXPECT_EQ(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_runs "
                                     "WHERE run_id LIKE 'program/%' AND (program_run_id<>'' "
                                     "OR journal_head<>'' OR program_publication_json<>'')"),
                  0);
        for (const std::string& rid :
             std::array<std::string, 6>{"p3-run", "p3-fork-src", "p3-fork-dst", "p3-takeover",
                                        "p3-exec-takeover", "p3-parent"}) {
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT status, program_run_id, journal_head, program_publication_json "
                          "FROM neograph_harness_runs WHERE run_id=?1",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            const std::string sid = harness_storage_run_id_for_test(owner, rid);
            sqlite3_bind_text(stmt, 1, sid.c_str(), static_cast<int>(sid.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW) << rid;
            const std::string expected_status =
                (rid == "p3-run" || rid == "p3-fork-src")
                    ? std::string(to_string(ContinuationState::Interrupted))
                    : std::string(to_string(ContinuationState::Running));
            EXPECT_EQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)), expected_status);
            EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)), "");
            EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)), "");
            EXPECT_STREQ(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 3)), "");
            sqlite3_finalize(stmt);
        }
        sqlite3_close(raw);
    }

    // Reopen + R adopted decode + retention guard + cross-artifact Conflict + tamper refusal.
    {
        auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(reopened, fixture);

        const auto loaded_p2 = t->load(owner, "p3-run");
        ASSERT_TRUE(loaded_p2.has_value());
        EXPECT_EQ(loaded_p2->id(), p2.run_record.id());
        const auto loaded_latest = t->latest(owner, "p3-run");
        ASSERT_TRUE(loaded_latest.has_value());
        EXPECT_EQ(loaded_latest->id, p2.journal_record.id);
        EXPECT_EQ(t->load_events(owner, "p3-run").size(), 2U);
        EXPECT_EQ(t->load_effects(owner, "p3-run").size(), 1U);
        EXPECT_EQ(t->load_javascript_commands(owner, "p3-run").size(), 2U);
        EXPECT_EQ(t->load_context_publications(owner, "p3-run").size(), 2U);
        EXPECT_EQ(t->load_hook_outbox_entries(owner, "p3-run").size(), 1U);
        const auto lin = t->load_lineage(owner, p1.run_lineage->lineage_id());
        ASSERT_TRUE(lin.has_value());
        EXPECT_EQ(lin->id(), p2.run_lineage->id());
        ASSERT_TRUE(t->load_generation(owner, p1.run_lineage->lineage_id(), 1).has_value());
        EXPECT_FALSE(t->load_execution_lease(owner, "p3-run").has_value());
        EXPECT_FALSE(t->load_migration_plan(owner, "p3-run").has_value());
        ASSERT_TRUE(t->load_migration_plan(owner, "p3-fork-dst").has_value());
        const auto pf_lin = t->load_lineage(owner, pf_src1.run_lineage->lineage_id());
        ASSERT_TRUE(pf_lin.has_value());
        EXPECT_EQ(pf_lin->id(), pf_dst.fork_source_lineage->id());

        const auto exec_takeover = t->load(owner, "p3-exec-takeover");
        ASSERT_TRUE(exec_takeover.has_value());
        EXPECT_EQ(exec_takeover->continuation().fence, 2U);
        EXPECT_FALSE(t->load_execution_lease(owner, "p3-exec-takeover").has_value());

        const auto child_rows = t->load_child_relations(owner, "p3-parent");
        ASSERT_EQ(child_rows.size(), 1U);
        EXPECT_EQ(child_rows[0].child().state, ProgramChildState::Completed);

        const auto loaded_contract = reopened->load_contract_run(fixture.artifact, p2.run_record);
        ASSERT_TRUE(loaded_contract.has_value());
        EXPECT_EQ(loaded_contract->serialize_canonical(),
                  published_contract.serialize_canonical());

        // cleanup_retained preserves program/% rows even with terminal status & old updated_at_ms.
        reopened->save_artifact(
            "regular-art", {{"artifact_id", "regular-art"}, {"request", json::object()}});
        reopened->save_run("regular-done", {{"run_id", "regular-done"},
                                            {"artifact_id", "regular-art"},
                                            {"revision_digest", "rev"},
                                            {"protocol_version", "v1"},
                                            {"profile", "prof"},
                                            {"status", "completed"}});
        {
            const std::string guard_insert =
                "INSERT INTO neograph_harness_runs "
                "(run_id, artifact_id, revision_digest, protocol_version, profile, status, "
                "source_run_id, source_checkpoint_id, owner_scope, bundle_id, program_version_id, "
                "program_run_id, journal_head, program_publication_json, record_json, updated_at_ms) "
                "VALUES ('program/cleanup-guard', 'regular-art', 'rev', 'v1', 'prof', 'completed', "
                "'', '', '" +
                owner + "', '', '', '', '', '', '{\"projection\":{}}', 0);";
            sqlite_exec(db.path, guard_insert.c_str());
        }
        HarnessRetentionPolicy policy;
        policy.max_runs      = 0;
        policy.max_artifacts = 100;
        const auto cleaned   = reopened->cleanup_retained(policy);
        EXPECT_EQ(cleaned.run_ids, (std::vector<std::string>{"regular-done"}));
        EXPECT_FALSE(reopened->load_run("regular-done").has_value());
        EXPECT_TRUE(t->load(owner, "p3-run").has_value());
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            EXPECT_EQ(raw_query_i64(
                          raw,
                          "SELECT COUNT(*) FROM neograph_harness_runs "
                          "WHERE run_id='program/cleanup-guard'"),
                      1);
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw, "SELECT COUNT(*) FROM neograph_harness_runs WHERE run_id=?1",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            const std::string p3_sid = harness_storage_run_id_for_test(owner, "p3-run");
            sqlite3_bind_text(stmt, 1, p3_sid.c_str(), static_cast<int>(p3_sid.size()),
                              SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(stmt, 0), 1);
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
        }

        // Cross-artifact Conflict on an existing stream + deleted artifact Conflict on a new stream.
        const auto other_artifact = HarnessProgramArtifactRecord::create(
            "artifact-other", owner, fixture.bundle_value, fixture.version_value,
            fixture.artifact.invocation_template(), json{{"status", "queued"}});
        reopened->save_artifact(other_artifact.artifact_id(), other_artifact.serialize());
        TransitionStoreHandle other_t = reopened->bind_program_transitions(other_artifact);
        auto pp2 = terminal_publication(
            fixture, pp1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 30);
        attach_same_generation_lineage(pp2, *pp1.run_lineage);
        EXPECT_EQ(other_t->compare_publish(owner, pp1.journal_record.id, 1, pp2),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(other_t->compare_publish_takeover(
                      owner, "p3-takeover",
                      t->latest(owner, "p3-takeover")->id, 2),
                  ProgramTransitionPublishResult::Conflict);

        sqlite_exec(db.path, "DELETE FROM neograph_harness_artifacts WHERE artifact_id='artifact-other';");
        const auto orphan_run = initial_lineage_publication(fixture, "p3-deleted-artifact");
        EXPECT_EQ(other_t->compare_publish(owner, {}, 1, orphan_run),
                  ProgramTransitionPublishResult::Conflict);
    }

    // Tampered alias JSON & corrupted v3 segment payload both fail closed.
    {
        const std::string sid = harness_storage_run_id_for_test(owner, "p3-takeover");
        const std::string tamper_alias =
            "UPDATE neograph_harness_runs SET record_json='{\"bad\":true}' WHERE run_id='" + sid +
            "';";
        sqlite_exec(db.path, tamper_alias.c_str());

        auto                  tamper_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t            = persist_and_bind(tamper_store, fixture);
        const auto            takeover_hd  = t->latest(owner, "p3-takeover");
        ASSERT_TRUE(takeover_hd.has_value());
        EXPECT_THROW(
            (void)t->compare_publish_takeover(owner, "p3-takeover", takeover_hd->id, 2),
            std::invalid_argument);
    }
    {
        TempDb corrupt_db;
        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(corrupt_db.path.string());
            TransitionStoreHandle t = persist_and_bind(store, fixture);
            ASSERT_EQ(t->compare_publish(owner, {}, 1,
                                         initial_lineage_publication(fixture, "corrupt-v3")),
                      ProgramTransitionPublishResult::Published);
        }
        sqlite_exec(corrupt_db.path, "UPDATE neograph_harness_v3_run_segment SET body=X'0001';");
        auto                  reopened = std::make_shared<SqliteHarnessRecordStore>(corrupt_db.path.string());
        TransitionStoreHandle t        = persist_and_bind(reopened, fixture);
        EXPECT_THROW((void)t->latest(owner, "corrupt-v3"), std::exception);
    }
}

TEST(HarnessProgramStoreTest, Slice12cV3Signed64BitBoundsAndRelationEdgeCases) {
    constexpr auto kMaxI64 =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    constexpr auto kOverI64 = kMaxI64 + 1;

    // 1. Takeover at stored fence == INT64_MAX (pure v3) returns Conflict without throwing.
    {
        TempDb                db;
        Fixture               fixture;
        const auto            owner = fixture.artifact.owner_scope();
        auto                  store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t     = persist_and_bind(store, fixture);

        const auto start = initial_publication(fixture, "b-max-fence");
        ASSERT_EQ(t->compare_publish(owner, {}, 1, start), ProgramTransitionPublishResult::Published);

        auto jcont  = start.journal_record.continuation;
        jcont.fence = kMaxI64;
        const auto journal_at_max = ProgramJournalRecord::create({
            start.journal_record.id,
            start.journal_record.run_id,
            start.journal_record.program_version_id,
            start.journal_record.bundle_id,
            2,
            jcont,
            start.journal_record.remaining_budget,
            start.journal_record.inflight_reservation,
            start.journal_record.core_checkpoint,
            20});
        auto rdata          = run_record_data(start.run_record);
        rdata.continuation  = jcont;
        rdata.journal_head  = journal_at_max.id;
        rdata.updated_at_ms = 20;
        const auto run_at_max = ProgramRunRecord::create(std::move(rdata));

        const auto& sql = neograph::mcp::detail::SqliteHarnessV3Access::statements();
        const program::detail::sqlite_v3::SqliteLayoutSource layout(
            store->connection_for_testing(), 1, sql);
        program::detail::sqlite_v3::SqliteStage stage(store->connection_for_testing(), layout, 0, sql);
        const auto& codec = neograph::mcp::detail::SqliteHarnessV3Access::v3_codec(*store);
        const program::detail::transition::TakeoverPublication tk_at_max{
            run_at_max, journal_at_max, std::nullopt};
        const auto wp = program::detail::memory_v3::with_v3_read_scope(
            layout, [&](program::detail::memory_v3::V3ScopedLayout scoped_layout) {
                return program::detail::memory_v3::plan_v3_takeover(
                    stage, scoped_layout, codec.write_env(),
                    program::detail::memory_v3::TakeoverWrite{
                        owner, start.journal_record.id, 1, tk_at_max, nullptr});
            });
        const auto res =
            neograph::mcp::detail::SqliteHarnessV3Access::apply_v3_write_plan_for_testing(
                *store, stage, wp, false);
        ASSERT_TRUE(res.ok()) << res.verdict.detail;

        const auto loaded = t->load(owner, "b-max-fence");
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(loaded->continuation().fence, kMaxI64);
        EXPECT_EQ(loaded->journal_head(), journal_at_max.id);

        EXPECT_EQ(t->compare_publish_takeover(owner, "b-max-fence", journal_at_max.id, kMaxI64),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(t->load(owner, "b-max-fence")->continuation().fence, kMaxI64);
    }

    // 2. Stored journal.sequence == INT64_MAX refuses takeover and next sequence > INT64_MAX cleanly.
    {
        TempDb     db;
        Fixture    fixture;
        const auto owner = fixture.artifact.owner_scope();

        const auto base_pub = initial_publication(fixture, "b-max-seq");
        {
            auto                  v2_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle t2       = persist_and_bind(v2_store, fixture);
            ASSERT_EQ(t2->compare_publish(owner, {}, 1, base_pub),
                      ProgramTransitionPublishResult::Published);
        }
        const auto journal_at_max_seq = ProgramJournalRecord::create({
            base_pub.journal_record.id,
            "b-max-seq",
            fixture.version_value.id(),
            fixture.bundle_value.id(),
            kMaxI64,
            {"root", ContinuationState::Running, 1, 1},
            base_pub.journal_record.remaining_budget,
            base_pub.journal_record.inflight_reservation,
            std::nullopt,
            10});
        auto max_rdata         = run_record_data(base_pub.run_record);
        max_rdata.journal_head = journal_at_max_seq.id;
        const ProgramTransitionPublication pub_at_max_seq{
            ProgramRunRecord::create(std::move(max_rdata)), journal_at_max_seq, {}, {}};

        {
            auto store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
            (void)persist_and_bind(store, fixture);
            V3WriteFlags flags;
            flags.seed_run_from_v2         = true;
            flags.raise_store_write_format = true;
            write_v3_pub_to_harness(*store, pub_at_max_seq, base_pub.journal_record.id, 1, flags);
        }

        auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(reopened, fixture);
        const auto latest       = t->latest(owner, "b-max-seq");
        ASSERT_TRUE(latest.has_value());
        EXPECT_EQ(latest->id, pub_at_max_seq.journal_record.id);
        EXPECT_EQ(latest->sequence, kMaxI64);

        EXPECT_EQ(t->compare_publish_takeover(
                      owner, "b-max-seq", pub_at_max_seq.journal_record.id, 1),
                  ProgramTransitionPublishResult::Conflict);

        const auto next_over_seq = terminal_publication(
            fixture, pub_at_max_seq, ProgramTerminalStatus::Completed,
            ContinuationState::Completed, 20);
        ASSERT_EQ(next_over_seq.journal_record.sequence, kOverI64);
        EXPECT_EQ(t->compare_publish(
                      owner, pub_at_max_seq.journal_record.id, 1, next_over_seq),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(t->load(owner, "b-max-seq")->continuation().state, ContinuationState::Running);
    }

    // 3. Stored v2 run with fence == INT64_MAX + 1 returns Conflict on write_format=3 compare_publish.
    {
        TempDb     db;
        Fixture    fixture;
        const auto owner = fixture.artifact.owner_scope();
        const auto start = initial_publication(fixture, "b-v2-over-fence");
        {
            auto v2_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle t = persist_and_bind(v2_store, fixture);
            ASSERT_EQ(t->compare_publish(owner, {}, 1, start),
                      ProgramTransitionPublishResult::Published);
        }

        const auto j2 = ProgramJournalRecord::create({
            start.journal_record.id,
            "b-v2-over-fence",
            fixture.version_value.id(),
            fixture.bundle_value.id(),
            2,
            {"root", ContinuationState::Running, 1, kOverI64},
            start.journal_record.remaining_budget,
            start.journal_record.inflight_reservation,
            std::nullopt,
            20});
        auto r2_data          = run_record_data(start.run_record);
        r2_data.continuation  = j2.continuation;
        r2_data.journal_head  = j2.id;
        r2_data.updated_at_ms = 20;
        const auto r2         = ProgramRunRecord::create(std::move(r2_data));
        const auto wrapper2 =
            HarnessProgramRunRecord::create(fixture.artifact, r2, fixture.artifact.projection());
        const ProgramTransitionPublication pub2{r2, j2, {}, {}};
        const std::string                  p2_raw = pub2.serialize_canonical();

        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &raw), SQLITE_OK);
            neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(raw);
            const std::string sid    = harness_storage_run_id_for_test(owner, "b-v2-over-fence");
            const std::string j2_raw = j2.serialize_canonical();
            sqlite3_stmt* ins_j      = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "INSERT INTO neograph_harness_program_journal "
                          "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, record_json) "
                          "VALUES (?1, 2, ?2, ?3, ?4, ?5, ?6);",
                          -1, &ins_j, nullptr),
                      SQLITE_OK);
            sqlite3_bind_text(ins_j, 1, sid.c_str(), static_cast<int>(sid.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_j, 2, owner.c_str(), static_cast<int>(owner.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_j, 3, fixture.bundle_value.id().c_str(),
                              static_cast<int>(fixture.bundle_value.id().size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_j, 4, fixture.version_value.id().c_str(),
                              static_cast<int>(fixture.version_value.id().size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_j, 5, j2.id.c_str(), static_cast<int>(j2.id.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(ins_j, 6, j2_raw.c_str(), static_cast<int>(j2_raw.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(ins_j), SQLITE_DONE);
            sqlite3_finalize(ins_j);

            const std::string w2_raw = wrapper2.serialize().dump();
            sqlite3_stmt* upd_r      = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "UPDATE neograph_harness_runs "
                          "SET program_run_id=?1, journal_head=?2, record_json=?3, "
                          "program_publication_json=?4, updated_at_ms=20 "
                          "WHERE run_id=?5;",
                          -1, &upd_r, nullptr),
                      SQLITE_OK);
            sqlite3_bind_text(upd_r, 1, r2.id().c_str(), static_cast<int>(r2.id().size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd_r, 2, j2.id.c_str(), static_cast<int>(j2.id.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd_r, 3, w2_raw.c_str(), static_cast<int>(w2_raw.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd_r, 4, p2_raw.c_str(), static_cast<int>(p2_raw.size()), SQLITE_TRANSIENT);
            sqlite3_bind_text(upd_r, 5, sid.c_str(), static_cast<int>(sid.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(upd_r), SQLITE_DONE);
            sqlite3_finalize(upd_r);
            sqlite3_close(raw);
        }

        auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(reopened, fixture);
        const auto next_over_fence = terminal_publication(
            fixture, start, ProgramTerminalStatus::Completed, ContinuationState::Completed, 30,
            &j2, kOverI64);
        EXPECT_EQ(t->compare_publish(owner, j2.id, kOverI64, next_over_fence),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(t->load(owner, "b-v2-over-fence")->continuation().fence, kOverI64);
    }

    // 4. terminal_generation == INT64_MAX + 1 refuses standalone update cleanly as ResultUnbound in both v3 and v2.
    {
        TempDb                db;
        Fixture               fixture;
        const auto            owner = fixture.artifact.owner_scope();
        auto                  store = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t     = persist_and_bind(store, fixture);

        const auto parent     = initial_publication(fixture, "b-rel-parent");
        const auto child_init = initial_lineage_publication(fixture, "b-rel-child");
        ASSERT_EQ(t->compare_publish(owner, {}, 1, parent), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, child_init),
                  ProgramTransitionPublishResult::Published);

        auto kid = relation_child("b-rel-child", ProgramChildState::Publishing);
        kid.invocation.parent_run_id = "b-rel-parent";
        ASSERT_EQ(t->insert_child_relation(owner, "b-rel-parent", 1, kid).status,
                  ProgramChildRelationStatus::Applied);
        kid.state = ProgramChildState::Dispatched;
        ASSERT_EQ(t->update_child_relation(owner, "b-rel-parent", 1, 1, kid).status,
                  ProgramChildRelationStatus::Applied);

        auto bad_kid                = kid;
        bad_kid.state               = ProgramChildState::Completed;
        bad_kid.terminal_result     = relation_child_result(fixture, "b-rel-child-g2");
        bad_kid.terminal_generation = kOverI64;
        const auto upd_res = t->update_child_relation(owner, "b-rel-parent", 1, 2, bad_kid);
        EXPECT_EQ(upd_res.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(upd_res.refusal, ProgramChildRelationRefusal::ResultUnbound);
        ASSERT_TRUE(upd_res.relation.has_value());
        EXPECT_EQ(upd_res.relation->child().state, ProgramChildState::Dispatched);
        ASSERT_TRUE(upd_res.head.has_value());
        EXPECT_EQ(upd_res.head->epoch(), 2U);

        // Same terminal_generation > INT64_MAX check on write_format=2 (RelationReads::generation).
        TempDb                v2_db;
        auto                  v2_store = std::make_shared<SqliteHarnessRecordStore>(v2_db.path.string(), v2_options());
        TransitionStoreHandle t2       = persist_and_bind(v2_store, fixture);
        ASSERT_EQ(t2->compare_publish(owner, {}, 1, initial_publication(fixture, "b-v2-rel-parent")),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t2->compare_publish(owner, {}, 1, initial_lineage_publication(fixture, "b-v2-rel-child")),
                  ProgramTransitionPublishResult::Published);
        auto v2_kid = relation_child("b-v2-rel-child", ProgramChildState::Publishing);
        v2_kid.invocation.parent_run_id = "b-v2-rel-parent";
        ASSERT_EQ(t2->insert_child_relation(owner, "b-v2-rel-parent", 1, v2_kid).status,
                  ProgramChildRelationStatus::Applied);
        v2_kid.state = ProgramChildState::Dispatched;
        ASSERT_EQ(t2->update_child_relation(owner, "b-v2-rel-parent", 1, 1, v2_kid).status,
                  ProgramChildRelationStatus::Applied);
        auto v2_bad                = v2_kid;
        v2_bad.state               = ProgramChildState::Completed;
        v2_bad.terminal_result     = relation_child_result(fixture, "b-v2-rel-child-g2");
        v2_bad.terminal_generation = kOverI64;
        const auto v2_res          = t2->update_child_relation(owner, "b-v2-rel-parent", 1, 2, v2_bad);
        EXPECT_EQ(v2_res.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(v2_res.refusal, ProgramChildRelationRefusal::ResultUnbound);
        ASSERT_TRUE(v2_res.relation.has_value());
        EXPECT_EQ(v2_res.relation->child().state, ProgramChildState::Dispatched);
        ASSERT_TRUE(v2_res.head.has_value());
        EXPECT_EQ(v2_res.head->epoch(), 2U);
    }

    // 5. Legacy v2 relation head at epoch == INT64_MAX under write_format=3 fails closed without IntegerOutOfRange.
    {
        TempDb          db;
        const RunBudget two_child_budget{2000, 200, 200, 2, 20, 200, 2, 2, 2};
        Fixture         fixture;
        fixture.policy_value = [&]() {
            PolicySnapshotBuilder builder;
            builder.id("persist-policy-two-children")
                .semantic_version("1.0.0")
                .owner_scope("tenant-persist")
                .admission_profile(fixture.profile_value)
                .budget_ceiling(BudgetLimits{2000, 200, 200, 2, 20, 200, 2, 2, 2});
            return std::move(builder).build();
        }();
        fixture.version_value = ProgramVersion(ProgramVersionData(
            fixture.bundle_value.id(),
            fixture.profile_value,
            fixture.policy_value,
            {},
            fixture.policy_value.owner_scope(),
            CoreMaterializationReceipt{"persist-compiler/v1",
                                       fixture.registry_value.fingerprint(),
                                       fixture.bundle_value.core_plan_identities(),
                                       {}}));
        fixture.artifact = HarnessProgramArtifactRecord::create(
            "artifact-two-children", fixture.policy_value.owner_scope(),
            fixture.bundle_value, fixture.version_value,
            HarnessInvocationTemplate{json{{"request", "hello"}}, two_child_budget},
            json{{"status", "queued"}});
        const auto owner = fixture.artifact.owner_scope();

        const auto ep_parent       = initial_publication(fixture, "v2-ep-parent", two_child_budget);
        const auto ep_parent_close = initial_publication(fixture, "v2-ep-parent-close", two_child_budget);
        const auto ep_child        = initial_publication(fixture, "v2-ep-child", two_child_budget);
        auto       ep_kid          = relation_child("v2-ep-child", ProgramChildState::Publishing);
        ep_kid.invocation.parent_run_id = "v2-ep-parent";
        auto ep_close_kid = relation_child("v2-ep-kid-close", ProgramChildState::Publishing);
        ep_close_kid.invocation.parent_run_id = "v2-ep-parent-close";

        {
            auto v2_store = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
            TransitionStoreHandle t = persist_and_bind(v2_store, fixture);
            ASSERT_EQ(t->compare_publish(owner, {}, 1, ep_parent),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(t->compare_publish(owner, {}, 1, ep_parent_close),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(t->compare_publish(owner, {}, 1, ep_child),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(t->insert_child_relation(owner, "v2-ep-parent", 1, ep_kid).status,
                      ProgramChildRelationStatus::Applied);
            ep_kid.state = ProgramChildState::Dispatched;
            ASSERT_EQ(t->update_child_relation(owner, "v2-ep-parent", 1, 1, ep_kid).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(t->insert_child_relation(owner, "v2-ep-parent-close", 1, ep_close_kid).status,
                      ProgramChildRelationStatus::Applied);
        }

        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &raw), SQLITE_OK);
            neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(raw);
            struct HeadRow {
                std::string owner;
                std::string parent;
                std::string json_text;
            };
            std::vector<HeadRow> heads;
            sqlite3_stmt*        sel = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT owner_scope, parent_run_id, record_json "
                          "FROM neograph_harness_program_child_relation_heads;",
                          -1, &sel, nullptr),
                      SQLITE_OK);
            while (true) {
                const int rc = sqlite3_step(sel);
                if (rc == SQLITE_DONE) break;
                ASSERT_EQ(rc, SQLITE_ROW);
                auto head = ProgramChildRelationHead::parse(
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)));
                auto hd  = head.data();
                hd.epoch = kMaxI64;
                heads.push_back(HeadRow{
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 0)),
                    reinterpret_cast<const char*>(sqlite3_column_text(sel, 1)),
                    ProgramChildRelationHead::create(std::move(hd)).serialize_canonical()});
            }
            sqlite3_finalize(sel);
            ASSERT_EQ(heads.size(), 2U);

            for (const auto& h : heads) {
                sqlite3_stmt* upd = nullptr;
                ASSERT_EQ(sqlite3_prepare_v2(
                              raw,
                              "UPDATE neograph_harness_program_child_relation_heads "
                              "SET record_json=?1 WHERE owner_scope=?2 AND parent_run_id=?3;",
                              -1, &upd, nullptr),
                          SQLITE_OK);
                sqlite3_bind_text(upd, 1, h.json_text.c_str(), static_cast<int>(h.json_text.size()),
                                  SQLITE_TRANSIENT);
                sqlite3_bind_text(upd, 2, h.owner.c_str(), static_cast<int>(h.owner.size()),
                                  SQLITE_TRANSIENT);
                sqlite3_bind_text(upd, 3, h.parent.c_str(), static_cast<int>(h.parent.size()),
                                  SQLITE_TRANSIENT);
                ASSERT_EQ(sqlite3_step(upd), SQLITE_DONE);
                sqlite3_finalize(upd);
            }
            sqlite3_close(raw);
        }

        auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(reopened, fixture);

        auto completed_child            = ep_kid;
        completed_child.state           = ProgramChildState::Completed;
        completed_child.terminal_result = relation_child_result(fixture, "v2-ep-child");
        const auto rel_refused =
            t->update_child_relation(owner, "v2-ep-parent", 1, 2, completed_child);
        EXPECT_EQ(rel_refused.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(rel_refused.refusal, ProgramChildRelationRefusal::Invalid);
        ASSERT_TRUE(rel_refused.relation.has_value());
        EXPECT_EQ(rel_refused.relation->child().state, ProgramChildState::Dispatched);
        EXPECT_EQ(rel_refused.relation->row_version(), 2U);
        ASSERT_TRUE(rel_refused.head.has_value());
        EXPECT_EQ(rel_refused.head->epoch(), kMaxI64);
        EXPECT_EQ(t->load_child_relation_head(owner, "v2-ep-parent")->epoch(), kMaxI64);

        auto new_kid                     = relation_child("v2-ep-new-kid", ProgramChildState::Publishing);
        new_kid.invocation.parent_run_id = "v2-ep-parent";
        const auto ins_refused = t->insert_child_relation(owner, "v2-ep-parent", 1, new_kid);
        EXPECT_EQ(ins_refused.status, ProgramChildRelationStatus::Refused);
        EXPECT_EQ(ins_refused.refusal, ProgramChildRelationRefusal::Invalid);
        EXPECT_FALSE(ins_refused.relation.has_value());
        ASSERT_TRUE(ins_refused.head.has_value());
        EXPECT_EQ(ins_refused.head->epoch(), kMaxI64);
        EXPECT_FALSE(t->load_child_relation(owner, "v2-ep-parent", "v2-ep-new-kid").has_value());
        EXPECT_EQ(t->load_child_relation_head(owner, "v2-ep-parent")->epoch(), kMaxI64);

        const auto close_term = terminal_publication(
            fixture, ep_parent_close, ProgramTerminalStatus::Completed,
            ContinuationState::Completed, 20);
        EXPECT_EQ(t->compare_publish(owner, ep_parent_close.journal_record.id, 1, close_term),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(t->load(owner, "v2-ep-parent-close")->continuation().state,
                  ContinuationState::Running);
        ASSERT_TRUE(t->load_child_relation_head(owner, "v2-ep-parent-close").has_value());
        EXPECT_EQ(t->load_child_relation_head(owner, "v2-ep-parent-close")->epoch(), kMaxI64);
    }
}

TEST(HarnessProgramStoreTest, Slice12cLazyV2ToV3SeedingMutantsAndWalRace) {
    TempDb  db;
    Fixture fixture;
    const auto owner = fixture.artifact.owner_scope();

    const auto sp1 = initial_lineage_publication(fixture, "seed-pub");
    auto       sp1_ctx = sp1;
    sp1_ctx.context_publication = context_publication("seed-pub", 1);
    const auto sp_hook_pending  = make_harness_hook_pending(owner, "seed-pub");
    sp1_ctx.hook_outbox_entries = {sp_hook_pending};

    auto sp2                = publication_with_effect(fixture, sp1_ctx);
    sp2.context_publication = context_publication("seed-pub", 2, sp1_ctx.context_publication->epoch.id());
    sp2.hook_outbox_entries = {advance_harness_hook_dispatched(sp_hook_pending)};
    attach_same_generation_lineage(sp2, *sp1_ctx.run_lineage);

    const auto st1 = initial_lineage_publication(fixture, "seed-takeover");
    auto       st2 = terminal_publication(
        fixture, st1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 25);
    attach_same_generation_lineage(st2, *st1.run_lineage);

    const auto sc1 = initial_lineage_publication(fixture, "seed-child");

    auto sf_src1 = initial_lineage_publication(
        fixture, "seed-fork-src", fixture.artifact.invocation_template().budget, 10);
    sf_src1.context_publication = context_publication("seed-fork-src", 1);
    auto sf_src2                = publication_with_effect(fixture, sf_src1);
    sf_src2.context_publication.reset();
    attach_same_generation_lineage(sf_src2, *sf_src1.run_lineage);
    RunBudget debited_src_budget;
    debited_src_budget.max_concurrency = sf_src2.run_lineage->remaining_budget().max_concurrency;
    auto sf_dst = initial_publication(
        fixture, "seed-fork-dst", sf_src2.run_lineage->remaining_budget(), 20);
    sf_dst.context_publication = context_publication("seed-fork-dst", 1);
    attach_fork_receipt(sf_dst, sf_src2.run_record);
    sf_dst.migration_plan = MigrationPlan::create(MigrationPlanData{
        fixture.version_value.id(), fixture.version_value.id(), owner,
        MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_initial_lineage(sf_dst);
    sf_dst.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        sf_src2.run_lineage->owner_scope(), sf_src2.run_lineage->lineage_id(),
        sf_src2.run_lineage->root_run_id(), sf_src2.run_lineage->active_generation(),
        sf_src2.run_lineage->active_generation_id(), sf_src2.run_lineage->active_run_record_id(),
        sf_src2.run_lineage->active_journal_head(), debited_src_budget,
        sf_src2.run_lineage->inflight_reservation(), sf_src2.run_lineage->id(),
        sf_src2.run_lineage->created_at_ms(), sf_dst.run_record.updated_at_ms(),
        sf_src2.run_lineage->committed_descendant_budget()});

    const json sr_handoff{{"handoff", 1}};
    const json sr_input{{"handoff", sr_handoff}, {"previous_run_id", "seed-repl-v2"}};
    Fixture    sr_target_fixture;
    sr_target_fixture.bundle_value  = bundle(sr_target_fixture.registry_value, 'a', 'b');
    sr_target_fixture.version_value = ProgramVersion(ProgramVersionData(
        sr_target_fixture.bundle_value.id(), sr_target_fixture.profile_value,
        sr_target_fixture.policy_value, {}, sr_target_fixture.policy_value.owner_scope(),
        CoreMaterializationReceipt{"persist-compiler/v1",
                                   sr_target_fixture.registry_value.fingerprint(),
                                   sr_target_fixture.bundle_value.core_plan_identities(), {}}));
    sr_target_fixture.artifact = HarnessProgramArtifactRecord::create(
        "artifact-repl-gen2", sr_target_fixture.policy_value.owner_scope(),
        sr_target_fixture.bundle_value, sr_target_fixture.version_value,
        HarnessInvocationTemplate{sr_input, budget()}, json{{"status", "queued"}});

    auto       sr1 = initial_lineage_publication(fixture, "seed-repl-v2");
    sr1.commands   = replacement_checkpoint_entries(fixture, sr_handoff);
    const auto sr_successor_budget =
        program_replacement_remaining_budget(sr1.run_record, *sr1.run_lineage, 30);
    auto sr_gen2 =
        initial_publication(sr_target_fixture, "seed-repl-v3-gen2", sr_successor_budget, 30);
    attach_replacement_successor(sr_gen2, *sr1.run_lineage, *sr1.run_generation, sr1.run_record,
                                 sr1.commands.back());

    const auto s_race1    = initial_lineage_publication(fixture, "seed-race");
    const auto untouched1 = initial_lineage_publication(fixture, "untouched-v2");
    auto       untouched2 = terminal_publication(
        fixture, untouched1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 25);
    attach_same_generation_lineage(untouched2, *untouched1.run_lineage);

    // Phase A: Populate all initial streams under write_format = 2.
    {
        auto v2_store           = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle t = persist_and_bind(v2_store, fixture);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, sp1_ctx), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, st1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, sc1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, sf_src1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, sf_src1.journal_record.id, 1, sf_src2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, sr1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, s_race1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, untouched1),
                  ProgramTransitionPublishResult::Published);
    }

    // Phase B: Reopen under default write_format = 3 and test lazy v2->v3 seeding + concurrent WAL race.
    {
        auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(store, fixture);
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));

        // 1. AlreadyPresent on V2 stays a no-op without raising store_header.
        EXPECT_EQ(t->compare_publish(owner, {}, 1, sp1_ctx),
                  ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));

        // 2. Publish seeding freezes legacy v2 rows at seq 1 while spliced reads return seq 1 & 2,
        //    and replaying on V3Seeded also returns AlreadyPresent as a no-op.
        ASSERT_EQ(t->compare_publish(owner, sp1_ctx.journal_record.id, 1, sp2),
                  ProgramTransitionPublishResult::Published);
        EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));
        EXPECT_EQ(t->compare_publish(owner, sp1_ctx.journal_record.id, 1, sp2),
                  ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(t->latest(owner, "seed-pub")->id, sp2.journal_record.id);
        EXPECT_EQ(t->load_events(owner, "seed-pub").size(), 2U);
        EXPECT_EQ(t->load_context_publications(owner, "seed-pub").size(), 2U);
        EXPECT_EQ(t->load_hook_outbox_entries(owner, "seed-pub").size(), 1U);
        EXPECT_EQ(t->load_hook_outbox_entries(owner, "seed-pub")[0].data().state,
                  HookExecutionState::Dispatched);
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            const std::string sp_sid = harness_storage_run_id_for_test(owner, "seed-pub");
            sqlite3_stmt*     stmt   = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT COUNT(*) FROM neograph_harness_program_journal WHERE run_id=?1",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            sqlite3_bind_text(stmt, 1, sp_sid.c_str(), static_cast<int>(sp_sid.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(stmt, 0), 1);
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
        }

        // 3. Takeover seeding + post-v2-takeover retry/fence safety.
        ASSERT_EQ(t->compare_publish_takeover(owner, "seed-takeover", st1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(t->compare_publish_takeover(owner, "seed-takeover", st1.journal_record.id, 1),
                  ProgramTransitionPublishResult::Stale);
        EXPECT_EQ(t->compare_publish(owner, st1.journal_record.id, 1, st2),
                  ProgramTransitionPublishResult::Stale);
        const auto taken_st = t->latest(owner, "seed-takeover");
        ASSERT_TRUE(taken_st.has_value());
        EXPECT_EQ(t->load(owner, "seed-takeover")->continuation().fence, 2U);
        ASSERT_EQ(t->compare_publish_takeover(owner, "seed-takeover", taken_st->id, 2),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(t->load(owner, "seed-takeover")->continuation().fence, 3U);

        // 4. Child relation insert + update seeding from v2 parent run.
        auto kid = relation_child("seed-kid-1", ProgramChildState::Publishing);
        kid.invocation.parent_run_id = "seed-child";
        ASSERT_EQ(t->insert_child_relation(owner, "seed-child", 1, kid).status,
                  ProgramChildRelationStatus::Applied);
        kid.state = ProgramChildState::Dispatched;
        ASSERT_EQ(t->update_child_relation(owner, "seed-child", 1, 1, kid).status,
                  ProgramChildRelationStatus::Applied);
        kid.state           = ProgramChildState::Completed;
        kid.terminal_result = relation_child_result(fixture, "seed-kid-1");
        ASSERT_EQ(t->update_child_relation(owner, "seed-child", 1, 2, kid).status,
                  ProgramChildRelationStatus::Applied);
        const auto kids = t->load_child_relations(owner, "seed-child");
        ASSERT_EQ(kids.size(), 1U);
        EXPECT_EQ(kids[0].child().state, ProgramChildState::Completed);

        // 5. Fork source lineage debit seeding (cross-stream v2 source lineage + new v3 target).
        ASSERT_EQ(t->compare_publish(owner, {}, 1, sf_dst),
                  ProgramTransitionPublishResult::Published);
        const auto debited_lin = t->load_lineage(owner, sf_src1.run_lineage->lineage_id());
        ASSERT_TRUE(debited_lin.has_value());
        EXPECT_EQ(debited_lin->id(), sf_dst.fork_source_lineage->id());
        ASSERT_TRUE(t->load_migration_plan(owner, "seed-fork-dst").has_value());

        // 6. Replacement gen 2 on v2 gen 1 preserves legacy v2 gen 1 row and appends gen 2 to v3.
        TransitionStoreHandle t_repl = persist_and_bind(store, sr_target_fixture);
        ASSERT_EQ(t_repl->compare_publish(owner, {}, 1, sr_gen2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(t->load_generation(owner, sr1.run_lineage->lineage_id(), 1).has_value());
        ASSERT_TRUE(t->load_generation(owner, sr1.run_lineage->lineage_id(), 2).has_value());
        EXPECT_EQ(t->load_lineage(owner, sr1.run_lineage->lineage_id())->active_generation(), 2U);
        {
            sqlite3* raw = nullptr;
            ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                      SQLITE_OK);
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(
                          raw,
                          "SELECT MAX(generation) FROM neograph_harness_program_generations "
                          "WHERE owner_scope=?1 AND lineage_id=?2",
                          -1, &stmt, nullptr),
                      SQLITE_OK);
            sqlite3_bind_text(stmt, 1, owner.c_str(), static_cast<int>(owner.size()),
                              SQLITE_TRANSIENT);
            const auto& lid = sr1.run_lineage->lineage_id();
            sqlite3_bind_text(stmt, 2, lid.c_str(), static_cast<int>(lid.size()), SQLITE_TRANSIENT);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(stmt, 0), 1);
            sqlite3_finalize(stmt);
            sqlite3_close(raw);
        }
    }

    // 7. Concurrent WAL v2->v3 seeding race across two independent SqliteHarnessRecordStore instances.
    {
        auto store_a            = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        auto store_b            = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle ta = persist_and_bind(store_a, fixture);
        TransitionStoreHandle tb = store_b->bind_program_transitions(fixture.artifact);

        auto race_a = terminal_publication(
            fixture, s_race1, ProgramTerminalStatus::Completed, ContinuationState::Completed, 20);
        attach_same_generation_lineage(race_a, *s_race1.run_lineage);
        auto race_b = terminal_publication(
            fixture, s_race1, ProgramTerminalStatus::Failed, ContinuationState::Failed, 25);
        attach_same_generation_lineage(race_b, *s_race1.run_lineage);

        std::barrier                           ready(3);
        std::atomic<int>                       winners{0};
        std::atomic<int>                       conflicts{0};
        std::optional<ProgramTransitionPublishResult> res_a;
        std::optional<ProgramTransitionPublishResult> res_b;

        std::thread th_a([&] {
            ready.arrive_and_wait();
            res_a = ta->compare_publish(owner, s_race1.journal_record.id, 1, race_a);
            if (*res_a == ProgramTransitionPublishResult::Published) ++winners;
            if (*res_a == ProgramTransitionPublishResult::Conflict) ++conflicts;
        });
        std::thread th_b([&] {
            ready.arrive_and_wait();
            res_b = tb->compare_publish(owner, s_race1.journal_record.id, 1, race_b);
            if (*res_b == ProgramTransitionPublishResult::Published) ++winners;
            if (*res_b == ProgramTransitionPublishResult::Conflict) ++conflicts;
        });
        ready.arrive_and_wait();
        th_a.join();
        th_b.join();

        EXPECT_EQ(winners.load(), 1);
        EXPECT_EQ(conflicts.load(), 1);
        const std::string expected_winner_id =
            (*res_a == ProgramTransitionPublishResult::Published) ? race_a.journal_record.id
                                                                  : race_b.journal_record.id;
        auto reopened            = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle tr = persist_and_bind(reopened, fixture);
        ASSERT_TRUE(tr->latest(owner, "seed-race").has_value());
        EXPECT_EQ(tr->latest(owner, "seed-race")->id, expected_winner_id);
        EXPECT_EQ(tr->load_events(owner, "seed-race").size(), 2U);
    }

    // Phase C: Reopen under write_format = 2: seeded streams refuse writes with V3StreamUnderWriteFormat2,
    // while untouched-v2 remains writable under write_format = 2.
    {
        auto v2_reopen          = std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
        TransitionStoreHandle t = persist_and_bind(v2_reopen, fixture);

        const auto expect_v3_under_v2 = [&](auto&& fn, const char* label) {
            try {
                fn();
                FAIL() << "Expected V3StreamUnderWriteFormat2 for " << label;
            } catch (const program::detail::sqlite_v3::SqliteV3Error& err) {
                EXPECT_EQ(err.reason(),
                          program::detail::sqlite_v3::SqliteV3ErrorReason::V3StreamUnderWriteFormat2)
                    << label;
            }
        };

        auto sp3 = terminal_publication(
            fixture, sp2, ProgramTerminalStatus::Completed, ContinuationState::Completed, 40,
            &sp2.journal_record);
        attach_same_generation_lineage(sp3, *sp2.run_lineage);
        expect_v3_under_v2(
            [&] { (void)t->compare_publish(owner, sp2.journal_record.id, 1, sp3); }, "seed-pub");
        expect_v3_under_v2(
            [&] {
                (void)t->compare_publish_takeover(
                    owner, "seed-takeover", t->latest(owner, "seed-takeover")->id, 3);
            },
            "seed-takeover");
        auto extra_kid = relation_child("seed-kid-blocked", ProgramChildState::Publishing);
        extra_kid.invocation.parent_run_id = "seed-child";
        expect_v3_under_v2(
            [&] { (void)t->insert_child_relation(owner, "seed-child", 1, extra_kid); },
            "seed-child");
        expect_v3_under_v2(
            [&] { (void)t->compare_publish_takeover(owner, "seed-fork-src", sf_src2.journal_record.id, 1); },
            "seed-fork-src");
        TransitionStoreHandle t_repl_v2 =
            v2_reopen->bind_program_transitions(sr_target_fixture.artifact);
        expect_v3_under_v2(
            [&] {
                (void)t_repl_v2->compare_publish_takeover(
                    owner, "seed-repl-v3-gen2", sr_gen2.journal_record.id, 1);
            },
            "seed-repl-v3-gen2");
        expect_v3_under_v2(
            [&] {
                (void)t->compare_publish_takeover(owner, "seed-race", t->latest(owner, "seed-race")->id, 1);
            },
            "seed-race");

        EXPECT_EQ(t->compare_publish(owner, untouched1.journal_record.id, 1, untouched2),
                  ProgramTransitionPublishResult::Published);
    }
}

#ifdef NEOGRAPH_TESTING
TEST(HarnessProgramStoreTest, Slice12cLiveV3FaultPointsRollbackInProcess) {
    constexpr std::array<SqliteHarnessProgramFaultPoint, 5> kV3FaultPoints = {
        SqliteHarnessProgramFaultPoint::AfterBegin,
        SqliteHarnessProgramFaultPoint::AfterSegment,
        SqliteHarnessProgramFaultPoint::AfterIndexRows,
        SqliteHarnessProgramFaultPoint::AfterRefMove,
        SqliteHarnessProgramFaultPoint::BeforeCommit,
    };

    Fixture fixture;
    const auto owner = fixture.artifact.owner_scope();

    for (const auto point : kV3FaultPoints) {
        // (a) Live pure-v3 compare_publish fault rollback + clean retry.
        {
            TempDb db;
            const auto p1 = initial_lineage_publication(fixture, "live-fault-p3");
            {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                store->fail_next_program_transition_for_testing(point);
                EXPECT_THROW((void)t->compare_publish(owner, {}, 1, p1), std::runtime_error);
            }
            {
                auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(reopened, fixture);
                EXPECT_FALSE(t->latest(owner, "live-fault-p3").has_value());
                sqlite3* raw = nullptr;
                ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                          SQLITE_OK);
                EXPECT_EQ(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_runs"), 0);
                EXPECT_EQ(raw_query_i64(raw, "SELECT COUNT(*) FROM neograph_harness_v3_run_segment"), 0);
                sqlite3_close(raw);
                EXPECT_EQ(t->compare_publish(owner, {}, 1, p1),
                          ProgramTransitionPublishResult::Published);
            }
        }

        // (b) Live v2->v3 seed compare_publish fault rollback preserves store_header=2 + clean retry.
        {
            TempDb     db;
            const auto s1 = initial_lineage_publication(fixture, "live-fault-seed");
            auto       s2 = publication_with_effect(fixture, s1);
            attach_same_generation_lineage(s2, *s1.run_lineage);
            {
                auto v2_store =
                    std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
                TransitionStoreHandle t = persist_and_bind(v2_store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, s1),
                          ProgramTransitionPublishResult::Published);
            }
            {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                ASSERT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));
                store->fail_next_program_transition_for_testing(point);
                EXPECT_THROW(
                    (void)t->compare_publish(owner, s1.journal_record.id, 1, s2),
                    std::runtime_error);
                EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*store));
            }
            {
                auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(reopened, fixture);
                EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
                EXPECT_EQ(t->latest(owner, "live-fault-seed")->id, s1.journal_record.id);
                EXPECT_EQ(t->load_events(owner, "live-fault-seed").size(), 1U);
                sqlite3* raw = nullptr;
                ASSERT_EQ(sqlite3_open_v2(db.path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr),
                          SQLITE_OK);
                EXPECT_EQ(raw_query_i64(
                              raw, "SELECT write_format FROM neograph_harness_v3_store_header WHERE id=1"),
                          2);
                sqlite3_close(raw);
                ASSERT_EQ(t->compare_publish(owner, s1.journal_record.id, 1, s2),
                          ProgramTransitionPublishResult::Published);
                EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
            }
        }

        // (c) Live compare_publish_takeover fault rollback + clean retry.
        {
            TempDb     db;
            const auto t1 = initial_lineage_publication(fixture, "live-fault-takeover");
            {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, t1),
                          ProgramTransitionPublishResult::Published);
                store->fail_next_program_transition_for_testing(point);
                EXPECT_THROW(
                    (void)t->compare_publish_takeover(owner, "live-fault-takeover", t1.journal_record.id, 1),
                    std::runtime_error);
            }
            {
                auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(reopened, fixture);
                EXPECT_EQ(t->latest(owner, "live-fault-takeover")->id, t1.journal_record.id);
                EXPECT_EQ(t->load(owner, "live-fault-takeover")->continuation().fence, 1U);
                ASSERT_EQ(t->compare_publish_takeover(
                              owner, "live-fault-takeover", t1.journal_record.id, 1),
                          ProgramTransitionPublishResult::Published);
                EXPECT_EQ(t->load(owner, "live-fault-takeover")->continuation().fence, 2U);
            }
        }

        // (d) Live insert_child_relation fault rollback + clean retry.
        {
            TempDb     db;
            const auto cp1 = initial_lineage_publication(fixture, "live-fault-child");
            auto       kid = relation_child("live-fault-kid", ProgramChildState::Publishing);
            kid.invocation.parent_run_id = "live-fault-child";
            {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, cp1),
                          ProgramTransitionPublishResult::Published);
                store->fail_next_program_transition_for_testing(point);
                EXPECT_THROW(
                    (void)t->insert_child_relation(owner, "live-fault-child", 1, kid),
                    std::runtime_error);
            }
            {
                auto reopened           = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(reopened, fixture);
                EXPECT_TRUE(t->load_child_relations(owner, "live-fault-child").empty());
                ASSERT_EQ(t->insert_child_relation(owner, "live-fault-child", 1, kid).status,
                          ProgramChildRelationStatus::Applied);
                EXPECT_EQ(t->load_child_relations(owner, "live-fault-child").size(), 1U);
            }
        }
    }
}

TEST(HarnessProgramStoreTest, Slice12cLiveV3FaultPointsRollbackAfterLinuxSigkill) {
#ifdef __linux__
    constexpr std::array<SqliteHarnessProgramFaultPoint, 5> kV3FaultPoints = {
        SqliteHarnessProgramFaultPoint::AfterBegin,
        SqliteHarnessProgramFaultPoint::AfterSegment,
        SqliteHarnessProgramFaultPoint::AfterIndexRows,
        SqliteHarnessProgramFaultPoint::AfterRefMove,
        SqliteHarnessProgramFaultPoint::BeforeCommit,
    };

    Fixture    fixture;
    const auto owner = fixture.artifact.owner_scope();

    if (const auto* child_db = std::getenv("NEOGRAPH_SQLITE_V3_LIVE_CRASH_DB")) {
        const auto* op_env    = std::getenv("NEOGRAPH_SQLITE_V3_LIVE_CRASH_OP");
        const auto* point_env = std::getenv("NEOGRAPH_SQLITE_V3_LIVE_CRASH_POINT");
        ASSERT_NE(op_env, nullptr);
        ASSERT_NE(point_env, nullptr);
        const int op_idx    = std::atoi(op_env);
        const int point_idx = std::atoi(point_env);
        ASSERT_GE(op_idx, 0);
        ASSERT_LT(op_idx, 3);
        ASSERT_GE(point_idx, 0);
        ASSERT_LT(point_idx, 5);

        auto store              = std::make_shared<SqliteHarnessRecordStore>(child_db);
        TransitionStoreHandle t = persist_and_bind(store, fixture);
        const auto fault_point  = kV3FaultPoints[static_cast<std::size_t>(point_idx)];
        if (op_idx == 0) {
            const auto s1 = initial_lineage_publication(fixture, "live-sigkill-seed");
            auto       s2 = publication_with_effect(fixture, s1);
            attach_same_generation_lineage(s2, *s1.run_lineage);
            store->crash_next_program_transition_for_testing(fault_point);
            (void)t->compare_publish(owner, s1.journal_record.id, 1, s2);
        } else if (op_idx == 1) {
            const auto t1 = initial_lineage_publication(fixture, "live-sigkill-takeover");
            store->crash_next_program_transition_for_testing(fault_point);
            (void)t->compare_publish_takeover(owner, "live-sigkill-takeover", t1.journal_record.id, 1);
        } else {
            auto kid = relation_child("live-sigkill-kid", ProgramChildState::Publishing);
            kid.invocation.parent_run_id = "live-sigkill-child";
            store->crash_next_program_transition_for_testing(fault_point);
            (void)t->insert_child_relation(owner, "live-sigkill-child", 1, kid);
        }
        FAIL() << "Expected child process termination via SIGKILL";
    }

    const auto quote_shell = [](std::string_view value) {
        std::string out = "'";
        for (const char ch : value) {
            if (ch == '\'') {
                out += "'\"'\"'";
            } else {
                out += ch;
            }
        }
        out += "'";
        return out;
    };
    const auto executable = std::filesystem::read_symlink("/proc/self/exe").string();

    for (int op_idx = 0; op_idx < 3; ++op_idx) {
        for (int point_idx = 0; point_idx < 5; ++point_idx) {
            TempDb db;
            const auto s1 = initial_lineage_publication(fixture, "live-sigkill-seed");
            auto       s2 = publication_with_effect(fixture, s1);
            attach_same_generation_lineage(s2, *s1.run_lineage);
            const auto t1  = initial_lineage_publication(fixture, "live-sigkill-takeover");
            const auto cp1 = initial_lineage_publication(fixture, "live-sigkill-child");
            auto       kid = relation_child("live-sigkill-kid", ProgramChildState::Publishing);
            kid.invocation.parent_run_id = "live-sigkill-child";

            if (op_idx == 0) {
                auto v2_store =
                    std::make_shared<SqliteHarnessRecordStore>(db.path.string(), v2_options());
                TransitionStoreHandle t = persist_and_bind(v2_store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, s1),
                          ProgramTransitionPublishResult::Published);
            } else if (op_idx == 1) {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, t1),
                          ProgramTransitionPublishResult::Published);
            } else {
                auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
                TransitionStoreHandle t = persist_and_bind(store, fixture);
                ASSERT_EQ(t->compare_publish(owner, {}, 1, cp1),
                          ProgramTransitionPublishResult::Published);
            }

            const std::string command =
                "/usr/bin/env NEOGRAPH_SQLITE_V3_LIVE_CRASH_DB=" + quote_shell(db.path.string()) +
                " NEOGRAPH_SQLITE_V3_LIVE_CRASH_OP=" + std::to_string(op_idx) +
                " NEOGRAPH_SQLITE_V3_LIVE_CRASH_POINT=" + std::to_string(point_idx) + " " +
                quote_shell(executable) +
                " --gtest_filter=HarnessProgramStoreTest.Slice12cLiveV3FaultPointsRollbackAfterLinuxSigkill";
            const int status = std::system(command.c_str());
            ASSERT_NE(status, -1);
            ASSERT_TRUE(WIFEXITED(status));
            EXPECT_EQ(WEXITSTATUS(status), 128 + SIGKILL)
                << "op=" << op_idx << " point=" << point_idx;

            auto                  reopened = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
            TransitionStoreHandle t        = persist_and_bind(reopened, fixture);
            if (op_idx == 0) {
                EXPECT_FALSE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
                EXPECT_EQ(t->latest(owner, "live-sigkill-seed")->id, s1.journal_record.id);
                EXPECT_EQ(t->load_events(owner, "live-sigkill-seed").size(), 1U);
                ASSERT_EQ(t->compare_publish(owner, s1.journal_record.id, 1, s2),
                          ProgramTransitionPublishResult::Published);
                EXPECT_TRUE(neograph::mcp::detail::SqliteHarnessV3Access::store_header_is_v3(*reopened));
                EXPECT_EQ(t->latest(owner, "live-sigkill-seed")->id, s2.journal_record.id);
            } else if (op_idx == 1) {
                EXPECT_EQ(t->latest(owner, "live-sigkill-takeover")->id, t1.journal_record.id);
                EXPECT_EQ(t->load(owner, "live-sigkill-takeover")->continuation().fence, 1U);
                ASSERT_EQ(
                    t->compare_publish_takeover(owner, "live-sigkill-takeover", t1.journal_record.id, 1),
                    ProgramTransitionPublishResult::Published);
                EXPECT_EQ(t->load(owner, "live-sigkill-takeover")->continuation().fence, 2U);
            } else {
                EXPECT_TRUE(t->load_child_relations(owner, "live-sigkill-child").empty());
                ASSERT_EQ(t->insert_child_relation(owner, "live-sigkill-child", 1, kid).status,
                          ProgramChildRelationStatus::Applied);
                EXPECT_EQ(t->load_child_relations(owner, "live-sigkill-child").size(), 1U);
            }
        }
    }
#endif
}
#endif

TEST(HarnessProgramStoreTest, Slice12cO7OlderBinaryGuardOnV3WrittenDb) {
    TempDb  db;
    Fixture fixture;
    const auto owner = fixture.artifact.owner_scope();

    {
        auto store              = std::make_shared<SqliteHarnessRecordStore>(db.path.string());
        TransitionStoreHandle t = persist_and_bind(store, fixture);
        ASSERT_EQ(t->compare_publish(owner, {}, 1, initial_lineage_publication(fixture, "o7-v3")),
                  ProgramTransitionPublishResult::Published);
    }

    const std::string aid = fixture.artifact.artifact_id();
    const std::string insert_dummy_run =
        "INSERT INTO neograph_harness_runs "
        "(run_id, artifact_id, revision_digest, protocol_version, profile, status, "
        "source_run_id, source_checkpoint_id, owner_scope, bundle_id, program_version_id, "
        "program_run_id, journal_head, program_publication_json, record_json, updated_at_ms) "
        "VALUES ('o7-dummy-run', '" + aid + "', 'rev', 'v1', 'prof', 'running', '', '', '" +
        owner + "', 'b', 'v', '', '', '', '{}', 1);";
    const std::string insert_extra_run =
        "INSERT INTO neograph_harness_runs "
        "(run_id, artifact_id, revision_digest, protocol_version, profile, status, "
        "source_run_id, source_checkpoint_id, owner_scope, bundle_id, program_version_id, "
        "program_run_id, journal_head, program_publication_json, record_json, updated_at_ms) "
        "VALUES ('o7-extra-run', '" + aid + "', 'rev', 'v1', 'prof', 'running', '', '', '" +
        owner + "', 'b', 'v', '', '', '', '{}', 1);";

    struct GuardedTableSpec {
        const char* table;
        const char* seed_insert;
        std::string extra_insert;
        const char* update_sql;
        const char* delete_sql;  // Topological reverse-FK order!
    };

    const std::array<GuardedTableSpec, 16> specs = {{
        {"neograph_harness_program_child_relations",
         "INSERT INTO neograph_harness_program_child_relations "
         "(owner_scope, parent_run_id, child_run_id, ordinal, open, record_json) "
         "VALUES ('o7-owner', 'o7-parent', 'o7-kid', 1, 1, '{}');",
         "INSERT INTO neograph_harness_program_child_relations "
         "(owner_scope, parent_run_id, child_run_id, ordinal, open, record_json) "
         "VALUES ('o7-owner', 'o7-parent', 'o7-kid-2', 2, 1, '{}');",
         "UPDATE neograph_harness_program_child_relations SET open=0 WHERE child_run_id='o7-kid';",
         "DELETE FROM neograph_harness_program_child_relations WHERE child_run_id='o7-kid';"},
        {"neograph_harness_program_child_relation_heads",
         "INSERT INTO neograph_harness_program_child_relation_heads "
         "(owner_scope, parent_run_id, record_json) VALUES ('o7-owner', 'o7-parent', '{}');",
         "INSERT INTO neograph_harness_program_child_relation_heads "
         "(owner_scope, parent_run_id, record_json) VALUES ('o7-owner', 'o7-parent-2', '{}');",
         "UPDATE neograph_harness_program_child_relation_heads SET record_json='{\"x\":1}' "
         "WHERE parent_run_id='o7-parent';",
         "DELETE FROM neograph_harness_program_child_relation_heads WHERE parent_run_id='o7-parent';"},
        {"neograph_harness_program_generation_publications",
         "INSERT INTO neograph_harness_program_generation_publications "
         "(owner_scope, lineage_id, generation, generation_id, publication_json) "
         "VALUES ('o7-owner', 'o7-lin', 1, 'o7-gen-1', '{}');",
         "INSERT INTO neograph_harness_program_generation_publications "
         "(owner_scope, lineage_id, generation, generation_id, publication_json) "
         "VALUES ('o7-owner', 'o7-lin', 2, 'o7-gen-2', '{}');",
         "UPDATE neograph_harness_program_generation_publications SET publication_json='{\"x\":1}' "
         "WHERE generation_id='o7-gen-1';",
         "DELETE FROM neograph_harness_program_generation_publications "
         "WHERE generation_id='o7-gen-1';"},
        {"neograph_harness_program_generations",
         "INSERT INTO neograph_harness_program_generations "
         "(owner_scope, lineage_id, generation, generation_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin', 1, 'o7-gen-1', '{}');",
         "INSERT INTO neograph_harness_program_generations "
         "(owner_scope, lineage_id, generation, generation_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin', 2, 'o7-gen-2', '{}');",
         "UPDATE neograph_harness_program_generations SET record_json='{\"x\":1}' "
         "WHERE generation_id='o7-gen-1';",
         "DELETE FROM neograph_harness_program_generations WHERE generation_id='o7-gen-1';"},
        {"neograph_harness_program_lineage_history",
         "INSERT INTO neograph_harness_program_lineage_history "
         "(owner_scope, lineage_id, head_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin', 'o7-head-1', '{}');",
         "INSERT INTO neograph_harness_program_lineage_history "
         "(owner_scope, lineage_id, head_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin', 'o7-head-2', '{}');",
         "UPDATE neograph_harness_program_lineage_history SET record_json='{\"x\":1}' "
         "WHERE head_id='o7-head-1';",
         "DELETE FROM neograph_harness_program_lineage_history WHERE head_id='o7-head-1';"},
        {"neograph_harness_program_lineage_runs",
         "INSERT INTO neograph_harness_program_lineage_runs "
         "(owner_scope, program_run_id, lineage_id) VALUES ('o7-owner', 'o7-prog-run', 'o7-lin');",
         "INSERT INTO neograph_harness_program_lineage_runs "
         "(owner_scope, program_run_id, lineage_id) VALUES ('o7-owner', 'o7-prog-run-2', 'o7-lin');",
         "UPDATE neograph_harness_program_lineage_runs SET lineage_id='o7-lin' "
         "WHERE program_run_id='o7-prog-run';",
         "DELETE FROM neograph_harness_program_lineage_runs WHERE program_run_id='o7-prog-run';"},
        {"neograph_harness_program_lineage_heads",
         "INSERT INTO neograph_harness_program_lineage_heads "
         "(owner_scope, lineage_id, head_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin', 'o7-head-1', '{}');",
         "INSERT INTO neograph_harness_program_lineage_heads "
         "(owner_scope, lineage_id, head_id, record_json) "
         "VALUES ('o7-owner', 'o7-lin-2', 'o7-head-2', '{}');",
         "UPDATE neograph_harness_program_lineage_heads SET head_id='o7-head-u' "
         "WHERE lineage_id='o7-lin';",
         "DELETE FROM neograph_harness_program_lineage_heads WHERE lineage_id='o7-lin';"},
        {"neograph_harness_program_journal",
         "INSERT INTO neograph_harness_program_journal "
         "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 1, 'o7-owner', 'b', 'v', 'j1', '{}');",
         "INSERT INTO neograph_harness_program_journal "
         "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 2, 'o7-owner', 'b', 'v', 'j2', '{}');",
         "UPDATE neograph_harness_program_journal SET record_json='{\"x\":1}' WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_journal WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_events",
         "INSERT INTO neograph_harness_program_events "
         "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 1, 'o7-owner', 'b', 'v', 'e1', '{}');",
         "INSERT INTO neograph_harness_program_events "
         "(run_id, sequence, owner_scope, bundle_id, program_version_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 2, 'o7-owner', 'b', 'v', 'e2', '{}');",
         "UPDATE neograph_harness_program_events SET record_json='{\"x\":1}' WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_events WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_effects",
         "INSERT INTO neograph_harness_program_effects "
         "(run_id, sequence, owner_scope, record_id, record_json) "
         "VALUES ('o7-dummy-run', 1, 'o7-owner', 'ef1', '{}');",
         "INSERT INTO neograph_harness_program_effects "
         "(run_id, sequence, owner_scope, record_id, record_json) "
         "VALUES ('o7-dummy-run', 2, 'o7-owner', 'ef2', '{}');",
         "UPDATE neograph_harness_program_effects SET record_json='{\"x\":1}' WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_effects WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_javascript_commands",
         "INSERT INTO neograph_harness_program_javascript_commands "
         "(run_id, sequence, owner_scope, bundle_id, coordinate_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 1, 'o7-owner', 'b', 'c1', 'js1', '{}');",
         "INSERT INTO neograph_harness_program_javascript_commands "
         "(run_id, sequence, owner_scope, bundle_id, coordinate_id, record_id, record_json) "
         "VALUES ('o7-dummy-run', 2, 'o7-owner', 'b', 'c2', 'js2', '{}');",
         "UPDATE neograph_harness_program_javascript_commands SET record_json='{\"x\":1}' "
         "WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_javascript_commands WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_context_publications",
         "INSERT INTO neograph_harness_program_context_publications "
         "(run_id, sequence, owner_scope, record_json) VALUES ('o7-dummy-run', 1, 'o7-owner', '{}');",
         "INSERT INTO neograph_harness_program_context_publications "
         "(run_id, sequence, owner_scope, record_json) VALUES ('o7-dummy-run', 2, 'o7-owner', '{}');",
         "UPDATE neograph_harness_program_context_publications SET record_json='{\"x\":1}' "
         "WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_context_publications WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_hook_outbox",
         "INSERT INTO neograph_harness_program_hook_outbox "
         "(run_id, owner_scope, invocation_id, head_id, record_json) "
         "VALUES ('o7-dummy-run', 'o7-owner', 'inv1', 'h1', '{}');",
         "INSERT INTO neograph_harness_program_hook_outbox "
         "(run_id, owner_scope, invocation_id, head_id, record_json) "
         "VALUES ('o7-dummy-run', 'o7-owner', 'inv2', 'h2', '{}');",
         "UPDATE neograph_harness_program_hook_outbox SET record_json='{\"x\":1}' "
         "WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_hook_outbox WHERE run_id='o7-dummy-run';"},
        {"neograph_harness_program_graph_migration_capsules",
         "INSERT INTO neograph_harness_program_graph_migration_capsules "
         "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_json) "
         "VALUES ('o7-owner', 'o7-dummy-run', 'h1', 'cap1', '{}');",
         "INSERT INTO neograph_harness_program_graph_migration_capsules "
         "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_json) "
         "VALUES ('o7-owner', 'o7-dummy-run', 'h1', 'cap2', '{}');",
         "UPDATE neograph_harness_program_graph_migration_capsules SET capsule_json='{\"x\":1}' "
         "WHERE capsule_id='cap1';",
         "DELETE FROM neograph_harness_program_graph_migration_capsules WHERE capsule_id='cap1';"},
        {"neograph_harness_program_execution_leases",
         "INSERT INTO neograph_harness_program_execution_leases "
         "(owner_scope, program_run_id, lease_id, lease_json) "
         "VALUES ('o7-owner', 'o7-dummy-run', 'lease1', '{}');",
         "INSERT INTO neograph_harness_program_execution_leases "
         "(owner_scope, program_run_id, lease_id, lease_json) "
         "VALUES ('o7-owner', 'o7-extra-run', 'lease2', '{}');",
         "UPDATE neograph_harness_program_execution_leases SET lease_json='{\"x\":1}' "
         "WHERE program_run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_program_execution_leases WHERE program_run_id='o7-dummy-run';"},
        {"neograph_harness_runs",
         insert_dummy_run.c_str(),
         insert_extra_run,
         "UPDATE neograph_harness_runs SET status='completed' WHERE run_id='o7-dummy-run';",
         "DELETE FROM neograph_harness_runs WHERE run_id='o7-dummy-run';"},
    }};

    // Seed parents before children using an authorized connection so BEFORE UPDATE/DELETE triggers fire.
    {
        sqlite3* seed_db = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &seed_db), SQLITE_OK);
        neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(seed_db);
        ASSERT_EQ(raw_exec_rc(seed_db, "PRAGMA foreign_keys = ON;").first, SQLITE_OK);
        const std::array<std::size_t, 16> kSeedOrder = {
            15, 6, 3, 2, 4, 5, 1, 0, 7, 8, 9, 10, 11, 12, 13, 14};
        for (const std::size_t idx : kSeedOrder) {
            const auto [rc, err] = raw_exec_rc(seed_db, specs[idx].seed_insert);
            ASSERT_EQ(rc, SQLITE_OK) << specs[idx].table << ": " << err;
        }
        sqlite3_close(seed_db);
    }

    // Mode (a): Unstamped raw connection without writer-generation function fails all 16 x (INSERT/UPDATE/DELETE).
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(raw_exec_rc(raw, "PRAGMA foreign_keys = ON;").first, SQLITE_OK);
        for (const auto& spec : specs) {
            for (const char* sql : {spec.extra_insert.c_str(), spec.update_sql, spec.delete_sql}) {
                const auto [rc, err] = raw_exec_rc(raw, sql);
                EXPECT_EQ(rc & 0xff, SQLITE_ERROR) << spec.table << " -> " << sql << " (" << err << ")";
            }
        }
        sqlite3_close(raw);
    }

    // Mode (b): Stale writer generation 0 aborts via O7 RAISE(ABORT) trigger on all 16 x (INSERT/UPDATE/DELETE).
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(raw_exec_rc(raw, "PRAGMA foreign_keys = ON;").first, SQLITE_OK);
        const std::string fn(program::detail::sqlite_v3::schema::kWriterGenerationFunctionName);
        ASSERT_EQ(sqlite3_create_function_v2(
                      raw, fn.c_str(), 0, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr,
                      [](sqlite3_context* ctx, int, sqlite3_value**) { sqlite3_result_int64(ctx, 0); },
                      nullptr, nullptr, nullptr),
                  SQLITE_OK);
        for (const auto& spec : specs) {
            for (const char* sql : {spec.extra_insert.c_str(), spec.update_sql, spec.delete_sql}) {
                const auto [rc, err] = raw_exec_rc(raw, sql);
                EXPECT_EQ(rc & 0xff, SQLITE_CONSTRAINT) << spec.table << " -> " << sql << " (" << err << ")";
                EXPECT_NE(err.find("database requires a newer NeoGraph binary"), std::string::npos)
                    << spec.table << " -> " << sql << " (" << err << ")";
            }
        }
        sqlite3_close(raw);
    }

    // Mode (c): Connection with registered writer generation succeeds on UPDATE & DELETE in topological order.
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(db.path.string().c_str(), &raw), SQLITE_OK);
        ASSERT_EQ(raw_exec_rc(raw, "PRAGMA foreign_keys = ON;").first, SQLITE_OK);
        neograph::mcp::detail::SqliteHarnessV3Access::register_writer_generation(raw);
        for (const auto& spec : specs) {
            const auto [urc, uerr] = raw_exec_rc(raw, spec.update_sql);
            EXPECT_EQ(urc, SQLITE_OK) << spec.table << ": " << uerr;
            const auto [drc, derr] = raw_exec_rc(raw, spec.delete_sql);
            EXPECT_EQ(drc, SQLITE_OK) << spec.table << ": " << derr;
        }
        sqlite3_close(raw);
    }
}

namespace {

// Transition-store wrapper that injects deterministic hooks on `load` / `load_run_lineage` while
// forwarding every other ProgramTransitionStore operation to the underlying store.
class TornLineageTransitionStore final : public neograph::program::SyncProgramTransitionStore {
public:
    NG_FORWARD_RELATION_BLOCKING(*inner_)

    explicit TornLineageTransitionStore(std::shared_ptr<neograph::program::ProgramTransitionStore> inner)
        : inner_(std::make_shared<neograph::program::BlockingProgramTransitionStore>(std::move(inner))) {}

    using OverrideLoadFn = std::function<std::optional<neograph::program::ProgramRunRecord>(
        std::string_view, std::string_view, const neograph::program::BlockingProgramTransitionStore&)>;
    using OnLoadFn = std::function<void(std::string_view, std::string_view,
                                          const std::optional<neograph::program::ProgramRunRecord>&)>;
    using OnLoadRunLineageFn = std::function<void(std::string_view, std::string_view)>;

    void set_override_load(OverrideLoadFn fn) {
        std::lock_guard lock(hook_mutex_);
        override_load_ = std::move(fn);
    }
    void set_on_load(OnLoadFn fn) {
        std::lock_guard lock(hook_mutex_);
        on_load_ = std::move(fn);
    }
    void set_on_load_run_lineage(OnLoadRunLineageFn fn) {
        std::lock_guard lock(hook_mutex_);
        on_load_run_lineage_ = std::move(fn);
    }
    void clear_hooks() {
        std::lock_guard lock(hook_mutex_);
        override_load_       = {};
        on_load_             = {};
        on_load_run_lineage_ = {};
    }

    std::optional<neograph::program::ProgramRunRecord> load_sync(std::string_view owner,
                                                                 std::string_view run_id) const override {
        OverrideLoadFn override_fn;
        OnLoadFn       on_load_fn;
        {
            std::lock_guard lock(hook_mutex_);
            override_fn = override_load_;
            on_load_fn  = on_load_;
        }
        auto out = override_fn ? override_fn(owner, run_id, *inner_) : inner_->load(owner, run_id);
        if (on_load_fn) on_load_fn(owner, run_id, out);
        return out;
    }
    std::optional<neograph::program::ProgramJournalRecord> latest_sync(std::string_view owner,
                                                                       std::string_view run_id) const override {
        return inner_->latest(owner, run_id);
    }
    std::optional<neograph::program::ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_run_publication_head(owner, run_id);
    }
    std::vector<neograph::program::ProgramEvent> load_events_sync(std::string_view owner,
                                                                  std::string_view run_id,
                                                                  std::uint64_t    after) const override {
        return inner_->load_events(owner, run_id, after);
    }
    std::vector<neograph::program::ProgramEffectOutboxEntry> load_effects_sync(
        std::string_view owner, std::string_view run_id, std::uint64_t after) const override {
        return inner_->load_effects(owner, run_id, after);
    }
    std::vector<neograph::program::ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run_id, std::uint64_t after) const override {
        return inner_->load_javascript_commands(owner, run_id, after);
    }
    std::optional<neograph::program::ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_command_publication_head(owner, run_id);
    }
    std::vector<neograph::program::ProgramContextPublication> load_context_publications_sync(
        std::string_view owner, std::string_view run_id, std::uint64_t after) const override {
        return inner_->load_context_publications(owner, run_id, after);
    }
    std::vector<neograph::HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_hook_outbox_entries(owner, run_id);
    }
    void verify_stored_history_sync(std::string_view owner, std::string_view run_id) const override {
        inner_->verify_stored_history(owner, run_id);
    }
    neograph::program::ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_effective_runtime_state(owner, run_id);
    }
    std::vector<neograph::program::ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_child_syntheses(owner, run_id);
    }
    std::optional<neograph::program::MigrationPlan> load_migration_plan_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_migration_plan(owner, run_id);
    }
    std::optional<neograph::program::ProgramRunLineage> load_lineage_sync(
        std::string_view owner, std::string_view lineage_id) const override {
        return inner_->load_lineage(owner, lineage_id);
    }
    std::optional<neograph::program::ProgramRunLineage> load_run_lineage_sync(
        std::string_view owner, std::string_view run_id) const override {
        OnLoadRunLineageFn hook;
        {
            std::lock_guard lock(hook_mutex_);
            hook = on_load_run_lineage_;
        }
        if (hook) hook(owner, run_id);
        return inner_->load_run_lineage(owner, run_id);
    }
    std::optional<neograph::program::ProgramRunLineage> load_lineage_head_sync(
        std::string_view owner, std::string_view lineage_id, std::string_view head_id) const override {
        return inner_->load_lineage_head(owner, lineage_id, head_id);
    }
    std::optional<neograph::program::ProgramRunGeneration> load_generation_sync(
        std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const override {
        return inner_->load_generation(owner, lineage_id, generation);
    }
    std::optional<neograph::program::ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const override {
        return inner_->load_generation_initial_publication(owner, lineage_id, generation);
    }
    std::optional<neograph::program::GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view source, std::string_view head) const override {
        return inner_->load_graph_migration_capsule(owner, source, head);
    }
    std::optional<neograph::program::ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_execution_lease(owner, run_id);
    }
    neograph::program::ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view head, std::uint64_t fence,
        neograph::program::ProgramTransitionPublication pub) override {
        return inner_->compare_publish(owner, head, fence, std::move(pub));
    }
    neograph::program::ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view head, std::uint64_t fence,
        neograph::program::ProgramTransitionPublication      pub,
        std::optional<neograph::program::ProgramExecutionLease> expected,
        std::optional<neograph::program::ProgramExecutionLease> next) override {
        return inner_->compare_publish_execution(
            owner, head, fence, std::move(pub), std::move(expected), std::move(next));
    }
    neograph::program::ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view head, std::uint64_t fence,
        neograph::program::ProgramTransitionPublication pub,
        const neograph::program::ProgramGraphSafePointEvidence& ev,
        const neograph::program::GraphMigrationCapsule&         cap,
        const neograph::program::ProgramExecutionLease&         lease) override {
        return inner_->compare_publish_graph_safe_point(
            owner, head, fence, std::move(pub), ev, cap, lease);
    }
    neograph::program::ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t fence) override {
        return inner_->compare_publish_takeover(owner, run_id, head, fence);
    }
    neograph::program::ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner, std::string_view run_id, std::string_view head, std::uint64_t fence,
        neograph::program::ProgramExecutionLease lease) override {
        return inner_->compare_publish_takeover_execution(
            owner, run_id, head, fence, std::move(lease));
    }

private:
    std::shared_ptr<neograph::program::BlockingProgramTransitionStore> inner_;
    mutable std::mutex                                                 hook_mutex_;
    OverrideLoadFn                                                     override_load_;
    OnLoadFn                                                           on_load_;
    OnLoadRunLineageFn                                                 on_load_run_lineage_;
};

struct TornHookClearGuard {
    std::shared_ptr<TornLineageTransitionStore> store;
    ~TornHookClearGuard() {
        if (store) store->clear_hooks();
    }
};

struct TornHarnessBundle {
    neograph::mcp::HarnessServiceConfig    config;
    neograph::mcp::HarnessServiceResources resources;
};

TornHarnessBundle make_torn_harness_bundle(
    const std::filesystem::path&             db_path,
    neograph::mcp::HarnessWorkerExecutor     executor,
    std::shared_ptr<TornLineageTransitionStore>* out_wrapper = nullptr) {
    neograph::mcp::HarnessProgramHostConfig host;
    host.worker_executor             = std::move(executor);
    host.compiler_build_id           = "harness-store-torn-v1";
    host.provider_binding_identity   = digest('c');
    host.provider_host_configuration = json::object();
    host.snapshots.owner_scope       = "harness-store-torn-test";
    const neograph::program::ExecutableIdentity provider{
        neograph::program::ExecutableKind::Provider, "harness.provider", "1.0.0", digest('d')};
    host.snapshots.registry.provider = neograph::mcp::HarnessProviderRegistration{
        {provider, neograph::program::EffectMode::Brokered, "test-provider", {}, {}, {}},
        {json{{"type", "object"}}, json{{"type", "object"}}}};
    host.snapshots.allowed_module_digests = {digest('a'), digest('b'), provider.implementation_digest};
    host.snapshots.budget_ceiling         = {10000, 1000000, 100000, 32, 1000, 100, 100, 8, 100};
    host.checkpoints                      = std::make_shared<neograph::graph::InMemoryCheckpointStore>();
    host.state_store                      = std::make_shared<neograph::graph::InMemoryStore>();

    neograph::mcp::HarnessServiceConfig config;
    config.record_store = std::make_shared<neograph::mcp::SqliteHarnessRecordStore>(db_path.string());
    config.translation_defaults.provider          = provider;
    config.translation_defaults.read_only_effects = {};
    auto resources = neograph::mcp::make_harness_program_service_resources(std::move(host));
    if (out_wrapper != nullptr) {
        const auto base_runtime          = resources.make_program_runtime;
        resources.make_program_runtime   = [base_runtime, out_wrapper](
                                               std::shared_ptr<ProgramCatalog>         catalog,
                                               std::shared_ptr<ProgramTransitionStore> transitions) {
            auto wrapped = std::make_shared<TornLineageTransitionStore>(std::move(transitions));
            *out_wrapper = wrapped;
            return base_runtime(std::move(catalog), std::move(wrapped));
        };
    }
    return {std::move(config), std::move(resources)};
}

json torn_harness_request() {
    return {
        {"task", {{"objective", "Torn lineage test"}, {"acceptance", json::array({"structured"})}}},
        {"harness", {{"mode", "preset"}, {"preset", "fanout_judge"}}},
        {"workers",
         json::array({{{"id", "reviewer"},
                       {"instructions", "Return structured findings"},
                       {"tools", json::array()},
                       {"output_schema",
                        {{"type", "object"},
                         {"required", json::array({"status", "findings"})},
                         {"properties",
                          {{"status", {{"type", "string"}}}, {"findings", {{"type", "array"}}}}},
                         {"additionalProperties", false}}}}})},
        {"tool_catalog", json::array()},
        {"budgets",
         {{"max_steps", 30},
          {"timeout_seconds", 5},
          {"max_parallel_workers", 1},
          {"max_program_operations", 20},
          {"max_worker_retries", 0}}},
    };
}

json await_harness_terminal(neograph::mcp::HarnessService& service, const std::string& run_id) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (true) {
        auto value = service.get(run_id);
        if (value.at("status") != "running" && value.at("status") != "queued") return value;
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error("Harness run timed out: " + value.dump());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

}  // namespace

TEST(HarnessProgramStoreTest, ResumeRetriesTornLineageSnapshotAndReportsResumeState) {
    TempDb           db;
    std::atomic<int> resume_dispatches{0};
    const auto       executor = [&](const neograph::mcp::HarnessWorkerCall& call,
                              const std::shared_ptr<neograph::graph::CancelToken>&) {
        if (!call.resume_value) {
            return neograph::mcp::HarnessWorkerResponse::input_required(
                {{"call_id", "torn-1"},
                 {"result_schema", {{"type", "object"}}},
                 {"payload", {{"question", "approve?"}}}});
        }
        ++resume_dispatches;
        return neograph::mcp::HarnessWorkerResponse::success(
            {{"status", "ok"}, {"findings", json::array({"winner"})}});
    };

    std::shared_ptr<TornLineageTransitionStore> torn_store;
    auto                                        first_bundle  = make_torn_harness_bundle(db.path, executor);
    auto                                        second_bundle = make_torn_harness_bundle(db.path, executor, &torn_store);
    {
        auto injected        = std::make_shared<std::atomic<bool>>(false);
        auto torn_injections = std::make_shared<std::atomic<int>>(0);
        auto lineage_reads   = std::make_shared<std::atomic<int>>(0);
        neograph::mcp::HarnessService first(first_bundle.config, nullptr, first_bundle.resources);
        neograph::mcp::HarnessService second(second_bundle.config, nullptr, second_bundle.resources);

        const auto started = first.start({{"request", torn_harness_request()}});
        const auto run_id  = started.at("run_id").get<std::string>();
        ASSERT_EQ(await_harness_terminal(first, run_id).at("status"), "input_required");
        ASSERT_EQ(second.get(run_id).at("status"), "input_required");
        ASSERT_NE(torn_store, nullptr);
        TornHookClearGuard clear_guard{torn_store};

        torn_store->set_on_load_run_lineage(
            [&first, run_id, injected, torn_injections, lineage_reads](std::string_view, std::string_view) {
                lineage_reads->fetch_add(1);
                if (!injected->exchange(true)) {
                    torn_injections->fetch_add(1);
                    const auto win = first.resume({{"run_id", run_id},
                                                   {"call_id", "torn-1"},
                                                   {"result", {{"approved", true}}}});
                    ASSERT_TRUE(win.at("accepted").get<bool>());
                }
            });

        try {
            (void)second.resume({{"run_id", run_id},
                                 {"call_id", "torn-1"},
                                 {"result", {{"approved", false}}}});
            FAIL() << "Expected P_RESUME_STATE on losing resume";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_RESUME_STATE") << error.diagnostic().message;
        }
        EXPECT_EQ(torn_injections->load(), 1);
        EXPECT_GE(lineage_reads->load(), 2);
        EXPECT_EQ(await_harness_terminal(first, run_id).at("status"), "completed");
        EXPECT_EQ(resume_dispatches.load(), 1);
    }
    second_bundle.config.record_store.reset();
    first_bundle.config.record_store.reset();
}

TEST(HarnessProgramStoreTest, ResumeRetriesTornLineageSnapshotAndReconnectsDuplicate) {
    TempDb           db;
    std::atomic<int> resume_dispatches{0};
    const auto       executor = [&](const neograph::mcp::HarnessWorkerCall& call,
                              const std::shared_ptr<neograph::graph::CancelToken>&) {
        if (!call.resume_value) {
            return neograph::mcp::HarnessWorkerResponse::input_required(
                {{"call_id", "torn-dup-1"},
                 {"result_schema", {{"type", "object"}}},
                 {"payload", {{"question", "approve?"}}}});
        }
        ++resume_dispatches;
        return neograph::mcp::HarnessWorkerResponse::success(
            {{"status", "ok"}, {"findings", json::array({"winner"})}});
    };

    std::shared_ptr<TornLineageTransitionStore> torn_store;
    auto                                        first_bundle  = make_torn_harness_bundle(db.path, executor);
    auto                                        second_bundle = make_torn_harness_bundle(db.path, executor, &torn_store);
    {
        auto injected        = std::make_shared<std::atomic<bool>>(false);
        auto torn_injections = std::make_shared<std::atomic<int>>(0);
        auto lineage_reads   = std::make_shared<std::atomic<int>>(0);
        neograph::mcp::HarnessService first(first_bundle.config, nullptr, first_bundle.resources);
        neograph::mcp::HarnessService second(second_bundle.config, nullptr, second_bundle.resources);

        const auto started = first.start({{"request", torn_harness_request()}});
        const auto run_id  = started.at("run_id").get<std::string>();
        ASSERT_EQ(await_harness_terminal(first, run_id).at("status"), "input_required");
        ASSERT_EQ(second.get(run_id).at("status"), "input_required");
        ASSERT_NE(torn_store, nullptr);
        TornHookClearGuard clear_guard{torn_store};

        torn_store->set_on_load_run_lineage(
            [&first, run_id, injected, torn_injections, lineage_reads](std::string_view, std::string_view) {
                lineage_reads->fetch_add(1);
                if (!injected->exchange(true)) {
                    torn_injections->fetch_add(1);
                    const auto win = first.resume({{"run_id", run_id},
                                                   {"call_id", "torn-dup-1"},
                                                   {"result", {{"approved", true}}}});
                    ASSERT_TRUE(win.at("accepted").get<bool>());
                }
            });

        const auto dup = second.resume({{"run_id", run_id},
                                        {"call_id", "torn-dup-1"},
                                        {"result", {{"approved", true}}}});
        EXPECT_TRUE(dup.at("accepted").get<bool>());
        EXPECT_EQ(torn_injections->load(), 1);
        EXPECT_GE(lineage_reads->load(), 2);
        EXPECT_EQ(await_harness_terminal(first, run_id).at("status"), "completed");
        EXPECT_EQ(resume_dispatches.load(), 1);
    }
    second_bundle.config.record_store.reset();
    first_bundle.config.record_store.reset();
}

TEST(HarnessProgramStoreTest, ResumeAndReconcileExhaustedTornLineageSnapshotsMapToConflict) {
    TempDb           db;
    std::atomic<int> worker_turn{0};
    const auto       executor = [&](const neograph::mcp::HarnessWorkerCall&,
                              const std::shared_ptr<neograph::graph::CancelToken>&) {
        const int turn = worker_turn.fetch_add(1);
        if (turn < 2) {
            return neograph::mcp::HarnessWorkerResponse::input_required(
                {{"call_id", "step-" + std::to_string(turn)},
                 {"result_schema", {{"type", "object"}}},
                 {"payload", {{"step", turn}}}});
        }
        if (turn == 2) {
            return neograph::mcp::HarnessWorkerResponse::awaiting_tool_results(
                {{"call_id", "tool-final"},
                 {"result_schema", {{"type", "object"}}},
                 {"effect",
                  {{"effect_id", "effect-final"},
                   {"idempotency", "unsupported"},
                   {"tool_calls", json::array({{{"name", "lookup"}, {"arguments", {{"q", "x"}}}}})}}}});
        }
        return neograph::mcp::HarnessWorkerResponse::success(
            {{"status", "ok"}, {"findings", json::array({"settled"})}});
    };

    std::shared_ptr<TornLineageTransitionStore> first_store;
    std::shared_ptr<TornLineageTransitionStore> second_store;
    auto                                        first_bundle =
        make_torn_harness_bundle(db.path, executor, &first_store);
    auto second_bundle = make_torn_harness_bundle(db.path, executor, &second_store);
    {
        auto older_snapshots = std::make_shared<std::vector<ProgramRunRecord>>();
        auto load_index      = std::make_shared<std::atomic<std::size_t>>(0);
        neograph::mcp::HarnessService first(first_bundle.config, nullptr, first_bundle.resources);
        neograph::mcp::HarnessService second(second_bundle.config, nullptr, second_bundle.resources);

        const auto started = first.start({{"request", torn_harness_request()}});
        const auto run_id  = started.at("run_id").get<std::string>();
        ASSERT_NE(first_store, nullptr);

        const auto capture_snapshot = [&](std::string_view owner) {
            const auto rec = first_store->load_sync(owner, run_id);
            ASSERT_TRUE(rec.has_value());
            if (older_snapshots->empty() ||
                older_snapshots->back().id() != rec->id() ||
                older_snapshots->back().journal_head() != rec->journal_head()) {
                older_snapshots->push_back(*rec);
            }
        };

        const auto owner = first_bundle.resources.owner_scope;
        for (int i = 0; i < 2; ++i) {
            ASSERT_EQ(await_harness_terminal(first, run_id).at("status"), "input_required");
            capture_snapshot(owner);
            const auto res = first.resume({{"run_id", run_id},
                                           {"call_id", "step-" + std::to_string(i)},
                                           {"result", {{"ok", true}}}});
            ASSERT_TRUE(res.at("accepted").get<bool>());
        }
        ASSERT_EQ(await_harness_terminal(first, run_id).at("status"), "awaiting_tool_results");
        const auto head_snapshot = first_store->load_sync(owner, run_id);
        ASSERT_TRUE(head_snapshot.has_value());
        ASSERT_EQ(older_snapshots->size(), 2U);
        EXPECT_TRUE((*older_snapshots)[0].id() != (*older_snapshots)[1].id() ||
                    (*older_snapshots)[0].journal_head() != (*older_snapshots)[1].journal_head());
        for (const auto& older : *older_snapshots) {
            EXPECT_TRUE(older.id() != head_snapshot->id() ||
                        older.journal_head() != head_snapshot->journal_head());
        }

        // Hydrate `second` at the real current head before arming alternating older historical reads.
        ASSERT_EQ(second.get(run_id).at("status"), "awaiting_tool_results");
        ASSERT_NE(second_store, nullptr);
        TornHookClearGuard clear_guard{second_store};

        second_store->set_override_load(
            [older_snapshots, load_index](std::string_view, std::string_view,
                                          const BlockingProgramTransitionStore&) {
                const auto idx = load_index->fetch_add(1) % older_snapshots->size();
                return std::optional<ProgramRunRecord>((*older_snapshots)[idx]);
            });

        try {
            (void)second.resume({{"run_id", run_id},
                                 {"call_id", "tool-final"},
                                 {"result", {{"tool_results", json::array()}}}});
            FAIL() << "Expected P_RESUME_CONFLICT after exhausting torn snapshot retries";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_RESUME_CONFLICT") << error.diagnostic().message;
        }
        EXPECT_GE(load_index->load(), 6U);

        load_index->store(0);
        try {
            (void)second.resume({{"run_id", run_id},
                                 {"call_id", "tool-final"},
                                 {"resolution", "completed"},
                                 {"result", {{"tool_results", json::array()}}}});
            FAIL() << "Expected P_RECONCILE_CONFLICT after exhausting torn snapshot retries";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_RECONCILE_CONFLICT") << error.diagnostic().message;
        }
        EXPECT_GE(load_index->load(), 6U);

        // Also confirm a single-retry torn reconcile maps to a normal refusal instead of P_RUN_GENERATION_STALE.
        second_store->set_override_load(nullptr);
        const auto mark_unknown = first.resume({{"run_id", run_id},
                                                {"call_id", "tool-final"},
                                                {"resolution", "unknown"}});
        ASSERT_TRUE(mark_unknown.at("accepted").get<bool>());
        ASSERT_EQ(await_harness_terminal(first, run_id).at("status"), "ambiguous_effect");
        auto reconcile_injected      = std::make_shared<std::atomic<bool>>(false);
        auto reconcile_win_accepted  = std::make_shared<std::atomic<bool>>(false);
        auto reconcile_injections    = std::make_shared<std::atomic<int>>(0);
        auto reconcile_lineage_reads = std::make_shared<std::atomic<int>>(0);
        second_store->set_on_load_run_lineage(
            [&first, run_id, reconcile_injected, reconcile_win_accepted, reconcile_injections,
             reconcile_lineage_reads](std::string_view, std::string_view) {
                reconcile_lineage_reads->fetch_add(1);
                if (!reconcile_injected->exchange(true)) {
                    reconcile_injections->fetch_add(1);
                    const auto win = first.resume({{"run_id", run_id},
                                                   {"call_id", "tool-final"},
                                                   {"resolution", "completed"},
                                                   {"result", {{"tool_results", json::array()}}}});
                    reconcile_win_accepted->store(win.at("accepted").get<bool>());
                }
            });
        try {
            (void)second.resume({{"run_id", run_id},
                                 {"call_id", "tool-final"},
                                 {"resolution", "failed"}});
            FAIL() << "Expected reconciliation refusal after winning reconcile";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_NE(error.diagnostic().code, "P_RUN_GENERATION_STALE")
                << error.diagnostic().message;
        }
        EXPECT_TRUE(reconcile_win_accepted->load());
        EXPECT_EQ(reconcile_injections->load(), 1);
        EXPECT_GE(reconcile_lineage_reads->load(), 2);
        EXPECT_EQ(await_harness_terminal(first, run_id).at("status"), "completed");
    }
    second_bundle.config.record_store.reset();
    first_bundle.config.record_store.reset();
}

TEST(HarnessProgramStoreTest, ResumeAndReconcilePreserveStaleGenerationAfterReplacement) {
    Fixture source_fixture;
    Fixture target_fixture;
    const json handoff{{"cursor", 7}, {"state", "ready"}};
    const json input{{"handoff", handoff}, {"previous_run_id", "lineage-source"}};
    target_fixture.bundle_value  = bundle(target_fixture.registry_value, 'a', 'b');
    target_fixture.version_value = ProgramVersion(ProgramVersionData(
        target_fixture.bundle_value.id(), target_fixture.profile_value, target_fixture.policy_value,
        {}, target_fixture.policy_value.owner_scope(),
        CoreMaterializationReceipt{"persist-compiler/v1",
                                   target_fixture.registry_value.fingerprint(),
                                   target_fixture.bundle_value.core_plan_identities(),
                                   {}}));
    target_fixture.artifact = HarnessProgramArtifactRecord::create(
        "artifact-two", target_fixture.policy_value.owner_scope(), target_fixture.bundle_value,
        target_fixture.version_value, HarnessInvocationTemplate{input, budget()},
        json{{"status", "queued"}});

    auto       transitions = std::make_shared<InMemoryProgramTransitionStore>();
    const auto owner       = source_fixture.policy_value.owner_scope();
    auto       source      = initial_lineage_publication(source_fixture, "lineage-source");
    source.commands        = replacement_checkpoint_entries(source_fixture, handoff);
    ASSERT_EQ(transitions->compare_publish_sync(owner, {}, 1, source),
              ProgramTransitionPublishResult::Published);

    const auto successor_budget =
        program_replacement_remaining_budget(source.run_record, *source.run_lineage, 40);
    auto target = initial_publication(target_fixture, "lineage-successor", successor_budget, 40);
    attach_replacement_successor(target, *source.run_lineage, *source.run_generation,
                                 source.run_record, source.commands.back());
    ASSERT_EQ(transitions->compare_publish_sync(owner, {}, 1, target),
              ProgramTransitionPublishResult::Published);

    auto          programs = std::make_shared<InMemoryProgramStore>();
    CatalogConfig cat_cfg{programs, source_fixture.registry_value,
                          std::make_shared<EngineGenerationCache>(), "persist-compiler/v1", {}, 1};
    RuntimeConfig rt_cfg;
    rt_cfg.catalog           = std::make_shared<ProgramCatalog>(std::move(cat_cfg));
    rt_cfg.checkpoints       = std::make_shared<graph::InMemoryCheckpointStore>();
    rt_cfg.state_store       = std::make_shared<graph::InMemoryStore>();
    rt_cfg.transitions       = transitions;
    rt_cfg.scheduler_threads = 1;
    ProgramRuntime runtime(std::move(rt_cfg));

    ProgramResume resume_req;
    resume_req.pending_id = "effect-call";
    resume_req.value      = json{{"ok", true}};
    try {
        (void)runtime.resume(owner, "lineage-source", std::move(resume_req));
        FAIL() << "Expected P_RUN_GENERATION_STALE on replaced generation resume";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_RUN_GENERATION_STALE") << error.diagnostic().message;
    }

    ProgramEffectResolution resolve_req;
    resolve_req.pending_id = "effect-call";
    resolve_req.resolution = ProgramEffectReconciliation::Completed;
    resolve_req.result     = json{{"ok", true}};
    try {
        (void)runtime.reconcile(owner, "lineage-source", std::move(resolve_req));
        FAIL() << "Expected P_RUN_GENERATION_STALE on replaced generation reconcile";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_RUN_GENERATION_STALE") << error.diagnostic().message;
    }
}

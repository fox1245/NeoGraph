#pragma once

#include <neograph/hook_outbox.h>
#include <neograph/program/admission.h>
#include <neograph/program/catalog.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/command.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/compiler.h>
#include <neograph/program/event.h>
#include <neograph/program/fork.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/invocation.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/migration.h>
#include <neograph/program/pending.h>
#include <neograph/program/replacement.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>
#include <neograph/program/synthesis.h>
#include <neograph/program/transition_store.h>
#include <neograph/program/version.h>
#include <neograph/runtime_context.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::v3_reencode_test {

inline std::string digest(char c) {
    return "sha256:" + std::string(64, c);
}

inline RunBudget make_budget(std::uint64_t dynamic_compiles = 0, std::uint32_t child_depth = 0,
                             std::uint64_t total_children = 0) {
    return {10000, 1000, 1000, 2, 100, 100, dynamic_compiles, child_depth, total_children};
}

inline CoreCheckpointIdentity make_checkpoint(std::string_view run_id, std::string_view cp_id = "cp-1",
                                              std::uint32_t schema_version = 1) {
    return {"main", digest('4'), program_root_core_thread_id(run_id, digest('4')), std::string(cp_id), schema_version};
}

inline ProgramPendingInput make_awaiting_input(std::string_view call_id = "await-call-1") {
    ProgramPendingInputData data;
    data.operation_id         = "root";
    data.call_id              = std::string(call_id);
    data.kind                 = ProgramPendingInputKind::Input;
    data.result_schema        = {{"type", "object"}};
    data.payload              = {{"question", "continue"}};
    data.expires_at_unix_ms   = 50000;
    data.core_node            = "main";
    data.core_interrupt_value = {{"await", 1}};
    data.state                = ProgramPendingState::Awaiting;
    return ProgramPendingInput(std::move(data));
}

inline ProgramRunRecordData copy_run_data(const ProgramRunRecord& run) {
    ProgramRunRecordData data;
    data.owner_scope = run.owner_scope();
    data.run_id      = run.run_id();
    if (run.logical_run_id() != run.run_id()) data.logical_run_id = run.logical_run_id();
    data.program_version_id               = run.program_version_id();
    data.bundle_id                        = run.bundle_id();
    data.binding_fingerprint              = run.binding_fingerprint();
    data.invocation                       = run.invocation();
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

inline ProgramEvent make_event(std::string_view run_id, std::uint64_t sequence, ProgramEventKind kind,
                               ProgramEventPayload payload, std::int64_t ts = 10,
                               std::string_view version_id = {}, std::string_view bundle_id = {},
                               std::uint64_t attempt = 1) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = ts;
    value.run_id             = std::string(run_id);
    value.program_version_id = version_id.empty() ? digest('1') : std::string(version_id);
    value.bundle_id          = bundle_id.empty() ? digest('2') : std::string(bundle_id);
    value.operation_id       = "root";
    value.core_generation_id = digest('4');
    value.core_run_id        = program_root_core_thread_id(value.run_id, digest('4'));
    value.trace_id           = "trace-" + std::string(run_id);
    value.kind               = kind;
    value.payload            = std::move(payload);
    value.attempt            = attempt;
    return ProgramEvent::create(std::move(value));
}

inline ProgramPendingEffect make_pending_effect(std::string_view call_id, std::string_view effect_id, std::uint64_t tag) {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = std::string(call_id);
    data.effect_id            = std::string(effect_id);
    data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    data.payload              = {{"tag", tag}};
    data.expires_at_unix_ms   = 50000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "main";
    data.core_interrupt_value = {{"tag", tag}};
    return ProgramPendingEffect(std::move(data));
}

inline ProgramPendingEffect consume_pending_effect(const ProgramPendingEffect& pending, std::uint64_t tag,
                                                   std::int64_t consumed_at) {
    const auto res = pending.submit(pending.call_id(), pending.effect_id(), json{{"ok", tag}}, consumed_at);
    if (res.disposition != ProgramPendingDisposition::Applied) {
        throw std::runtime_error("failed to submit test effect");
    }
    return res.value;
}

inline ProgramJavaScriptCommandJournalEntry make_command(std::uint64_t seq, std::uint64_t ordinal,
                                                         std::string_view bundle_id, bool completed,
                                                         bool replacement_checkpoint = false,
                                                         json handoff                = json::object()) {
    JavaScriptCommand cmd = replacement_checkpoint
                                ? JavaScriptCommand::checkpoint("replacement:cp", handoff)
                                : JavaScriptCommand::call_core("journal:test", "main", json{{"ord", ordinal}});
    std::optional<json> result;
    if (completed) {
        if (replacement_checkpoint) {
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
        } else {
            result = json{{"status", "completed"}, {"ord", ordinal}};
        }
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        seq, std::string(bundle_id), ordinal, std::move(cmd), digest('8'), std::move(result)});
}

inline ProgramContextPublication make_context(std::string_view run_id, std::uint64_t seq,
                                              std::optional<std::string> predecessor, std::string_view tag) {
    auto art = ContextArtifact::create(ContextArtifactData{
        ContextArtifactKind::DerivedContext, "producer-" + std::string(tag), digest('a'), "feed-main", seq, seq + 1,
        "text/plain", ContextPlacement::BeforeHistory, static_cast<std::int32_t>(seq), false,
        json{{"tag", tag}, {"seq", seq}}});
    std::vector<ContextArtifact> arts{art};
    ContextEpochData             ep;
    ep.run_id               = std::string(run_id);
    ep.sequence             = seq;
    ep.predecessor_id       = std::move(predecessor);
    ep.feed_id              = "feed-main";
    ep.raw_from_sequence    = seq;
    ep.raw_through_sequence = seq + 1;
    ep.raw_window_digest    = digest('9');
    ep.artifact_ids         = {art.id()};
    auto epoch              = ContextEpoch::create(std::move(ep));
    ContextAssemblyReceiptData rec{epoch.id(), digest('b'), digest('c'), epoch.artifact_ids(), {}, seq, seq + 1, 10, 5};
    auto                       receipt = ContextAssemblyReceipt::create(std::move(rec), epoch, arts);
    return {std::move(epoch), std::move(arts), std::move(receipt)};
}

inline ProgramContextPublication clone_context_for_run(const ProgramContextPublication& src, std::string_view run_id) {
    ContextEpochData ep{std::string(run_id),
                        1,
                        std::nullopt,
                        src.epoch.feed_id(),
                        src.epoch.raw_from_sequence(),
                        src.epoch.raw_through_sequence(),
                        src.epoch.raw_window_digest(),
                        src.epoch.artifact_ids(),
                        src.epoch.guarantee_profile()};
    ep.ordered_artifact_ids = src.epoch.ordered_artifact_ids();
    ep.assembly_layout      = src.epoch.assembly_layout();
    auto epoch              = ContextEpoch::create(std::move(ep));
    ContextAssemblyReceiptData rec{epoch.id(),
                                   src.assembly_receipt.normalized_request_digest(),
                                   src.assembly_receipt.message_window_digest(),
                                   src.assembly_receipt.artifact_ids(),
                                   src.assembly_receipt.required_skill_artifact_ids(),
                                   src.assembly_receipt.raw_from_sequence(),
                                   src.assembly_receipt.raw_through_sequence(),
                                   src.assembly_receipt.estimated_input_tokens(),
                                   src.assembly_receipt.mandatory_input_tokens()};
    rec.assembled_artifact_ids = src.assembly_receipt.assembled_artifact_ids();
    rec.artifact_classes       = src.assembly_receipt.artifact_classes();
    rec.class_sources          = src.assembly_receipt.class_sources();
    rec.class_rule_version     = src.assembly_receipt.class_rule_version();
    rec.encoder_family         = src.assembly_receipt.encoder_family();
    rec.stable_boundary        = src.assembly_receipt.stable_boundary();
    rec.prefix_boundary        = src.assembly_receipt.prefix_boundary();
    rec.prefix_digest          = src.assembly_receipt.prefix_digest();
    rec.tools_digest           = src.assembly_receipt.tools_digest();
    auto arts                  = src.artifacts;
    auto receipt               = ContextAssemblyReceipt::create(std::move(rec), epoch, arts);
    return {std::move(epoch), std::move(arts), std::move(receipt)};
}

// Builds valid hook outbox states respecting valid_hook_head_update:
// Pending (attempt=0, fence=0) -> Dispatched (attempt=1, fence=1) -> Succeeded (attempt=1, fence=1).
inline HookOutboxEntry make_hook_pending(std::string_view owner, std::string_view run_id, char hex_def) {
    auto ev = RuntimeEvent::create(
        {{}, 1, HookPhase::BeforeTerminalPublication, "program_terminal", std::string(owner), std::string(run_id),
         json::object()});
    auto inv = HookInvocation::create(
        {{}, digest(hex_def), ev.id(), "audit-" + std::string(1, hex_def), HookPhase::BeforeTerminalPublication,
         HookDelivery::BlockingMandatory, HookFailureMode::FailClosed, HookIdempotency::NonIdempotent,
         ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    return HookOutboxEntry::create(
        {inv, ev, HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(2000000))});
}

inline HookOutboxEntry make_hook_dispatched(const HookOutboxEntry& previous) {
    auto data             = previous.data();
    data.state            = HookExecutionState::Dispatched;
    data.attempt_count    = data.attempt_count + 1;
    data.fencing_token    = data.fencing_token + 1;
    data.lease_expires_at = std::chrono::system_clock::time_point(std::chrono::milliseconds(1500000));
    data.receipt.reset();
    return HookOutboxEntry::create(std::move(data));
}

inline HookOutboxEntry make_hook_succeeded(const HookOutboxEntry& dispatched) {
    auto data             = dispatched.data();
    data.state            = HookExecutionState::Succeeded;
    data.lease_expires_at = {};
    data.receipt          = HookExecutionReceipt::create(
        {data.invocation.id(), data.attempt_count, HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    return HookOutboxEntry::create(std::move(data));
}

inline ProgramVersion make_synthesis_version(std::string_view owner, const RunBudget& ceiling) {
    const RegistrySnapshot registry = RegistrySnapshotBuilder{}.build();
    AdmissionProfileBuilder adm;
    adm.id("adm-reenc")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    const BudgetLimits limits{ceiling.wall_time_ms,
                              ceiling.model_tokens,
                              ceiling.monetary_microunits,
                              ceiling.max_concurrency,
                              ceiling.max_program_operations,
                              ceiling.max_core_steps,
                              static_cast<std::uint32_t>(ceiling.max_dynamic_compiles),
                              ceiling.max_child_depth,
                              ceiling.max_total_children};
    PolicySnapshotBuilder pol;
    pol.id("pol-reenc")
        .semantic_version("1.0.0")
        .owner_scope(std::string(owner))
        .admission_profile(std::move(adm).build())
        .budget_ceiling(limits);
    AdmissionProfileBuilder adm2;
    adm2.id("adm-reenc")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    return ProgramVersion(ProgramVersionData(
        digest('2'), std::move(adm2).build(), std::move(pol).build(), {}, std::string(owner),
        CoreMaterializationReceipt{"compiler:test", registry.fingerprint(), {CorePlanIdentity{"main", digest('4')}}}));
}

inline ProgramTransitionPublication make_start(std::string_view owner, std::string_view run_id,
                                               RunBudget budget, std::int64_t ts = 10,
                                               std::string_view version_id = {}, std::string_view bundle_id = {},
                                               bool with_migration_plan = false,
                                               std::string_view parent_run_id = {}, std::uint32_t child_depth = 0) {
    const std::string ver = version_id.empty() ? digest('1') : std::string(version_id);
    const std::string bun = bundle_id.empty() ? digest('2') : std::string(bundle_id);
    auto journal = ProgramJournalRecord::create(
        {{}, std::string(run_id), ver, bun, 1, {"root", ContinuationState::Running, 1}, budget, {}, std::nullopt, ts});
    RunInvocation inv;
    inv.owner_scope        = std::string(owner);
    inv.agent_id           = "agent-" + std::string(run_id);
    inv.program_version_id = ver;
    inv.run_id             = std::string(run_id);
    inv.parent_run_id      = std::string(parent_run_id);
    inv.budget             = budget;
    inv.input              = {{"run", run_id}};
    inv.message_sequence   = 1;
    inv.idempotency_key    = "idem-" + std::string(run_id);
    inv.correlation_id     = "trace-" + std::string(run_id);

    ProgramRunRecordData rdata;
    rdata.owner_scope         = std::string(owner);
    rdata.run_id              = std::string(run_id);
    rdata.program_version_id  = ver;
    rdata.bundle_id           = bun;
    rdata.binding_fingerprint = digest('3');
    rdata.invocation          = std::move(inv);
    rdata.child_depth         = child_depth;
    rdata.continuation        = journal.continuation;
    rdata.remaining_budget    = journal.remaining_budget;
    rdata.journal_head        = journal.id;
    rdata.event_sequence      = 1;
    rdata.created_at_ms       = ts;
    rdata.updated_at_ms       = ts;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(rdata)),
        journal,
        {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{budget}, ts, ver, bun)},
        {}};
    if (with_migration_plan) {
        pub.migration_plan = MigrationPlan::create(MigrationPlanData{
            ver, ver, std::string(owner), MigrationCompatibility::ForkCompatible, {}, {}, {}});
    }
    return pub;
}

inline void attach_initial_lineage(ProgramTransitionPublication& pub) {
    const auto& run        = pub.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto gen = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, gen.id(), run.id(), run.journal_head(),
        pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    pub.run_generation = std::move(gen);
}

inline void attach_same_gen_lineage(ProgramTransitionPublication& pub, const ProgramRunLineage& prev,
                                    RunBudget committed_desc = {}) {
    if (committed_desc == RunBudget{}) committed_desc = prev.committed_descendant_budget();
    pub.run_generation.reset();
    pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        prev.owner_scope(), prev.lineage_id(), prev.root_run_id(), prev.active_generation(),
        prev.active_generation_id(), pub.run_record.id(), pub.run_record.journal_head(),
        pub.journal_record.remaining_budget, pub.journal_record.inflight_reservation, prev.id(),
        prev.created_at_ms(), pub.run_record.updated_at_ms(), committed_desc});
}

inline ProgramTransitionPublication make_terminal_next(const ProgramTransitionPublication& prev,
                                                       std::int64_t ts = 40,
                                                       ContinuationState state = ContinuationState::Completed,
                                                       bool carry_lineage = true,
                                                       bool with_provider_budget_authority = false) {
    const auto&         old         = prev.run_record;
    const auto          cp          = make_checkpoint(old.run_id(), "cp-end");
    const std::uint64_t next_ev_seq = old.event_sequence() + 1;
    const std::uint64_t attempt     = old.continuation().attempt;
    auto journal = ProgramJournalRecord::create(
        {prev.journal_record.id, old.run_id(), old.program_version_id(), old.bundle_id(),
         prev.journal_record.sequence + 1, {"root", state, attempt}, old.remaining_budget(), {}, cp, ts});

    ProgramResultData res;
    res.status             = (state == ContinuationState::Cancelled) ? ProgramTerminalStatus::Cancelled
                                                                     : ProgramTerminalStatus::Completed;
    res.run_id             = old.run_id();
    res.program_version_id = old.program_version_id();
    res.bundle_id          = old.bundle_id();
    res.attempt            = attempt;
    res.output             = json{{"done", old.run_id()}};
    res.remaining_budget   = old.remaining_budget();
    res.checkpoint         = cp;
    if (with_provider_budget_authority) {
        res.provider_budget_authority = neograph::UsageAccumulator::AuthoritySnapshot{};
    }
    if (state == ContinuationState::Cancelled) {
        res.failure = ProgramFailure{"P_CANCELLED", "cancelled", "root", "main", 1, json::object()};
    }

    auto data              = copy_run_data(old);
    data.continuation      = journal.continuation;
    data.remaining_budget  = journal.remaining_budget;
    data.exact_checkpoint  = cp;
    data.terminal_result   = ProgramResult::create(std::move(res));
    data.journal_head      = journal.id;
    data.event_sequence    = next_ev_seq;
    data.updated_at_ms     = ts;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(data)),
        std::move(journal),
        {make_event(old.run_id(), next_ev_seq, ProgramEventKind::Terminal,
                    ProgramTerminalEvent{state == ContinuationState::Cancelled ? ProgramTerminalStatus::Cancelled
                                                                               : ProgramTerminalStatus::Completed},
                    ts, old.program_version_id(), old.bundle_id(), attempt)},
        {}};
    if (carry_lineage && prev.run_lineage) {
        attach_same_gen_lineage(pub, *prev.run_lineage);
    }
    return pub;
}

inline void publish_checked(SyncProgramTransitionStore& store, std::string_view owner,
                            std::string_view expected_head, const ProgramTransitionPublication& pub) {
    const auto res = store.compare_publish_sync(owner, expected_head, 1, pub);
    ASSERT_EQ(res, ProgramTransitionPublishResult::Published) << "run_id=" << pub.run_record.run_id();
}

struct ReadCoordinates {
    std::string              run_id;
    std::string              lineage_id;
    std::uint64_t            max_generation = 0;
    std::vector<std::string> lineage_head_ids;
    std::vector<std::string> child_run_ids;
};

struct Snapshot23 {
    std::optional<std::string>                                                   run;
    std::optional<std::string>                                                   latest_journal;
    std::optional<std::pair<std::string, std::string>>                           run_pub_head;
    std::vector<std::string>                                                     events_all;
    std::vector<std::string>                                                     events_after1;
    std::vector<std::string>                                                     effects_all;
    std::vector<std::string>                                                     effects_after1;
    std::vector<std::string>                                                     commands_all;
    std::vector<std::string>                                                     commands_after1;
    std::optional<std::tuple<std::string, std::string, std::optional<std::string>>> cmd_pub_head;
    std::vector<std::tuple<std::string, std::vector<std::string>, std::string>>  contexts;
    std::vector<std::string>                                                     hooks;
    bool                                                                         history_verified = false;
    std::vector<std::tuple<std::string, std::vector<std::string>, std::string>>  eff_contexts;
    std::vector<std::string>                                                     eff_hooks;
    std::vector<std::string>                                                     eff_inherited_hooks;
    std::optional<std::string>                                                   eff_transfer_receipt;
    std::vector<std::string>                                                     syntheses;
    std::optional<std::string>                                                   migration_plan;
    std::optional<std::string>                                                   lineage;
    std::optional<std::string>                                                   run_lineage;
    std::vector<std::optional<std::string>>                                      lineage_heads;
    std::vector<std::optional<std::string>>                                      generations;
    std::vector<std::optional<std::string>>                                      gen_initial_pubs;
    std::vector<std::optional<std::string>>                                      capsules;
    std::optional<std::string>                                                   execution_lease;
    std::optional<std::string>                                                   child_rel_head;
    std::vector<std::optional<std::string>>                                      child_rels;
    std::vector<std::string>                                                     child_rels_all;
    std::vector<std::string>                                                     child_rels_open;

    bool operator==(const Snapshot23&) const = default;
};

inline std::tuple<std::string, std::vector<std::string>, std::string> encode_ctx(const ProgramContextPublication& ctx) {
    std::vector<std::string> arts;
    arts.reserve(ctx.artifacts.size());
    for (const auto& a : ctx.artifacts) arts.push_back(a.serialize_canonical());
    return {ctx.epoch.serialize_canonical(), std::move(arts), ctx.assembly_receipt.serialize_canonical()};
}

inline Snapshot23 capture_all_23(const SyncProgramTransitionStore& store, std::string_view owner,
                                 const ReadCoordinates& q) {
    Snapshot23 s;
    if (auto r = store.load_sync(owner, q.run_id)) s.run = r->serialize_canonical();
    if (auto j = store.latest_sync(owner, q.run_id)) s.latest_journal = j->serialize_canonical();
    if (auto h = store.load_run_publication_head_sync(owner, q.run_id)) {
        s.run_pub_head = {h->run_record.serialize_canonical(), h->journal_record.serialize_canonical()};
    }
    for (const auto& ev : store.load_events_sync(owner, q.run_id, 0)) s.events_all.push_back(ev.serialize_canonical());
    for (const auto& ev : store.load_events_sync(owner, q.run_id, 1)) s.events_after1.push_back(ev.serialize_canonical());
    for (const auto& ef : store.load_effects_sync(owner, q.run_id, 0)) s.effects_all.push_back(ef.serialize_canonical());
    for (const auto& ef : store.load_effects_sync(owner, q.run_id, 1)) s.effects_after1.push_back(ef.serialize_canonical());
    for (const auto& cm : store.load_javascript_commands_sync(owner, q.run_id, 0)) {
        s.commands_all.push_back(cm.serialize_canonical());
    }
    for (const auto& cm : store.load_javascript_commands_sync(owner, q.run_id, 1)) {
        s.commands_after1.push_back(cm.serialize_canonical());
    }
    if (auto ch = store.load_command_publication_head_sync(owner, q.run_id)) {
        std::optional<std::string> lc;
        if (ch->latest_command) lc = ch->latest_command->serialize_canonical();
        s.cmd_pub_head = {ch->run_record.serialize_canonical(), ch->journal_record.serialize_canonical(), std::move(lc)};
    }
    for (const auto& ctx : store.load_context_publications_sync(owner, q.run_id)) {
        s.contexts.push_back(encode_ctx(ctx));
    }
    for (const auto& hk : store.load_hook_outbox_entries_sync(owner, q.run_id)) {
        s.hooks.push_back(hk.serialize_canonical());
    }
    store.verify_stored_history_sync(owner, q.run_id);
    s.history_verified = true;

    const auto eff = store.load_effective_runtime_state_sync(owner, q.run_id);
    for (const auto& ctx : eff.context_publications) s.eff_contexts.push_back(encode_ctx(ctx));
    for (const auto& hk : eff.hook_outbox_entries) s.eff_hooks.push_back(hk.serialize_canonical());
    for (const auto& hk : eff.inherited_hook_outbox_entries) s.eff_inherited_hooks.push_back(hk.serialize_canonical());
    if (eff.transfer_receipt) s.eff_transfer_receipt = eff.transfer_receipt->serialize_canonical();

    for (const auto& sy : store.load_child_syntheses_sync(owner, q.run_id)) {
        s.syntheses.push_back(sy.serialize_canonical());
    }
    if (auto mp = store.load_migration_plan_sync(owner, q.run_id)) s.migration_plan = mp->serialize_canonical();
    if (!q.lineage_id.empty()) {
        if (auto ln = store.load_lineage_sync(owner, q.lineage_id)) s.lineage = ln->serialize_canonical();
    }
    if (auto rl = store.load_run_lineage_sync(owner, q.run_id)) s.run_lineage = rl->serialize_canonical();
    for (const auto& hid : q.lineage_head_ids) {
        std::optional<std::string> h;
        if (!q.lineage_id.empty()) {
            if (auto got = store.load_lineage_head_sync(owner, q.lineage_id, hid)) h = got->serialize_canonical();
        }
        s.lineage_heads.push_back(std::move(h));
        std::optional<std::string> cap;
        if (auto got_cap = store.load_graph_migration_capsule_sync(owner, q.run_id, hid)) {
            cap = got_cap->serialize_canonical();
        }
        s.capsules.push_back(std::move(cap));
    }
    for (std::uint64_t g = 1; g <= q.max_generation; ++g) {
        std::optional<std::string> gen_str;
        std::optional<std::string> init_str;
        if (!q.lineage_id.empty()) {
            if (auto got_gen = store.load_generation_sync(owner, q.lineage_id, g)) {
                gen_str = got_gen->serialize_canonical();
            }
            if (auto got_init = store.load_generation_initial_publication_sync(owner, q.lineage_id, g)) {
                init_str = got_init->serialize_canonical();
            }
        }
        s.generations.push_back(std::move(gen_str));
        s.gen_initial_pubs.push_back(std::move(init_str));
    }
    if (auto le = store.load_execution_lease_sync(owner, q.run_id)) {
        s.execution_lease = le->serialize_canonical();
    }
    if (auto rh = store.load_child_relation_head_sync(owner, q.run_id)) {
        s.child_rel_head = rh->serialize_canonical();
    }
    for (const auto& cid : q.child_run_ids) {
        std::optional<std::string> row_str;
        if (auto r = store.load_child_relation_sync(owner, q.run_id, cid)) row_str = r->serialize_canonical();
        s.child_rels.push_back(std::move(row_str));
    }
    for (const auto& r : store.load_child_relations_sync(owner, q.run_id, false)) {
        s.child_rels_all.push_back(r.serialize_canonical());
    }
    for (const auto& r : store.load_child_relations_sync(owner, q.run_id, true)) {
        s.child_rels_open.push_back(r.serialize_canonical());
    }
    return s;
}

inline void expect_parity_23(const Snapshot23& before, const Snapshot23& after, std::string_view label) {
    SCOPED_TRACE(std::string(label));
    EXPECT_EQ(before.run, after.run);
    EXPECT_EQ(before.latest_journal, after.latest_journal);
    EXPECT_EQ(before.run_pub_head, after.run_pub_head);
    EXPECT_EQ(before.events_all, after.events_all);
    EXPECT_EQ(before.events_after1, after.events_after1);
    EXPECT_EQ(before.effects_all, after.effects_all);
    EXPECT_EQ(before.effects_after1, after.effects_after1);
    EXPECT_EQ(before.commands_all, after.commands_all);
    EXPECT_EQ(before.commands_after1, after.commands_after1);
    EXPECT_EQ(before.cmd_pub_head, after.cmd_pub_head);
    EXPECT_EQ(before.contexts, after.contexts);
    EXPECT_EQ(before.hooks, after.hooks);
    EXPECT_EQ(before.history_verified, after.history_verified);
    EXPECT_EQ(before.eff_contexts, after.eff_contexts);
    EXPECT_EQ(before.eff_hooks, after.eff_hooks);
    EXPECT_EQ(before.eff_inherited_hooks, after.eff_inherited_hooks);
    EXPECT_EQ(before.eff_transfer_receipt, after.eff_transfer_receipt);
    EXPECT_EQ(before.syntheses, after.syntheses);
    EXPECT_EQ(before.migration_plan, after.migration_plan);
    EXPECT_EQ(before.lineage, after.lineage);
    EXPECT_EQ(before.run_lineage, after.run_lineage);
    EXPECT_EQ(before.lineage_heads, after.lineage_heads);
    EXPECT_EQ(before.generations, after.generations);
    EXPECT_EQ(before.gen_initial_pubs, after.gen_initial_pubs);
    EXPECT_EQ(before.capsules, after.capsules);
    EXPECT_EQ(before.execution_lease, after.execution_lease);
    EXPECT_EQ(before.child_rel_head, after.child_rel_head);
    EXPECT_EQ(before.child_rels, after.child_rels);
    EXPECT_EQ(before.child_rels_all, after.child_rels_all);
    EXPECT_EQ(before.child_rels_open, after.child_rels_open);
}

inline std::optional<std::string> check_parity_23_message(const Snapshot23& before,
                                                          const Snapshot23& after,
                                                          std::string_view  label) {
    if (before == after) return std::nullopt;
    if (before.run != after.run) return std::string(label) + ": run mismatch";
    if (before.latest_journal != after.latest_journal) return std::string(label) + ": latest_journal mismatch";
    if (before.run_pub_head != after.run_pub_head) return std::string(label) + ": run_pub_head mismatch";
    if (before.events_all != after.events_all) return std::string(label) + ": events_all mismatch";
    if (before.events_after1 != after.events_after1) return std::string(label) + ": events_after1 mismatch";
    if (before.effects_all != after.effects_all) return std::string(label) + ": effects_all mismatch";
    if (before.effects_after1 != after.effects_after1) return std::string(label) + ": effects_after1 mismatch";
    if (before.commands_all != after.commands_all) return std::string(label) + ": commands_all mismatch";
    if (before.commands_after1 != after.commands_after1) return std::string(label) + ": commands_after1 mismatch";
    if (before.cmd_pub_head != after.cmd_pub_head) return std::string(label) + ": cmd_pub_head mismatch";
    if (before.contexts != after.contexts) return std::string(label) + ": contexts mismatch";
    if (before.hooks != after.hooks) return std::string(label) + ": hooks mismatch";
    if (before.history_verified != after.history_verified) return std::string(label) + ": history_verified mismatch";
    if (before.eff_contexts != after.eff_contexts) return std::string(label) + ": eff_contexts mismatch";
    if (before.eff_hooks != after.eff_hooks) return std::string(label) + ": eff_hooks mismatch";
    if (before.eff_inherited_hooks != after.eff_inherited_hooks) return std::string(label) + ": eff_inherited_hooks mismatch";
    if (before.eff_transfer_receipt != after.eff_transfer_receipt) return std::string(label) + ": eff_transfer_receipt mismatch";
    if (before.syntheses != after.syntheses) return std::string(label) + ": syntheses mismatch";
    if (before.migration_plan != after.migration_plan) return std::string(label) + ": migration_plan mismatch";
    if (before.lineage != after.lineage) return std::string(label) + ": lineage mismatch";
    if (before.run_lineage != after.run_lineage) return std::string(label) + ": run_lineage mismatch";
    if (before.lineage_heads != after.lineage_heads) return std::string(label) + ": lineage_heads mismatch";
    if (before.generations != after.generations) return std::string(label) + ": generations mismatch";
    if (before.gen_initial_pubs != after.gen_initial_pubs) return std::string(label) + ": gen_initial_pubs mismatch";
    if (before.capsules != after.capsules) return std::string(label) + ": capsules mismatch";
    if (before.execution_lease != after.execution_lease) return std::string(label) + ": execution_lease mismatch";
    if (before.child_rel_head != after.child_rel_head) return std::string(label) + ": child_rel_head mismatch";
    if (before.child_rels != after.child_rels) return std::string(label) + ": child_rels mismatch";
    if (before.child_rels_all != after.child_rels_all) return std::string(label) + ": child_rels_all mismatch";
    return std::string(label) + ": child_rels_open mismatch";
}

// Publishes a finished solo run (N = 3, zero archival records) -> 1-segment {N=3} + reencoded_stream.
inline ReadCoordinates populate_solo_zero_archival_multi_seq(SyncProgramTransitionStore& store, std::string_view owner,
                                                             std::string_view run_id) {
    const auto b  = make_budget();
    auto       p1 = make_start(owner, run_id, b, 10);
    publish_checked(store, owner, {}, p1);

    auto j2 = ProgramJournalRecord::create(
        {p1.journal_record.id, std::string(run_id), digest('1'), digest('2'), 2,
         {"root", ContinuationState::Running, 1}, b, {}, std::nullopt, 20});
    auto r2data          = copy_run_data(p1.run_record);
    r2data.journal_head  = j2.id;
    r2data.updated_at_ms = 20;
    ProgramTransitionPublication p2{ProgramRunRecord::create(std::move(r2data)), std::move(j2), {}, {}};
    publish_checked(store, owner, p1.journal_record.id, p2);

    auto p3 = make_terminal_next(p2, 30, ContinuationState::Completed, false);
    publish_checked(store, owner, p2.journal_record.id, p3);
    return {std::string(run_id), {}, 0, {}, {}};
}

// Publishes a solo rich-archival finished run (N = 8, unlineaged) with events, effects, JS commands,
// multi-epoch contexts, and succeeded hook across seq 1..8.
inline ReadCoordinates populate_solo_rich_archival(SyncProgramTransitionStore& store, std::string_view owner,
                                                   std::string_view run_id) {
    const auto b  = make_budget();
    auto       p1 = make_start(owner, run_id, b, 10, digest('1'), digest('2'), false);
    p1.commands   = {make_command(1, 1, digest('2'), false)};
    const auto ctx1        = make_context(run_id, 1, std::nullopt, "solo-c1");
    p1.context_publication = ctx1;
    const auto hk1         = make_hook_pending(owner, run_id, 'a');
    p1.hook_outbox_entries = {hk1};
    publish_checked(store, owner, {}, p1);

    // Seq 2 (Running): complete cmd 1, add event + context 2 + dispatch hk1
    auto j2 = ProgramJournalRecord::create(
        {p1.journal_record.id, std::string(run_id), digest('1'), digest('2'), 2,
         {"root", ContinuationState::Running, 1}, b, {}, std::nullopt, 20});
    auto r2 = copy_run_data(p1.run_record);
    r2.journal_head   = j2.id;
    r2.event_sequence = 2;
    r2.updated_at_ms  = 20;
    ProgramTransitionPublication p2{
        ProgramRunRecord::create(std::move(r2)),
        std::move(j2),
        {make_event(run_id, 2, ProgramEventKind::Emit, ProgramEmitEvent{"op2", json{{"v", 2}}}, 20)},
        {}};
    p2.commands            = {make_command(2, 1, digest('2'), true)};
    const auto ctx2        = make_context(run_id, 2, ctx1.epoch.id(), "solo-c2");
    p2.context_publication = ctx2;
    const auto hk1_disp    = make_hook_dispatched(hk1);
    p2.hook_outbox_entries = {hk1_disp};
    publish_checked(store, owner, p1.journal_record.id, p2);

    // Seq 3 (Interrupted): awaiting ef1 + Terminal(Interrupted) + succeed hk1
    const auto cp1 = make_checkpoint(run_id, "cp-ef1");
    const auto ef1 = make_pending_effect("c1", "eff-1", 1);
    auto       j3  = ProgramJournalRecord::create(
        {p2.journal_record.id, std::string(run_id), digest('1'), digest('2'), 3,
         {"root", ContinuationState::Interrupted, 1}, b, {}, cp1, 25});
    ProgramResultData res3;
    res3.status             = ProgramTerminalStatus::Interrupted;
    res3.run_id             = std::string(run_id);
    res3.program_version_id = digest('1');
    res3.bundle_id          = digest('2');
    res3.attempt            = 1;
    res3.remaining_budget   = b;
    res3.checkpoint         = cp1;
    res3.interrupt          = ProgramInterrupt{"main", ef1.core_interrupt_value(), std::nullopt, ef1};
    auto r3                 = copy_run_data(p2.run_record);
    r3.continuation         = j3.continuation;
    r3.journal_head         = j3.id;
    r3.exact_checkpoint     = cp1;
    r3.pending_effect       = ef1;
    r3.terminal_result      = ProgramResult::create(std::move(res3));
    r3.event_sequence       = 3;
    r3.effect_sequence      = 1;
    r3.updated_at_ms        = 25;
    ProgramTransitionPublication p3{
        ProgramRunRecord::create(std::move(r3)),
        std::move(j3),
        {make_event(run_id, 3, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 25)},
        {{1, ef1}}};
    p3.hook_outbox_entries = {make_hook_succeeded(hk1_disp)};
    publish_checked(store, owner, p2.journal_record.id, p3);

    // Seq 4 (Running, attempt=2): consume ef1, add pending cmd 2 + event 4 (keep cp1)
    auto j4 = ProgramJournalRecord::create(
        {p3.journal_record.id, std::string(run_id), digest('1'), digest('2'), 4,
         {"root", ContinuationState::Running, 2}, b, {}, cp1, 30});
    auto r4 = copy_run_data(p3.run_record);
    r4.continuation    = j4.continuation;
    r4.journal_head    = j4.id;
    r4.pending_effect  = consume_pending_effect(ef1, 1, 30);
    r4.terminal_result.reset();
    r4.event_sequence  = 4;
    r4.updated_at_ms   = 30;
    ProgramTransitionPublication p4{
        ProgramRunRecord::create(std::move(r4)),
        std::move(j4),
        {make_event(run_id, 4, ProgramEventKind::Core, graph::NodeStartEvent{"n1", 1, json{{"k", 1}}}, 30, {}, {}, 2)},
        {}};
    p4.commands = {make_command(3, 2, digest('2'), false)};
    publish_checked(store, owner, p3.journal_record.id, p4);

    // Seq 5 (Running, attempt=2): complete cmd 2 (keep cp1 unchanged)
    auto j5 = ProgramJournalRecord::create(
        {p4.journal_record.id, std::string(run_id), digest('1'), digest('2'), 5,
         {"root", ContinuationState::Running, 2}, b, {}, cp1, 33});
    auto r5 = copy_run_data(p4.run_record);
    r5.journal_head  = j5.id;
    r5.updated_at_ms = 33;
    ProgramTransitionPublication p5{ProgramRunRecord::create(std::move(r5)), std::move(j5), {}, {}};
    p5.commands = {make_command(4, 2, digest('2'), true)};
    publish_checked(store, owner, p4.journal_record.id, p5);

    // Seq 6 (Interrupted, attempt=2): awaiting ef2 + Terminal(Interrupted)
    const auto cp2 = make_checkpoint(run_id, "cp-ef2");
    const auto ef2 = make_pending_effect("c2", "eff-2", 2);
    auto       j6  = ProgramJournalRecord::create(
        {p5.journal_record.id, std::string(run_id), digest('1'), digest('2'), 6,
         {"root", ContinuationState::Interrupted, 2}, b, {}, cp2, 35});
    ProgramResultData res6;
    res6.status             = ProgramTerminalStatus::Interrupted;
    res6.run_id             = std::string(run_id);
    res6.program_version_id = digest('1');
    res6.bundle_id          = digest('2');
    res6.attempt            = 2;
    res6.remaining_budget   = b;
    res6.checkpoint         = cp2;
    res6.interrupt          = ProgramInterrupt{"main", ef2.core_interrupt_value(), std::nullopt, ef2};
    auto r6                 = copy_run_data(p5.run_record);
    r6.continuation         = j6.continuation;
    r6.journal_head         = j6.id;
    r6.exact_checkpoint     = cp2;
    r6.pending_effect       = ef2;
    r6.terminal_result      = ProgramResult::create(std::move(res6));
    r6.event_sequence       = 5;
    r6.effect_sequence      = 2;
    r6.updated_at_ms        = 35;
    ProgramTransitionPublication p6{
        ProgramRunRecord::create(std::move(r6)),
        std::move(j6),
        {make_event(run_id, 5, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 35,
                    {}, {}, 2)},
        {{2, ef2}}};
    publish_checked(store, owner, p5.journal_record.id, p6);

    // Seq 7 (Running, attempt=3): consume ef2 (keep cp2)
    auto j7 = ProgramJournalRecord::create(
        {p6.journal_record.id, std::string(run_id), digest('1'), digest('2'), 7,
         {"root", ContinuationState::Running, 3}, b, {}, cp2, 38});
    auto r7 = copy_run_data(p6.run_record);
    r7.continuation    = j7.continuation;
    r7.journal_head    = j7.id;
    r7.pending_effect  = consume_pending_effect(ef2, 2, 38);
    r7.terminal_result.reset();
    r7.updated_at_ms   = 38;
    ProgramTransitionPublication p7{ProgramRunRecord::create(std::move(r7)), std::move(j7), {}, {}};
    publish_checked(store, owner, p6.journal_record.id, p7);

    // Seq 8 (Completed, attempt=3)
    auto p8 = make_terminal_next(p7, 40, ContinuationState::Completed, false);
    publish_checked(store, owner, p7.journal_record.id, p8);
    return {std::string(run_id), {}, 0, {}, {}};
}

// Publishes a 2-generation finished lineage (gen 1 replaced -> gen 2 Completed), with S_init=1,
// child synthesis record on gen 1, context & hook state transfer into gen 2, and returns coords for both.
inline std::pair<ReadCoordinates, ReadCoordinates> populate_two_gen_lineage(SyncProgramTransitionStore& store,
                                                                            std::string_view owner,
                                                                            std::string_view r1_id,
                                                                            std::string_view r2_id) {
    const auto ceiling = make_budget(2, 1, 2);
    const auto ver     = make_synthesis_version(owner, ceiling);
    const auto bun     = ver.bundle_id();

    // Gen 1 seq 1: initial lineage with pending replacement command (ord=1, seq=1), ctx1, hk1=Pending
    const json handoff = json{{"step", 2}};
    auto       p1      = make_start(owner, r1_id, ceiling, 10, ver.id(), bun);
    attach_initial_lineage(p1);
    const auto ctx1        = make_context(r1_id, 1, std::nullopt, "g1-c1");
    p1.context_publication = ctx1;
    const auto hk1         = make_hook_pending(owner, r1_id, 'b');
    p1.hook_outbox_entries = {hk1};
    p1.commands            = {make_command(1, 1, bun, false, true, handoff)};
    publish_checked(store, owner, {}, p1);

    // Gen 1 seq 2: child synthesis Reserved + hk1 Dispatched + hk2 Pending
    auto after_synth                 = ceiling;
    after_synth.max_dynamic_compiles = 1;
    auto j2                          = ProgramJournalRecord::create(
        {p1.journal_record.id, std::string(r1_id), ver.id(), bun, 2,
         {"root", ContinuationState::Running, 1}, after_synth, {}, std::nullopt, 20});
    auto r2data           = copy_run_data(p1.run_record);
    r2data.journal_head   = j2.id;
    r2data.remaining_budget = after_synth;
    r2data.event_sequence = 2;
    r2data.updated_at_ms  = 20;
    auto r2               = ProgramRunRecord::create(std::move(r2data));
    auto l2               = ProgramRunLineage::create(ProgramRunLineageData{
        p1.run_lineage->owner_scope(), p1.run_lineage->lineage_id(), p1.run_lineage->root_run_id(),
        p1.run_lineage->active_generation(), p1.run_lineage->active_generation_id(), r2.id(), r2.journal_head(),
        j2.remaining_budget, j2.inflight_reservation, p1.run_lineage->id(), p1.run_lineage->created_at_ms(), 20,
        p1.run_lineage->committed_descendant_budget()});

    const RunBudget child_b   = make_budget(0, 0, 0);
    const auto      js_source = ProgramSource::from_javascript("synth.js", "export function* main() {}");
    const auto      proposal  = ProgramSynthesisProposal::create(
        {std::string(owner), p1.run_lineage->lineage_id(), std::string(r1_id), std::nullopt, js_source, {}, {},
         child_b, 20});
    const auto grant = ProgramChildSynthesisGrant::create(
        {std::string(owner), std::string(r1_id), ver.id(), ver.policy_snapshot().fingerprint(),
         p1.run_lineage->lineage_id(), p1.run_lineage->id(), digest('a'),
         program_synthesis_source_identity(js_source), digest('b'), digest('c'), {}, {}, child_b,
         ExecutionGuarantee::Strict});
    const auto reservation = ProgramSynthesisReservation::create(
        {proposal.id(), p1.run_lineage->lineage_id(), p1.run_lineage->id(), l2.id(), ceiling, after_synth});
    const auto synth_rec = ProgramChildSynthesisRecord::create(
        {proposal, grant, {ver, p1.run_record, *p1.run_lineage, *p1.run_generation, RunBudget{}}, reservation,
         "dyn_child", 1, "", ProgramChildSynthesisState::Reserved, json::object(), ""});

    const auto hk1_disp = make_hook_dispatched(hk1);
    const auto hk2_pend = make_hook_pending(owner, r1_id, 'c');
    ProgramTransitionPublication p2{
        r2,
        std::move(j2),
        {make_event(r1_id, 2, ProgramEventKind::Emit, ProgramEmitEvent{"synth", json{{"k", "v"}}}, 20, ver.id(), bun)},
        {}};
    p2.run_lineage             = l2;
    p2.child_synthesis_records = {synth_rec};
    p2.hook_outbox_entries     = {hk1_disp, hk2_pend};
    publish_checked(store, owner, p1.journal_record.id, p2);

    // Gen 1 seq 3: complete replacement checkpoint command (ord=1, seq=2) + succeed hk1 (checkpoint unchanged)
    const auto repl_cp = make_command(2, 1, bun, true, true, handoff);
    auto       j3      = ProgramJournalRecord::create(
        {p2.journal_record.id, std::string(r1_id), ver.id(), bun, 3,
         {"root", ContinuationState::Running, 1}, after_synth, {}, std::nullopt, 25});
    auto r3data          = copy_run_data(p2.run_record);
    r3data.journal_head  = j3.id;
    r3data.updated_at_ms = 25;
    ProgramTransitionPublication p3{ProgramRunRecord::create(std::move(r3data)), std::move(j3), {}, {}};
    p3.commands            = {repl_cp};
    p3.hook_outbox_entries = {make_hook_succeeded(hk1_disp)};
    attach_same_gen_lineage(p3, l2);
    publish_checked(store, owner, p2.journal_record.id, p3);

    // Gen 2 seq 1: successor generation replacing still-Running gen 1 (p3), carrying replacement receipt,
    // transfer receipt, wall-time-debited budget, and logical_run_id.
    const RunBudget remaining_g2 = program_replacement_remaining_budget(p3.run_record, *p3.run_lineage, 40);
    auto            j_g2         = ProgramJournalRecord::create(
        {{}, std::string(r2_id), ver.id(), bun, 1, {"root", ContinuationState::Running, 1}, remaining_g2, {},
         std::nullopt, 40});
    RunInvocation inv2;
    inv2.owner_scope        = std::string(owner);
    inv2.agent_id           = "agent-" + std::string(r1_id);
    inv2.program_version_id = ver.id();
    inv2.run_id             = std::string(r2_id);
    inv2.budget             = remaining_g2;
    inv2.input              = json{{"previous_run_id", std::string(r1_id)}, {"handoff", handoff}};
    inv2.message_sequence   = 1;
    inv2.idempotency_key    = "idem-" + std::string(r2_id);
    inv2.correlation_id     = "trace-" + std::string(r2_id);
    ProgramRunRecordData g2data;
    g2data.owner_scope         = std::string(owner);
    g2data.run_id              = std::string(r2_id);
    g2data.logical_run_id      = std::string(r1_id);
    g2data.program_version_id  = ver.id();
    g2data.bundle_id           = bun;
    g2data.binding_fingerprint = digest('3');
    g2data.invocation          = std::move(inv2);
    g2data.continuation        = j_g2.continuation;
    g2data.remaining_budget    = j_g2.remaining_budget;
    g2data.journal_head        = j_g2.id;
    g2data.event_sequence      = 1;
    g2data.created_at_ms       = 40;
    g2data.updated_at_ms       = 40;
    auto       r_g2            = ProgramRunRecord::create(std::move(g2data));
    const auto ctx_g2          = clone_context_for_run(ctx1, r2_id);

    auto repl_receipt = ProgramReplacementReceipt(ProgramReplacementReceiptData{
        std::string(owner), p3.run_lineage->lineage_id(), p1.run_generation->generation(), p1.run_generation->id(),
        p3.run_lineage->id(), p3.run_record.run_id(), p3.run_record.id(), p3.run_record.journal_head(),
        p3.run_record.program_version_id(), p3.run_record.bundle_id(), repl_cp.coordinate_id(), repl_cp.id(),
        program_replacement_handoff_identity(handoff), 2, r_g2.run_id(), r_g2.program_version_id(),
        r_g2.bundle_id(), program_replacement_input_identity(r_g2.invocation().input),
        r_g2.invocation().canonical_identity(), r_g2.binding_fingerprint(), r_g2.id(), r_g2.journal_head()});
    auto transfer_receipt = ProgramRuntimeStateTransferReceipt(ProgramRuntimeStateTransferReceiptData{
        std::string(owner), p3.run_lineage->lineage_id(), p1.run_generation->id(), p3.run_lineage->id(),
        p3.run_record.run_id(), p3.run_record.id(), p3.run_record.journal_head(), 2, r_g2.run_id(), r_g2.id(),
        r_g2.journal_head(), {ctx1.epoch.id()}, std::optional<std::string>(ctx_g2.epoch.id()),
        {{hk2_pend.data().invocation.id(), hk2_pend.id(), hk2_pend.data().event.id()}}});
    auto gen2 = ProgramRunGeneration::create(ProgramRunGenerationData{
        std::string(owner), p3.run_lineage->lineage_id(), 2, r_g2.run_id(), r_g2.program_version_id(),
        r_g2.bundle_id(), r_g2.id(), r_g2.journal_head(), p1.run_generation->id(), r_g2.created_at_ms(),
        r_g2.child_depth(), std::move(repl_receipt), std::nullopt, std::move(transfer_receipt)});
    auto lin_g2 = ProgramRunLineage::create(ProgramRunLineageData{
        std::string(owner), p3.run_lineage->lineage_id(), p3.run_lineage->root_run_id(), gen2.generation(), gen2.id(),
        r_g2.id(), r_g2.journal_head(), j_g2.remaining_budget, j_g2.inflight_reservation, p3.run_lineage->id(),
        p3.run_lineage->created_at_ms(), r_g2.updated_at_ms(), p3.run_lineage->committed_descendant_budget()});

    const auto hk_g2 = make_hook_pending(owner, r2_id, 'd');
    ProgramTransitionPublication p_g2_start{
        r_g2,
        std::move(j_g2),
        {make_event(r2_id, 1, ProgramEventKind::Started, ProgramStartedEvent{remaining_g2}, 40, ver.id(), bun)},
        {}};
    p_g2_start.context_publication = ctx_g2;
    p_g2_start.hook_outbox_entries = {hk_g2};
    p_g2_start.run_generation      = std::move(gen2);
    p_g2_start.run_lineage         = lin_g2;
    publish_checked(store, owner, {}, p_g2_start);

    // Gen 2 seq 2: dispatch hk_g2
    auto j_g2_2 = ProgramJournalRecord::create(
        {p_g2_start.journal_record.id, std::string(r2_id), ver.id(), bun, 2,
         {"root", ContinuationState::Running, 1}, remaining_g2, {}, std::nullopt, 45});
    auto r_g2_2data          = copy_run_data(p_g2_start.run_record);
    r_g2_2data.journal_head  = j_g2_2.id;
    r_g2_2data.updated_at_ms = 45;
    ProgramTransitionPublication p_g2_2{ProgramRunRecord::create(std::move(r_g2_2data)), std::move(j_g2_2), {}, {}};
    const auto                   hk_g2_disp = make_hook_dispatched(hk_g2);
    p_g2_2.hook_outbox_entries              = {hk_g2_disp};
    attach_same_gen_lineage(p_g2_2, lin_g2);
    publish_checked(store, owner, p_g2_start.journal_record.id, p_g2_2);

    // Gen 2 seq 3: succeed hk_g2 + Completed terminal
    auto p_g2_end                = make_terminal_next(p_g2_2, 50, ContinuationState::Completed, true);
    p_g2_end.hook_outbox_entries = {make_hook_succeeded(hk_g2_disp)};
    publish_checked(store, owner, p_g2_2.journal_record.id, p_g2_end);

    const std::string lin_id = p1.run_lineage->lineage_id();
    const std::vector<std::string> hids{
        p1.run_lineage->id(), l2.id(), p3.run_lineage->id(),
        lin_g2.id(),          p_g2_2.run_lineage->id(), p_g2_end.run_lineage->id()};
    return {{std::string(r1_id), lin_id, 2, hids, {}}, {std::string(r2_id), lin_id, 2, hids, {}}};
}

// Publishes an adopted-lineage run with S_init > 1:
// seq 1 (unlineaged Running, pending cmd 1, ctx1) -> seq 2 (unlineaged Running, complete cmd 1, ev 2)
// -> seq 3 (S_init = 3, Interrupted adopting lineage, ef1 Awaiting, ctx2, hk1 Pending)
// -> seq 4 (Running attempt=2, consume ef1, pending cmd 2, ev 4, ctx3, hk1 Dispatched)
// -> seq 5 (Running attempt=2, complete cmd 2)
// -> seq 6 (Interrupted attempt=2, ef2 Awaiting)
// -> seq 7 (Running attempt=3, consume ef2)
// -> seq 8 (N = 8, Completed terminal attempt=3, hk1 Succeeded)
// exercising 2-segment {S_init=3, N=8} archival folding & load_generation_initial_publication_sync.
inline ReadCoordinates populate_adopted_s_init_gt1_run(SyncProgramTransitionStore& store, std::string_view owner,
                                                       std::string_view run_id) {
    const auto b  = make_budget();
    auto       p1 = make_start(owner, run_id, b, 10);
    p1.commands   = {make_command(1, 1, digest('2'), false)};
    const auto ctx1        = make_context(run_id, 1, std::nullopt, "ad-c1");
    p1.context_publication = ctx1;
    publish_checked(store, owner, {}, p1);

    // Seq 2 (Running): still unlineaged, complete cmd 1 + emit event
    auto j2 = ProgramJournalRecord::create(
        {p1.journal_record.id, std::string(run_id), digest('1'), digest('2'), 2,
         {"root", ContinuationState::Running, 1}, b, {}, std::nullopt, 20});
    auto r2 = copy_run_data(p1.run_record);
    r2.journal_head   = j2.id;
    r2.event_sequence = 2;
    r2.updated_at_ms  = 20;
    ProgramTransitionPublication p2{
        ProgramRunRecord::create(std::move(r2)),
        std::move(j2),
        {make_event(run_id, 2, ProgramEventKind::Emit, ProgramEmitEvent{"op2", json{{"s", 2}}}, 20)},
        {}};
    p2.commands = {make_command(2, 1, digest('2'), true)};
    publish_checked(store, owner, p1.journal_record.id, p2);

    // Seq 3 (S_init = 3, Interrupted): adopts legacy initial lineage + awaiting ef1 + ctx2 + hk1 Pending
    const auto cp1 = make_checkpoint(run_id, "cp-ad1");
    const auto ef1 = make_pending_effect("ac1", "adopt-ef1", 1);
    auto       j3  = ProgramJournalRecord::create(
        {p2.journal_record.id, std::string(run_id), digest('1'), digest('2'), 3,
         {"root", ContinuationState::Interrupted, 1}, b, {}, cp1, 25});
    ProgramResultData res3;
    res3.status             = ProgramTerminalStatus::Interrupted;
    res3.run_id             = std::string(run_id);
    res3.program_version_id = digest('1');
    res3.bundle_id          = digest('2');
    res3.attempt            = 1;
    res3.remaining_budget   = b;
    res3.checkpoint         = cp1;
    res3.interrupt          = ProgramInterrupt{"main", ef1.core_interrupt_value(), std::nullopt, ef1};
    auto r3                 = copy_run_data(p2.run_record);
    r3.continuation         = j3.continuation;
    r3.journal_head         = j3.id;
    r3.exact_checkpoint     = cp1;
    r3.pending_effect       = ef1;
    r3.terminal_result      = ProgramResult::create(std::move(res3));
    r3.event_sequence       = 3;
    r3.effect_sequence      = 1;
    r3.updated_at_ms        = 25;
    ProgramTransitionPublication p3{
        ProgramRunRecord::create(std::move(r3)),
        std::move(j3),
        {make_event(run_id, 3, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 25)},
        {{1, ef1}}};
    const auto ctx2        = make_context(run_id, 2, ctx1.epoch.id(), "ad-c2");
    p3.context_publication = ctx2;
    const auto hk1         = make_hook_pending(owner, run_id, 'e');
    p3.hook_outbox_entries = {hk1};
    attach_initial_lineage(p3);
    publish_checked(store, owner, p2.journal_record.id, p3);

    // Seq 4 (Running, attempt=2): consume ef1 + pending cmd 2 + emit ev 4 + ctx3 + dispatch hk1
    auto j4 = ProgramJournalRecord::create(
        {p3.journal_record.id, std::string(run_id), digest('1'), digest('2'), 4,
         {"root", ContinuationState::Running, 2}, b, {}, cp1, 30});
    auto r4 = copy_run_data(p3.run_record);
    r4.continuation   = j4.continuation;
    r4.journal_head   = j4.id;
    r4.pending_effect = consume_pending_effect(ef1, 1, 30);
    r4.terminal_result.reset();
    r4.event_sequence = 4;
    r4.updated_at_ms  = 30;
    ProgramTransitionPublication p4{
        ProgramRunRecord::create(std::move(r4)),
        std::move(j4),
        {make_event(run_id, 4, ProgramEventKind::Emit, ProgramEmitEvent{"op3", json{{"s", 3}}}, 30, {}, {}, 2)},
        {}};
    p4.commands            = {make_command(3, 2, digest('2'), false)};
    const auto ctx3        = make_context(run_id, 3, ctx2.epoch.id(), "ad-c3");
    p4.context_publication = ctx3;
    const auto hk1_disp    = make_hook_dispatched(hk1);
    p4.hook_outbox_entries = {hk1_disp};
    attach_same_gen_lineage(p4, *p3.run_lineage);
    publish_checked(store, owner, p3.journal_record.id, p4);

    // Seq 5 (Running, attempt=2): complete cmd 2 (keep cp1 unchanged)
    auto j5 = ProgramJournalRecord::create(
        {p4.journal_record.id, std::string(run_id), digest('1'), digest('2'), 5,
         {"root", ContinuationState::Running, 2}, b, {}, cp1, 33});
    auto r5 = copy_run_data(p4.run_record);
    r5.journal_head  = j5.id;
    r5.updated_at_ms = 33;
    ProgramTransitionPublication p5{ProgramRunRecord::create(std::move(r5)), std::move(j5), {}, {}};
    p5.commands = {make_command(4, 2, digest('2'), true)};
    attach_same_gen_lineage(p5, *p4.run_lineage);
    publish_checked(store, owner, p4.journal_record.id, p5);

    // Seq 6 (Interrupted, attempt=2): awaiting ef2
    const auto cp2 = make_checkpoint(run_id, "cp-ad2");
    const auto ef2 = make_pending_effect("ac2", "adopt-ef2", 2);
    auto       j6  = ProgramJournalRecord::create(
        {p5.journal_record.id, std::string(run_id), digest('1'), digest('2'), 6,
         {"root", ContinuationState::Interrupted, 2}, b, {}, cp2, 35});
    ProgramResultData res6;
    res6.status             = ProgramTerminalStatus::Interrupted;
    res6.run_id             = std::string(run_id);
    res6.program_version_id = digest('1');
    res6.bundle_id          = digest('2');
    res6.attempt            = 2;
    res6.remaining_budget   = b;
    res6.checkpoint         = cp2;
    res6.interrupt          = ProgramInterrupt{"main", ef2.core_interrupt_value(), std::nullopt, ef2};
    auto r6                 = copy_run_data(p5.run_record);
    r6.continuation         = j6.continuation;
    r6.journal_head         = j6.id;
    r6.exact_checkpoint     = cp2;
    r6.pending_effect       = ef2;
    r6.terminal_result      = ProgramResult::create(std::move(res6));
    r6.event_sequence       = 5;
    r6.effect_sequence      = 2;
    r6.updated_at_ms        = 35;
    ProgramTransitionPublication p6{
        ProgramRunRecord::create(std::move(r6)),
        std::move(j6),
        {make_event(run_id, 5, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 35,
                    {}, {}, 2)},
        {{2, ef2}}};
    attach_same_gen_lineage(p6, *p5.run_lineage);
    publish_checked(store, owner, p5.journal_record.id, p6);

    // Seq 7 (Running, attempt=3): consume ef2
    auto j7 = ProgramJournalRecord::create(
        {p6.journal_record.id, std::string(run_id), digest('1'), digest('2'), 7,
         {"root", ContinuationState::Running, 3}, b, {}, cp2, 38});
    auto r7 = copy_run_data(p6.run_record);
    r7.continuation   = j7.continuation;
    r7.journal_head   = j7.id;
    r7.pending_effect = consume_pending_effect(ef2, 2, 38);
    r7.terminal_result.reset();
    r7.updated_at_ms  = 38;
    ProgramTransitionPublication p7{ProgramRunRecord::create(std::move(r7)), std::move(j7), {}, {}};
    attach_same_gen_lineage(p7, *p6.run_lineage);
    publish_checked(store, owner, p6.journal_record.id, p7);

    // Seq 8 (N = 8, Completed, attempt=3): terminal with provider budget authority + succeed hk1
    auto p8                = make_terminal_next(p7, 40, ContinuationState::Completed, true, true);
    p8.hook_outbox_entries = {make_hook_succeeded(hk1_disp)};
    attach_same_gen_lineage(p8, *p7.run_lineage);
    publish_checked(store, owner, p7.journal_record.id, p8);

    return {std::string(run_id),
            p3.run_lineage->lineage_id(),
            1,
            {p3.run_lineage->id(), p4.run_lineage->id(), p5.run_lineage->id(), p6.run_lineage->id(),
             p7.run_lineage->id(), p8.run_lineage->id()},
            {}};
}

// Publishes an adopted-lineage run with S_init = 3 and head_sequence = 12 (head_sequence - S_init = 9 >= 8),
// with an awaiting effect at S_init = 3, child synthesis at seq 4, extra steps 5..9, ef2 at 10..11, Completed at 12.
inline ReadCoordinates populate_long_adopted_run(SyncProgramTransitionStore& store, std::string_view owner,
                                                 std::string_view run_id) {
    const auto ceiling = make_budget(2, 1, 2);
    const auto ver     = make_synthesis_version(owner, ceiling);
    const auto bun     = ver.bundle_id();

    // Seq 1 (Running): unlineaged, pending cmd 1, ctx1
    auto       p1          = make_start(owner, run_id, ceiling, 10, ver.id(), bun);
    p1.commands            = {make_command(1, 1, bun, false)};
    const auto ctx1        = make_context(run_id, 1, std::nullopt, "lad-c1");
    p1.context_publication = ctx1;
    publish_checked(store, owner, {}, p1);

    // Seq 2 (Running): unlineaged, complete cmd 1 + ev 2
    auto j2 = ProgramJournalRecord::create(
        {p1.journal_record.id, std::string(run_id), ver.id(), bun, 2,
         {"root", ContinuationState::Running, 1}, ceiling, {}, std::nullopt, 20});
    auto r2 = copy_run_data(p1.run_record);
    r2.journal_head   = j2.id;
    r2.event_sequence = 2;
    r2.updated_at_ms  = 20;
    ProgramTransitionPublication p2{
        ProgramRunRecord::create(std::move(r2)),
        std::move(j2),
        {make_event(run_id, 2, ProgramEventKind::Emit, ProgramEmitEvent{"op2", json{{"s", 2}}}, 20, ver.id(), bun)},
        {}};
    p2.commands = {make_command(2, 1, bun, true)};
    publish_checked(store, owner, p1.journal_record.id, p2);

    // Seq 3 (S_init = 3, Interrupted): adopts initial lineage + awaiting ef1 (indexed at S_init = 3) + ctx2 + hk1 Pending
    const auto cp1 = make_checkpoint(run_id, "cp-lad1");
    const auto ef1 = make_pending_effect("lac1", "ladopt-ef1", 1);
    auto       j3  = ProgramJournalRecord::create(
        {p2.journal_record.id, std::string(run_id), ver.id(), bun, 3,
         {"root", ContinuationState::Interrupted, 1}, ceiling, {}, cp1, 25});
    ProgramResultData res3;
    res3.status             = ProgramTerminalStatus::Interrupted;
    res3.run_id             = std::string(run_id);
    res3.program_version_id = ver.id();
    res3.bundle_id          = bun;
    res3.attempt            = 1;
    res3.remaining_budget   = ceiling;
    res3.checkpoint         = cp1;
    res3.interrupt          = ProgramInterrupt{"main", ef1.core_interrupt_value(), std::nullopt, ef1};
    auto r3                 = copy_run_data(p2.run_record);
    r3.continuation         = j3.continuation;
    r3.journal_head         = j3.id;
    r3.exact_checkpoint     = cp1;
    r3.pending_effect       = ef1;
    r3.terminal_result      = ProgramResult::create(std::move(res3));
    r3.event_sequence       = 3;
    r3.effect_sequence      = 1;
    r3.updated_at_ms        = 25;
    ProgramTransitionPublication p3{
        ProgramRunRecord::create(std::move(r3)),
        std::move(j3),
        {make_event(run_id, 3, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 25,
                    ver.id(), bun)},
        {{1, ef1}}};
    const auto ctx2        = make_context(run_id, 2, ctx1.epoch.id(), "lad-c2");
    p3.context_publication = ctx2;
    const auto hk1         = make_hook_pending(owner, run_id, 'e');
    p3.hook_outbox_entries = {hk1};
    attach_initial_lineage(p3);
    publish_checked(store, owner, p2.journal_record.id, p3);

    // Seq 4 (Running, attempt=2): consume ef1 + pending cmd 2 + ctx3 + hk1 Dispatched (becomes active Running parent for seq 5 synthesis)
    auto j4 = ProgramJournalRecord::create(
        {p3.journal_record.id, std::string(run_id), ver.id(), bun, 4,
         {"root", ContinuationState::Running, 2}, ceiling, {}, cp1, 30});
    auto r4 = copy_run_data(p3.run_record);
    r4.continuation   = j4.continuation;
    r4.journal_head   = j4.id;
    r4.pending_effect = consume_pending_effect(ef1, 1, 30);
    r4.terminal_result.reset();
    r4.event_sequence = 4;
    r4.updated_at_ms  = 30;
    ProgramTransitionPublication p4{
        ProgramRunRecord::create(std::move(r4)),
        std::move(j4),
        {make_event(run_id, 4, ProgramEventKind::Emit, ProgramEmitEvent{"op4", json{{"s", 4}}}, 30, ver.id(), bun, 2)},
        {}};
    p4.commands            = {make_command(3, 2, bun, false)};
    const auto ctx3        = make_context(run_id, 3, ctx2.epoch.id(), "lad-c3");
    p4.context_publication = ctx3;
    const auto hk1_disp    = make_hook_dispatched(hk1);
    p4.hook_outbox_entries = {hk1_disp};
    attach_same_gen_lineage(p4, *p3.run_lineage);
    publish_checked(store, owner, p3.journal_record.id, p4);

    // Seq 5 (Running, attempt=2): child synthesis Reserved from Running p4 + complete cmd 2
    auto after_synth                 = ceiling;
    after_synth.max_dynamic_compiles = 1;
    auto j5                          = ProgramJournalRecord::create(
        {p4.journal_record.id, std::string(run_id), ver.id(), bun, 5,
         {"root", ContinuationState::Running, 2}, after_synth, {}, cp1, 33});
    auto r5 = copy_run_data(p4.run_record);
    r5.remaining_budget = after_synth;
    r5.journal_head     = j5.id;
    r5.updated_at_ms    = 33;
    auto r5_rec         = ProgramRunRecord::create(std::move(r5));
    auto l5             = ProgramRunLineage::create(ProgramRunLineageData{
        p4.run_lineage->owner_scope(), p4.run_lineage->lineage_id(), p4.run_lineage->root_run_id(),
        p4.run_lineage->active_generation(), p4.run_lineage->active_generation_id(), r5_rec.id(), r5_rec.journal_head(),
        j5.remaining_budget, j5.inflight_reservation, p4.run_lineage->id(), p4.run_lineage->created_at_ms(), 33,
        p4.run_lineage->committed_descendant_budget()});

    const RunBudget child_b   = make_budget(0, 0, 0);
    const auto      js_source = ProgramSource::from_javascript("long_synth.js", "export function* main() {}");
    const auto      proposal  = ProgramSynthesisProposal::create(
        {std::string(owner), p4.run_lineage->lineage_id(), std::string(run_id), std::nullopt, js_source, {}, {},
         child_b, 33});
    const auto grant = ProgramChildSynthesisGrant::create(
        {std::string(owner), std::string(run_id), ver.id(), ver.policy_snapshot().fingerprint(),
         p4.run_lineage->lineage_id(), p4.run_lineage->id(), digest('a'),
         program_synthesis_source_identity(js_source), digest('b'), digest('c'), {}, {}, child_b,
         ExecutionGuarantee::Strict});
    const auto reservation = ProgramSynthesisReservation::create(
        {proposal.id(), p4.run_lineage->lineage_id(), p4.run_lineage->id(), l5.id(), ceiling, after_synth});
    const auto synth_rec = ProgramChildSynthesisRecord::create(
        {proposal, grant, {ver, p4.run_record, *p4.run_lineage, *p3.run_generation, RunBudget{}}, reservation,
         "long_dyn_child", 1, "", ProgramChildSynthesisState::Reserved, json::object(), ""});

    ProgramTransitionPublication p5{r5_rec, std::move(j5), {}, {}};
    p5.commands                = {make_command(4, 2, bun, true)};
    p5.child_synthesis_records = {synth_rec};
    p5.run_lineage             = l5;
    publish_checked(store, owner, p4.journal_record.id, p5);

    std::vector<std::string> hids{p3.run_lineage->id(), p4.run_lineage->id(), l5.id()};
    ProgramTransitionPublication cur = std::move(p5);
    for (std::uint64_t seq = 6; seq <= 9; ++seq) {
        const std::int64_t ts = static_cast<std::int64_t>(seq * 6);
        auto j_step = ProgramJournalRecord::create(
            {cur.journal_record.id, std::string(run_id), ver.id(), bun, seq,
             {"root", ContinuationState::Running, 2}, after_synth, {}, cp1, ts});
        auto r_step = copy_run_data(cur.run_record);
        r_step.journal_head  = j_step.id;
        r_step.updated_at_ms = ts;
        ProgramTransitionPublication next_step{ProgramRunRecord::create(std::move(r_step)), std::move(j_step), {}, {}};
        attach_same_gen_lineage(next_step, *cur.run_lineage);
        publish_checked(store, owner, cur.journal_record.id, next_step);
        hids.push_back(next_step.run_lineage->id());
        cur = std::move(next_step);
    }

    // Seq 10 (Interrupted, attempt=2): awaiting ef2
    const auto cp2 = make_checkpoint(run_id, "cp-lad2");
    const auto ef2 = make_pending_effect("lac2", "ladopt-ef2", 2);
    auto       j10 = ProgramJournalRecord::create(
        {cur.journal_record.id, std::string(run_id), ver.id(), bun, 10,
         {"root", ContinuationState::Interrupted, 2}, after_synth, {}, cp2, 65});
    ProgramResultData res10;
    res10.status             = ProgramTerminalStatus::Interrupted;
    res10.run_id             = std::string(run_id);
    res10.program_version_id = ver.id();
    res10.bundle_id          = bun;
    res10.attempt            = 2;
    res10.remaining_budget   = after_synth;
    res10.checkpoint         = cp2;
    res10.interrupt          = ProgramInterrupt{"main", ef2.core_interrupt_value(), std::nullopt, ef2};
    auto r10                 = copy_run_data(cur.run_record);
    r10.continuation         = j10.continuation;
    r10.journal_head         = j10.id;
    r10.exact_checkpoint     = cp2;
    r10.pending_effect       = ef2;
    r10.terminal_result      = ProgramResult::create(std::move(res10));
    r10.event_sequence       = 5;
    r10.effect_sequence      = 2;
    r10.updated_at_ms        = 65;
    ProgramTransitionPublication p10{
        ProgramRunRecord::create(std::move(r10)),
        std::move(j10),
        {make_event(run_id, 5, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 65,
                    ver.id(), bun, 2)},
        {{2, ef2}}};
    attach_same_gen_lineage(p10, *cur.run_lineage);
    publish_checked(store, owner, cur.journal_record.id, p10);
    hids.push_back(p10.run_lineage->id());

    // Seq 11 (Running, attempt=3): consume ef2
    auto j11 = ProgramJournalRecord::create(
        {p10.journal_record.id, std::string(run_id), ver.id(), bun, 11,
         {"root", ContinuationState::Running, 3}, after_synth, {}, cp2, 70});
    auto r11 = copy_run_data(p10.run_record);
    r11.continuation   = j11.continuation;
    r11.journal_head   = j11.id;
    r11.pending_effect = consume_pending_effect(ef2, 2, 70);
    r11.terminal_result.reset();
    r11.updated_at_ms  = 70;
    ProgramTransitionPublication p11{ProgramRunRecord::create(std::move(r11)), std::move(j11), {}, {}};
    attach_same_gen_lineage(p11, *p10.run_lineage);
    publish_checked(store, owner, p10.journal_record.id, p11);
    hids.push_back(p11.run_lineage->id());

    // Seq 12 (N = 12, Completed, attempt=3): terminal with provider budget authority + succeed hk1
    auto p12                = make_terminal_next(p11, 75, ContinuationState::Completed, true, true);
    p12.hook_outbox_entries = {make_hook_succeeded(hk1_disp)};
    attach_same_gen_lineage(p12, *p11.run_lineage);
    publish_checked(store, owner, p11.journal_record.id, p12);
    hids.push_back(p12.run_lineage->id());

    return {std::string(run_id), p3.run_lineage->lineage_id(), 1, std::move(hids), {}};
}

// Publishes a closed child relation with 1 or >1 completed/cancelled children + finished parent.
inline std::vector<ReadCoordinates> populate_closed_relation_family(SyncProgramTransitionStore& store,
                                                                    std::string_view owner,
                                                                    std::string_view parent_id,
                                                                    const std::vector<std::string>& child_ids) {
    const RunBudget parent_budget = make_budget(0, 1, child_ids.size() + 1);
    const RunBudget child_grant{1000, 100, 100, 1, 10, 10, 0, 0, 0};
    auto            p_cur = make_start(owner, parent_id, parent_budget, 10);
    attach_initial_lineage(p_cur);
    publish_checked(store, owner, {}, p_cur);
    const std::string p_head = p_cur.journal_record.id;

    std::vector<ReadCoordinates> coords;
    for (std::size_t i = 0; i < child_ids.size(); ++i) {
        const auto& cid = child_ids[i];
        ProgramChildRecord child_rec{
            cid, digest('7'), "link-" + cid,
            ProgramPersistedInvocation{{{"run", cid}}, child_grant, "trace-" + cid, std::string(parent_id), 1},
            ProgramChildState::Dispatched, std::nullopt, 0};

        auto c_start = make_start(owner, cid, child_grant, 20 + static_cast<std::int64_t>(i * 10),
                                  digest('5'), digest('6'), false, parent_id, 1);
        c_start.child_relations        = ProgramChildRelationPart{};
        c_start.child_relations->spawn = ProgramChildRelationSpawn{std::string(parent_id), 1, child_rec};
        publish_checked(store, owner, {}, c_start);

        const auto         st         = (i % 2 == 1) ? ContinuationState::Cancelled : ContinuationState::Completed;
        auto               c_end      = make_terminal_next(c_start, 25 + static_cast<std::int64_t>(i * 10), st, false);
        ProgramChildRecord done_child = child_rec;
        done_child.state              = (st == ContinuationState::Cancelled) ? ProgramChildState::Cancelled
                                                                             : ProgramChildState::Completed;
        done_child.terminal_result    = *c_end.run_record.terminal_result();
        c_end.child_relations         = ProgramChildRelationPart{};
        c_end.child_relations->completion = ProgramChildRelationCompletion{std::string(parent_id), 1, 1, done_child};
        publish_checked(store, owner, c_start.journal_record.id, c_end);

        coords.push_back({cid, {}, 0, {}, {}});
    }

    auto p_end = make_terminal_next(p_cur, 100, ContinuationState::Completed, true);
    publish_checked(store, owner, p_head, p_end);

    coords.insert(coords.begin(), {std::string(parent_id), p_cur.run_lineage->lineage_id(), 1,
                                   {p_cur.run_lineage->id(), p_end.run_lineage->id()}, child_ids});
    return coords;
}

// Publishes source Interrupted -> fork while Interrupted -> resume & finish source -> recorded replay from finished source.
inline std::vector<ReadCoordinates> populate_fork_and_replay_chain(SyncProgramTransitionStore& store,
                                                                   std::string_view owner,
                                                                   std::string_view src_id,
                                                                   std::string_view fork_id,
                                                                   std::string_view replay_id) {
    const auto b     = make_budget();
    auto       src_1 = make_start(owner, src_id, b, 10);
    attach_initial_lineage(src_1);
    const auto src_ctx        = make_context(src_id, 1, std::nullopt, "src-ctx");
    src_1.context_publication = src_ctx;
    publish_checked(store, owner, {}, src_1);

    // Seq 2 (Interrupted): awaiting ef_fork
    const auto cp_int  = make_checkpoint(src_id, "cp-fork");
    const auto ef_fork = make_pending_effect("fk-c1", "fk-ef1", 1);
    auto       j_src2  = ProgramJournalRecord::create(
        {src_1.journal_record.id, std::string(src_id), digest('1'), digest('2'), 2,
         {"root", ContinuationState::Interrupted, 1}, b, {}, cp_int, 20});
    ProgramResultData res2;
    res2.status             = ProgramTerminalStatus::Interrupted;
    res2.run_id             = std::string(src_id);
    res2.program_version_id = digest('1');
    res2.bundle_id          = digest('2');
    res2.attempt            = 1;
    res2.remaining_budget   = b;
    res2.checkpoint         = cp_int;
    res2.interrupt          = ProgramInterrupt{"main", ef_fork.core_interrupt_value(), std::nullopt, ef_fork};
    auto d_src2             = copy_run_data(src_1.run_record);
    d_src2.continuation     = j_src2.continuation;
    d_src2.journal_head     = j_src2.id;
    d_src2.exact_checkpoint = cp_int;
    d_src2.pending_effect   = ef_fork;
    d_src2.terminal_result  = ProgramResult::create(std::move(res2));
    d_src2.event_sequence   = 2;
    d_src2.effect_sequence  = 1;
    d_src2.updated_at_ms    = 20;
    ProgramTransitionPublication src_2{
        ProgramRunRecord::create(std::move(d_src2)),
        std::move(j_src2),
        {make_event(src_id, 2, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 20)},
        {{1, ef_fork}}};
    attach_same_gen_lineage(src_2, *src_1.run_lineage);
    publish_checked(store, owner, src_1.journal_record.id, src_2);

    // Fork from Interrupted source (allocates partial budget; max_concurrency kept as limit)
    const RunBudget fork_b{4000, 400, 400, 2, 40, 40, 0, 0, 0};
    auto            fk_1 = make_start(owner, fork_id, fork_b, 30, digest('1'), digest('2'), true);
    auto            fk_d = copy_run_data(fk_1.run_record);
    fk_d.pending_effect                 = consume_pending_effect(ef_fork, 1, 30);
    fk_d.fork_source_run_id             = std::string(src_id);
    fk_d.fork_source_program_version_id = digest('1');
    fk_d.fork_source_checkpoint_id      = cp_int.checkpoint_id;
    fk_d.fork_receipt                   = ForkCompatibilityReceipt(
        ForkCompatibilityReceiptData{std::string(owner), std::string(src_id), digest('1'), cp_int.checkpoint_id,
                                     digest('1'), ForkCompatibilityStatus::Compatible, {}})
                                            .with_initial_resume_binding(ef_fork.call_id(), json{{"ok", 1}});
    fk_1.run_record = ProgramRunRecord::create(std::move(fk_d));
    attach_initial_lineage(fk_1);
    fk_1.context_publication = clone_context_for_run(src_ctx, fork_id);

    const auto& src_lin_now = *src_2.run_lineage;
    RunBudget   src_rem     = src_lin_now.remaining_budget();
    src_rem.wall_time_ms -= fork_b.wall_time_ms;
    src_rem.model_tokens -= fork_b.model_tokens;
    src_rem.monetary_microunits -= fork_b.monetary_microunits;
    src_rem.max_program_operations -= fork_b.max_program_operations;
    src_rem.max_core_steps -= fork_b.max_core_steps;
    fk_1.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        src_lin_now.owner_scope(), src_lin_now.lineage_id(), src_lin_now.root_run_id(),
        src_lin_now.active_generation(), src_lin_now.active_generation_id(), src_lin_now.active_run_record_id(),
        src_lin_now.active_journal_head(), src_rem, src_lin_now.inflight_reservation(), src_lin_now.id(),
        src_lin_now.created_at_ms(), 30, src_lin_now.committed_descendant_budget()});
    publish_checked(store, owner, {}, fk_1);

    auto fk_2 = make_terminal_next(fk_1, 40, ContinuationState::Completed, true);
    publish_checked(store, owner, fk_1.journal_record.id, fk_2);

    // Resume source (Running, attempt=2) and finish it (Completed, with provider budget authority)
    auto j_src3 = ProgramJournalRecord::create(
        {src_2.journal_record.id, std::string(src_id), digest('1'), digest('2'), 3,
         {"root", ContinuationState::Running, 2}, src_rem, {}, cp_int, 45});
    auto d_src3             = copy_run_data(src_2.run_record);
    d_src3.continuation     = j_src3.continuation;
    d_src3.remaining_budget = src_rem;
    d_src3.journal_head     = j_src3.id;
    d_src3.pending_effect   = consume_pending_effect(ef_fork, 1, 45);
    d_src3.terminal_result.reset();
    d_src3.updated_at_ms = 45;
    ProgramTransitionPublication src_3{ProgramRunRecord::create(std::move(d_src3)), std::move(j_src3), {}, {}};
    attach_same_gen_lineage(src_3, *fk_1.fork_source_lineage);
    publish_checked(store, owner, src_2.journal_record.id, src_3);

    auto src_4 = make_terminal_next(src_3, 50, ContinuationState::Completed, true, true);
    publish_checked(store, owner, src_3.journal_record.id, src_4);

    // Recorded replay from finished source (claims src_4's entire remaining budget)
    const RunBudget rep_b = src_4.run_lineage->remaining_budget();
    auto            rp_1  = make_start(owner, replay_id, rep_b, 60);
    auto            rp_d  = copy_run_data(rp_1.run_record);
    rp_d.invocation.input                 = src_4.run_record.invocation().input;
    rp_d.invocation.budget                = src_4.run_record.invocation().budget;
    rp_d.recorded_binding_set_fingerprint = digest('f');
    rp_1.run_record                       = ProgramRunRecord::create(std::move(rp_d));
    attach_initial_lineage(rp_1);
    rp_1.context_publication    = clone_context_for_run(src_ctx, replay_id);
    rp_1.recorded_replay_source = ProgramRecordedReplaySource{
        src_4.run_record.run_id(), src_4.run_record.id(), src_4.run_record.journal_head(),
        src_4.run_lineage->id()};
    rp_1.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        src_4.run_lineage->owner_scope(), src_4.run_lineage->lineage_id(), src_4.run_lineage->root_run_id(),
        src_4.run_lineage->active_generation(), src_4.run_lineage->active_generation_id(),
        src_4.run_lineage->active_run_record_id(), src_4.run_lineage->active_journal_head(), RunBudget{},
        src_4.run_lineage->inflight_reservation(), src_4.run_lineage->id(), src_4.run_lineage->created_at_ms(), 60,
        src_4.run_lineage->committed_descendant_budget()});
    publish_checked(store, owner, {}, rp_1);

    auto rp_2 = make_terminal_next(rp_1, 70, ContinuationState::Completed, true);
    publish_checked(store, owner, rp_1.journal_record.id, rp_2);

    return {
        {std::string(src_id),
         src_4.run_lineage->lineage_id(),
         1,
         {src_1.run_lineage->id(), src_2.run_lineage->id(), fk_1.fork_source_lineage->id(),
          src_3.run_lineage->id(), src_4.run_lineage->id(), rp_1.recorded_replay_source_lineage->id()},
         {}},
        {std::string(fork_id), fk_1.run_lineage->lineage_id(), 1, {fk_1.run_lineage->id(), fk_2.run_lineage->id()}, {}},
        {std::string(replay_id),
         rp_1.run_lineage->lineage_id(),
         1,
         {rp_1.run_lineage->id(), rp_2.run_lineage->id()},
         {}},
    };
}

// Verifies post-reencode native v3 fork rejection against a Completed source run and native v3 recorded replay
// referencing an already-reencoded finished source run.
inline void verify_post_reencode_native_v3_fork_and_replay(SyncProgramTransitionStore& store, std::string_view owner,
                                                           std::string_view reencoded_source_run_id,
                                                           std::string_view new_fork_id,
                                                           std::string_view new_replay_id) {
    const auto src_run = store.load_sync(owner, reencoded_source_run_id);
    ASSERT_TRUE(src_run.has_value());
    const auto src_lin = store.load_run_lineage_sync(owner, reencoded_source_run_id);
    ASSERT_TRUE(src_lin.has_value());
    const auto src_contexts = store.load_context_publications_sync(owner, reencoded_source_run_id);

    const RunBudget fork_b{1000, 100, 100, 1, 10, 10, 0, 0, 0};
    auto            fk_1 = make_start(owner, new_fork_id, fork_b, 200, digest('1'), digest('2'), true);
    auto            fk_d = copy_run_data(fk_1.run_record);
    const std::string src_cp_id =
        src_run->exact_checkpoint() ? src_run->exact_checkpoint()->checkpoint_id : std::string("cp-1");
    fk_d.fork_source_run_id             = std::string(reencoded_source_run_id);
    fk_d.fork_source_program_version_id = digest('1');
    fk_d.fork_source_checkpoint_id      = src_cp_id;
    fk_d.fork_receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
        std::string(owner), std::string(reencoded_source_run_id), digest('1'), src_cp_id, digest('1'),
        ForkCompatibilityStatus::Compatible, {}})
                            .with_initial_resume_binding(std::nullopt, json::object());
    fk_1.run_record = ProgramRunRecord::create(std::move(fk_d));
    attach_initial_lineage(fk_1);
    if (!src_contexts.empty()) fk_1.context_publication = clone_context_for_run(src_contexts.back(), new_fork_id);

    RunBudget rem = src_lin->remaining_budget();
    rem.wall_time_ms -= fork_b.wall_time_ms;
    rem.model_tokens -= fork_b.model_tokens;
    rem.monetary_microunits -= fork_b.monetary_microunits;
    rem.max_program_operations -= fork_b.max_program_operations;
    rem.max_core_steps -= fork_b.max_core_steps;
    fk_1.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        src_lin->owner_scope(), src_lin->lineage_id(), src_lin->root_run_id(), src_lin->active_generation(),
        src_lin->active_generation_id(), src_lin->active_run_record_id(), src_lin->active_journal_head(), rem,
        src_lin->inflight_reservation(), src_lin->id(), src_lin->created_at_ms(), 200,
        src_lin->committed_descendant_budget()});
    ASSERT_EQ(store.compare_publish_sync(owner, {}, 1, fk_1), ProgramTransitionPublishResult::Conflict);

    const RunBudget rep_b = src_lin->remaining_budget();
    auto            rp_1  = make_start(owner, new_replay_id, rep_b, 210);
    auto            rp_d  = copy_run_data(rp_1.run_record);
    rp_d.invocation.input                 = src_run->invocation().input;
    rp_d.invocation.budget                = src_run->invocation().budget;
    rp_d.recorded_binding_set_fingerprint = digest('f');
    rp_1.run_record                       = ProgramRunRecord::create(std::move(rp_d));
    attach_initial_lineage(rp_1);
    if (!src_contexts.empty()) rp_1.context_publication = clone_context_for_run(src_contexts.back(), new_replay_id);
    rp_1.recorded_replay_source = ProgramRecordedReplaySource{
        src_run->run_id(), src_run->id(), src_run->journal_head(), src_lin->id()};
    rp_1.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        src_lin->owner_scope(), src_lin->lineage_id(), src_lin->root_run_id(), src_lin->active_generation(),
        src_lin->active_generation_id(), src_lin->active_run_record_id(), src_lin->active_journal_head(), RunBudget{},
        src_lin->inflight_reservation(), src_lin->id(), src_lin->created_at_ms(), 210,
        src_lin->committed_descendant_budget()});
    ASSERT_EQ(store.compare_publish_sync(owner, {}, 1, rp_1), ProgramTransitionPublishResult::Published);

    EXPECT_FALSE(store.load_sync(owner, new_fork_id).has_value());
    EXPECT_TRUE(store.load_sync(owner, new_replay_id).has_value());
    const auto updated_src_lin = store.load_run_lineage_sync(owner, reencoded_source_run_id);
    ASSERT_TRUE(updated_src_lin.has_value());
    EXPECT_EQ(updated_src_lin->id(), rp_1.recorded_replay_source_lineage->id());
}

}  // namespace neograph::program::v3_reencode_test

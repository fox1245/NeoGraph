// Planning and reading behaviours of the v3 in-memory writer and reader (memory_v3_codec.h) that the other codec tests do
// not pin: what the planner refuses when the layout moved between validation and planning, what the reader compares
// between a stored segment and its columns and index rows, and the limits of the stream and the configuration. The typed
// values are built as test_memory_v3_codec.cpp builds them.

#include <limits>

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif


#include "fixtures/record_v3_cases.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"
#include "transition_validator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

using namespace record_v3;
using neograph::json;

constexpr const char* kOwner = "owner-a";  // the owner of every run the tests build, except the fixtures' own

// ---------------------------------------------------------------------------------------------------------------------
// Builders of the typed values. They follow tests/test_program_transition_store.cpp, with the run id as a parameter.
// ---------------------------------------------------------------------------------------------------------------------

std::string digest(char c) { return "sha256:" + std::string(64, c); }

RunBudget parent_budget() { return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8}; }
RunBudget child_grant() { return {100, 10, 10, 1, 10, 10, 2, 2, 3}; }  // a child that can have children of its own
RunBudget leaf_grant() { return {100, 10, 10, 1, 5, 5, 0, 0, 0}; }
RunBudget solo_budget() { return {1000, 100, 100, 1, 1, 10, 0, 0, 0}; }

CoreCheckpointIdentity checkpoint_of(const std::string& run_id) {
    return {"main", digest('4'), program_root_core_thread_id(run_id, digest('4')), "checkpoint-1", 1};
}

ProgramEvent make_event(const std::string& run_id, std::uint64_t sequence, ProgramEventKind kind,
                        ProgramEventPayload payload, std::int64_t time, std::uint64_t attempt = 1) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = time;
    value.run_id             = run_id;
    value.program_version_id = digest('1');
    value.bundle_id          = digest('2');
    value.operation_id       = "root";
    value.core_generation_id = digest('4');
    value.core_run_id        = program_root_core_thread_id(run_id, digest('4'));
    value.trace_id           = "trace-" + run_id;
    value.kind               = kind;
    value.payload            = std::move(payload);
    value.attempt            = attempt;
    return ProgramEvent::create(std::move(value));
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

// The first publication of a run: a root run, or a child of `parent_id` at `depth`.
ProgramTransitionPublication first_pub(const std::string& run_id, const RunBudget& granted, std::int64_t time,
                                       const std::string& parent_id = {}, std::uint32_t depth = 0) {
    auto journal = ProgramJournalRecord::create({{}, run_id, digest('1'), digest('2'), 1,
                                                 {"root", ContinuationState::Running, 1}, granted, {}, std::nullopt,
                                                 time});
    RunInvocation invocation;
    invocation.owner_scope        = kOwner;
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = digest('1');
    invocation.run_id             = run_id;
    invocation.parent_run_id      = parent_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = kOwner;
    data.run_id              = run_id;
    data.program_version_id  = digest('1');
    data.bundle_id           = digest('2');
    data.binding_fingerprint = digest('3');
    data.invocation          = std::move(invocation);
    data.child_depth         = depth;
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));
    return {std::move(run), std::move(journal),
            {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)}, {}};
}

// The publication after `previous` that changes nothing but the journal head.
ProgramTransitionPublication next_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& prev = previous.run_record;
    auto journal = ProgramJournalRecord::create({previous.journal_record.id, prev.run_id(), digest('1'), digest('2'),
                                                 previous.journal_record.sequence + 1,
                                                 prev.continuation(), prev.remaining_budget(),
                                                 previous.journal_record.inflight_reservation,
                                                 previous.journal_record.core_checkpoint, time});
    auto data          = copy_run_record_data(prev);
    data.journal_head  = journal.id;
    data.updated_at_ms = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

ProgramResult completed_result(const std::string& run_id, const RunBudget& remaining) {
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Completed;
    data.run_id             = run_id;
    data.program_version_id = digest('1');
    data.bundle_id          = digest('2');
    data.attempt            = 1;
    data.output             = {{"ok", true}};
    data.remaining_budget   = remaining;
    data.checkpoint         = checkpoint_of(run_id);
    return ProgramResult::create(std::move(data));
}

// The publication that ends the run Completed.
ProgramTransitionPublication terminal_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& prev = previous.run_record;
    const auto  cp   = checkpoint_of(prev.run_id());
    auto journal = ProgramJournalRecord::create({previous.journal_record.id, prev.run_id(), digest('1'), digest('2'),
                                                 previous.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Completed, 1}, prev.remaining_budget(), {},
                                                 cp, time});
    auto data              = copy_run_record_data(prev);
    data.continuation      = journal.continuation;
    data.exact_checkpoint  = cp;
    data.terminal_result   = completed_result(prev.run_id(), prev.remaining_budget());
    data.journal_head      = journal.id;
    data.event_sequence    = prev.event_sequence() + 1;
    data.updated_at_ms     = time;
    const auto sequence    = data.event_sequence;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal),
            {make_event(prev.run_id(), sequence, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Completed}, time)},
            {}};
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

// The run stops on an effect: an Interrupted result, the pending effect and its outbox entry.
ProgramTransitionPublication interrupted_effect_pub(const ProgramTransitionPublication& start) {
    const auto& prev    = start.run_record;
    const auto  kept    = prev.remaining_budget();
    auto        pending = pending_effect();
    const auto  cp      = checkpoint_of(prev.run_id());
    auto journal = ProgramJournalRecord::create({start.journal_record.id, prev.run_id(), digest('1'), digest('2'),
                                                 start.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Interrupted, 1}, kept, {}, cp, 20});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = prev.run_id();
    result_data.program_version_id = digest('1');
    result_data.bundle_id          = digest('2');
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = kept;
    result_data.checkpoint         = cp;
    result_data.interrupt = ProgramInterrupt{"main", pending.core_interrupt_value(), std::nullopt, pending};

    auto data              = copy_run_record_data(prev);
    data.continuation      = journal.continuation;
    data.exact_checkpoint  = cp;
    data.pending_effect    = pending;
    data.terminal_result   = ProgramResult::create(std::move(result_data));
    data.journal_head      = journal.id;
    data.event_sequence    = prev.event_sequence() + 1;
    data.effect_sequence   = prev.effect_sequence() + 1;
    data.updated_at_ms     = 20;
    const auto sequence    = data.event_sequence;
    const auto effect_seq  = data.effect_sequence;
    return {ProgramRunRecord::create(std::move(data)), journal,
            {make_event(prev.run_id(), sequence, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 20)},
            {{effect_seq, std::move(pending)}}};
}

// The run stays Interrupted by the same result: its run record keeps the terminal result and the journal moves on.
ProgramTransitionPublication retained_result_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    return next_pub(previous, time);
}

// The lease a run takes at the time of its record: it ends when the run's wall time does.
ProgramExecutionLease lease_for(const ProgramTransitionPublication& publication, std::string holder_id) {
    const auto& run = publication.run_record;
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(), "main",
        digest('4'), program_root_core_thread_id(run.run_id(), digest('4')), std::move(holder_id), run.updated_at_ms(),
        run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

ProgramJavaScriptCommandJournalEntry command_for(const std::string&, std::uint64_t sequence) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('2'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        std::nullopt});
}

void attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

// The next head of a lineage for a publication of the run `publication` belongs to.
ProgramRunLineage next_lineage_head(const ProgramTransitionPublication& publication, const ProgramRunLineage& previous) {
    const auto& run = publication.run_record;
    return ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), previous.active_generation(),
        previous.active_generation_id(), run.id(), run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(), run.updated_at_ms()});
}

void attach_same_generation_lineage(ProgramTransitionPublication& publication, const ProgramRunLineage& previous) {
    publication.run_generation.reset();
    publication.run_lineage = next_lineage_head(publication, previous);
}

void attach_successor_lineage(ProgramTransitionPublication& publication, const ProgramRunLineage& previous) {
    const auto& run = publication.run_record;
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), previous.lineage_id(), previous.active_generation() + 1, run.run_id(),
        run.program_version_id(), run.bundle_id(), run.id(), run.journal_head(), previous.active_generation_id(),
        run.created_at_ms()});
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), generation.generation(), generation.id(),
        run.id(), run.journal_head(), publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
}

// A debited head of a lineage another run's publication writes (a fork's or a replay's source).
ProgramRunLineage debited_head(const ProgramRunLineage& previous, std::int64_t time) {
    return ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(), previous.active_generation(),
        previous.active_generation_id(), previous.active_run_record_id(), previous.active_journal_head(),
        previous.remaining_budget(), previous.inflight_reservation(), previous.id(), previous.created_at_ms(), time});
}

ProgramChildRecord child_record(const std::string& id, const RunBudget& grant, const std::string& parent,
                                std::uint32_t depth, ProgramChildState state) {
    return ProgramChildRecord{id, digest('7'), "link-receipt",
                              ProgramPersistedInvocation{{{"child", true}}, grant, "trace-" + id, parent, depth}, state};
}

// ---------------------------------------------------------------------------------------------------------------------
// The typed state the validator reads, and a TransitionReads over it.
// ---------------------------------------------------------------------------------------------------------------------

struct Typed {
    std::map<std::string, ProgramRunRecord, std::less<>>                          runs;
    std::map<std::string, ProgramJournalRecord, std::less<>>                      journals;
    std::map<std::string, std::string, std::less<>>                               bytes;
    std::map<std::string, std::string, std::less<>>                               lineage_of_run;
    std::map<std::string, ProgramRunLineage, std::less<>>                         lineages;
    std::map<std::pair<std::string, std::uint64_t>, ProgramRunGeneration>         generations;
    std::map<std::string, ProgramChildRelationHead, std::less<>>                  heads;
    std::map<std::pair<std::string, std::string>, ProgramChildRelation>           rows;
    std::map<std::string, ProgramExecutionLease, std::less<>>                     leases;
    std::map<std::string, std::set<std::string>, std::less<>>                     effects;
    std::map<std::string, ProgramJavaScriptCommandJournalEntry, std::less<>>      last_command;
};

class ScenarioReads final : public transition::TransitionReads {
public:
    explicit ScenarioReads(const Typed& typed) : typed_(typed) {}
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view, std::string_view) override {
        return std::nullopt;
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        const auto found = typed_.effects.find(run_id);
        return found != typed_.effects.end() && found->second.count(std::string(effect_id)) != 0;
    }
    transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view) override {
        return transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            std::vector<ProgramJavaScriptCommandJournalEntry>{});
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        const auto found = typed_.last_command.find(run_id);
        if (found == typed_.last_command.end()) return std::nullopt;
        return found->second;
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
        const auto found = typed_.runs.find(run_id);
        if (found == typed_.runs.end()) return std::nullopt;
        return found->second;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        const auto found = typed_.lineages.find(lineage_id);
        if (found == typed_.lineages.end()) return std::nullopt;
        return found->second;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override {
        const auto found = typed_.generations.find({std::string(lineage_id), ordinal});
        if (found == typed_.generations.end()) return std::nullopt;
        return found->second;
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto found = typed_.lineage_of_run.find(run_id);
        if (found == typed_.lineage_of_run.end()) return std::nullopt;
        return found->second;
    }
    transition::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view) override {
        return transition::Borrowed<std::vector<ProgramContextPublication>>(std::vector<ProgramContextPublication>{});
    }
    transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view) override {
        return transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(std::vector<ProgramChildSynthesisRecord>{});
    }
    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view, const ProgramRunRecord&) override {
        return transition::Borrowed<std::vector<HookOutboxEntry>>(std::vector<HookOutboxEntry>{});
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        const auto found = typed_.journals.find(run_id);
        if (found == typed_.journals.end()) return std::nullopt;
        return found->second;
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock) override {
        const auto found = typed_.heads.find(parent_run_id);
        if (found == typed_.heads.end()) return std::nullopt;
        return found->second;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id,
                                                     Lock) override {
        const auto found = typed_.rows.find({std::string(parent_run_id), std::string(child_run_id)});
        if (found == typed_.rows.end()) return std::nullopt;
        return found->second;
    }

private:
    const Typed& typed_;
};

void must(bool condition, const std::string& what) {
    if (!condition) throw std::runtime_error(what);
}

// The cause of a refusal is asserted by its type and its reason, never by its message or by a base class.
template <typename Fn>
void expect_write_refused(RefusalReason expected, Fn&& fn) {
    try {
        fn();
        ADD_FAILURE() << "the transaction was not refused";
    } catch (const WriteRefused& error) {
        EXPECT_EQ(error.reason(), expected) << error.what();
    }
}

template <typename Read>
std::optional<CorruptReason> corruption_of(Read&& read) {
    try {
        read();
        return std::nullopt;
    } catch (const StoredSegmentCorrupt& error) {
        return error.reason();
    }
}

template <typename Read>
std::optional<RecordV3ErrorCode> decode_refusal_of(Read&& read) {
    try {
        read();
        return std::nullopt;
    } catch (const RecordV3Error& error) {
        return error.code();
    }
}

record_v3::Configuration config_with_k(std::uint64_t k) {
    auto configuration            = schema_data().configuration;
    configuration.restart_frame_k = static_cast<std::int64_t>(k);
    return configuration;
}

struct World {
    explicit World(std::uint64_t frame_k) : k(frame_k), codec(config_with_k(frame_k)), layout(LayoutOptions{3}) {}
    std::uint64_t  k;
    MemoryV3Codec  codec;
    MemoryV3Layout layout;
    Typed          typed;
    std::string    scope = kOwner;

    [[nodiscard]] std::uint64_t owner() const { return *layout.find_owner(scope); }
    [[nodiscard]] std::uint64_t run(const std::string& id) const { return *layout.find_run(owner(), id); }
    [[nodiscard]] std::uint64_t lineage(const std::string& id) const { return *layout.find_lineage(owner(), id); }
    [[nodiscard]] RelationSubject relation(const std::string& parent_id) const { return RelationSubject{run(parent_id)}; }
};

std::vector<TransactionPeer> sorted(std::vector<TransactionPeer> peers) {
    std::sort(peers.begin(), peers.end(), [](const TransactionPeer& a, const TransactionPeer& b) {
        return std::tie(a.kind, a.subject, a.sequence) < std::tie(b.kind, b.subject, b.sequence);
    });
    return peers;
}

// ---------------------------------------------------------------------------------------------------------------------

std::string kind_text(StreamKind kind) {
    switch (kind) {
        case StreamKind::Run: return "run";
        case StreamKind::Relation: return "relation";
        case StreamKind::Lineage: return "lineage";
        case StreamKind::CoreThread: return "core";
    }
    return "?";
}

struct PublishOptions {
    std::optional<ProgramExecutionLease> expected_lease;
    std::optional<ProgramExecutionLease> next_lease;
    std::optional<GraphMigrationCapsule> capsule;
    bool                                 validate = true;
};

struct PreparedPublication {
    ProgramTransitionPublication                    pub;
    std::string                                     bytes;
    std::string                                     owner_scope;
    std::string                                     expected_head;
    transition::TransitionPlan                      plan;
    PublishOptions                                  options;
    std::unique_ptr<transition::TransitionRequest>  request;
    std::optional<ProgramChildRelationHead>         parent_before;
    std::optional<ProgramChildRelationHead>         own_before;
    bool                                            validated = false;

    explicit PreparedPublication(ProgramTransitionPublication publication) : pub(std::move(publication)) {}
    [[nodiscard]] PublicationWrite write() const { return PublicationWrite{*request, plan, parent_before, own_before}; }
};

std::optional<ProgramChildRelationHead> head_before(const Typed& typed, const std::optional<ProgramChildRelationHead>& next) {
    if (!next) return std::nullopt;
    const auto found = typed.heads.find(next->data().parent_run_id);
    if (found == typed.heads.end()) return std::nullopt;
    return found->second;
}

std::unique_ptr<PreparedPublication> prepare(World& world, const ProgramTransitionPublication& publication,
                                             PublishOptions options = {}) {
    auto prepared = std::make_unique<PreparedPublication>(publication);
    prepared->options = std::move(options);
    const std::string run_id = prepared->pub.run_record.run_id();
    prepared->bytes          = prepared->pub.serialize_canonical();
    prepared->owner_scope    = prepared->pub.run_record.owner_scope();
    const auto current       = world.typed.runs.find(run_id);
    if (current != world.typed.runs.end()) prepared->expected_head = world.typed.journals.at(run_id).id;
    const std::uint64_t fence = prepared->pub.run_record.continuation().fence;
    const ProgramExecutionLease* expected = prepared->options.expected_lease ? &*prepared->options.expected_lease : nullptr;
    const ProgramExecutionLease* next     = prepared->options.next_lease ? &*prepared->options.next_lease : nullptr;
    const GraphMigrationCapsule* capsule  = prepared->options.capsule ? &*prepared->options.capsule : nullptr;
    prepared->request = std::make_unique<transition::TransitionRequest>(transition::TransitionRequest{
        prepared->owner_scope, prepared->expected_head, fence, prepared->pub, prepared->bytes, nullptr, capsule, expected,
        next, true});
    if (prepared->options.validate) {
        const auto checked = transition::prepare_transition(prepared->owner_scope, prepared->expected_head, fence, prepared->pub, nullptr,
                                                            capsule, expected, next);
        must(checked.has_value() && *checked == prepared->bytes, "prepare_transition refused " + run_id);
        std::optional<transition::CurrentHead> head;
        std::optional<MigrationPlan>           no_plan;
        if (current != world.typed.runs.end()) {
            head.emplace(transition::CurrentHead{current->second, world.typed.journals.at(run_id), no_plan,
                                                 world.typed.bytes.at(run_id)});
        }
        const auto lease = world.typed.leases.find(run_id);
        ScenarioReads reads(world.typed);
        const auto verdict = transition::validate_transition(*prepared->request, head ? &*head : nullptr,
                                                             lease == world.typed.leases.end() ? nullptr : &lease->second,
                                                             reads, prepared->plan);
        must(verdict == transition::TransitionVerdict::Proceed, "the validator did not accept the publication of " + run_id);
        prepared->validated = true;
    }
    prepared->parent_before = head_before(world.typed, prepared->plan.relation_head);
    prepared->own_before    = head_before(world.typed, prepared->plan.closed_relation_head);
    return prepared;
}

void record_typed(Typed& typed, const PreparedPublication& prepared) {
    const auto& pub    = prepared.pub;
    const auto  run_id = pub.run_record.run_id();
    typed.runs.insert_or_assign(run_id, pub.run_record);
    typed.journals.insert_or_assign(run_id, pub.journal_record);
    typed.bytes.insert_or_assign(run_id, prepared.bytes);
    if (pub.run_lineage) {
        typed.lineage_of_run.insert_or_assign(run_id, pub.run_lineage->lineage_id());
        typed.lineages.insert_or_assign(pub.run_lineage->lineage_id(), *pub.run_lineage);
    }
    if (pub.run_generation) {
        typed.generations.insert_or_assign({pub.run_generation->lineage_id(), pub.run_generation->generation()},
                                           *pub.run_generation);
    }
    if (pub.fork_source_lineage) typed.lineages.insert_or_assign(pub.fork_source_lineage->lineage_id(), *pub.fork_source_lineage);
    if (pub.recorded_replay_source_lineage) {
        typed.lineages.insert_or_assign(pub.recorded_replay_source_lineage->lineage_id(),
                                        *pub.recorded_replay_source_lineage);
    }
    for (const auto& effect : pub.effects) typed.effects[run_id].insert(effect.effect().effect_id());
    if (!pub.commands.empty()) typed.last_command.insert_or_assign(run_id, pub.commands.back());
    if (prepared.plan.relation_row && prepared.plan.relation_head) {
        typed.heads.insert_or_assign(prepared.plan.relation_head->data().parent_run_id, *prepared.plan.relation_head);
        typed.rows.insert_or_assign({prepared.plan.relation_row->parent_run_id(), prepared.plan.relation_row->child_run_id()},
                                    *prepared.plan.relation_row);
    }
    if (prepared.plan.closed_relation_head) {
        typed.heads.insert_or_assign(prepared.plan.closed_relation_head->data().parent_run_id,
                                     *prepared.plan.closed_relation_head);
    }
    if (prepared.options.next_lease) {
        typed.leases.insert_or_assign(run_id, *prepared.options.next_lease);
    } else if (prepared.options.expected_lease) {
        typed.leases.erase(run_id);
    }
}

std::vector<const PlannedSegment*> segments_of(const WritePlan& plan, StreamKind kind) {
    std::vector<const PlannedSegment*> out;
    for (const PlannedSegment& segment : plan.segments) {
        if (segment.key.kind == kind) out.push_back(&segment);
    }
    return out;
}

void stage_and_commit(World& world, Stage& stage, const WritePlan& plan) {
    MemoryV3Codec::apply_write_plan(stage, plan);
    const StageVerdict verdict = stage.check();
    must(verdict.ok(), "the layout refused the stage: " + verdict.detail);
    must(stage.commit(), "the stage did not commit");
    (void)world;
}



// Every (format, own id) of a stream appears once, except a reference-only record, which a frame may restate once.
std::vector<std::string> duplicate_entries(const World& world, StreamKind kind, std::uint64_t subject) {
    StreamSnapshotSource source = world.layout.capture({StreamId{kind, subject}});
    const auto           head = source.head_sequence(kind, subject);
    std::vector<std::string> duplicates;
    if (!head) return duplicates;
    const StreamReadEnv env = world.codec.read_env();
    StreamReplay        replay(env, source, kind, subject, *head);
    std::map<std::pair<std::uint64_t, std::string>, std::vector<std::uint64_t>> frames;  // (code, id) -> frame starts
    while (std::optional<ReplayedSegment> next = replay.next()) {
        const std::uint64_t frame = next->sequence - next->header.index_in_frame;
        for (const SegmentEntry& entry : next->entries) {
            if (!entry.own_id) continue;
            frames[{entry.format_code, *entry.own_id}].push_back(frame);
        }
    }
    for (const auto& [id, starts] : frames) {
        const FormatEntry* format = find_format_code(static_cast<std::uint32_t>(id.first));
        const std::string  name   = format != nullptr ? std::string(format->format) : "?";
        std::set<std::uint64_t> seen;
        for (const std::uint64_t frame : starts) {
            const bool repeated = !seen.insert(frame).second;
            if (repeated || (starts.size() > 1 && format != nullptr && !format->reference_only)) {
                duplicates.push_back(name + " in the " + kind_text(kind) + " stream " + std::to_string(subject));
                break;
            }
        }
    }
    return duplicates;
}

ProgramTransitionPublication with_run_data(ProgramTransitionPublication publication,
                                           const std::function<void(ProgramRunRecordData&)>& edit) {
    auto data = copy_run_record_data(publication.run_record);
    edit(data);
    publication.run_record = ProgramRunRecord::create(std::move(data));
    return publication;
}

PublishOptions unchecked() {
    PublishOptions options;
    options.validate = false;
    return options;
}

ProgramJavaScriptCommandJournalEntry await_for(std::uint64_t sequence) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('2'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        std::nullopt, std::nullopt, json{{"root.await.1", 1700000000000LL}}});
}

// The publication that keeps `lease`: a command increment of a run that records a binding set.
ProgramTransitionPublication keeping(const ProgramTransitionPublication& previous, std::int64_t time, std::uint64_t command) {
    auto pub     = next_pub(previous, time);
    pub.commands = {command == 1 ? command_for("run-1", 1) : await_for(command)};
    return pub;
}
PublishOptions keeps(const ProgramExecutionLease& lease) {
    PublishOptions options = unchecked();
    options.expected_lease = lease;
    options.next_lease     = lease;
    return options;
}
ProgramTransitionPublication recording_start() {
    return with_run_data(first_pub("run-1", solo_budget(), 10), [](ProgramRunRecordData& data) {
        data.recorded_binding_set_fingerprint = digest('4');
    });
}

// ---------------------------------------------------------------------------------------------------------------------
// Helpers of this file.
// ---------------------------------------------------------------------------------------------------------------------

// What became of a transaction that was planned, staged, checked and committed in turn.
enum class Attempt { Committed, PlanRefused, StageRefused, CommitDeclined };

std::ostream& operator<<(std::ostream& out, Attempt attempt) {
    switch (attempt) {
        case Attempt::Committed: return out << "committed";
        case Attempt::PlanRefused: return out << "refused by the plan";
        case Attempt::StageRefused: return out << "refused by the stage";
        case Attempt::CommitDeclined: return out << "declined by the commit";
    }
    return out;
}

template <typename PlanFn>
Attempt attempt(MemoryV3Layout& layout, PlanFn&& plan_fn, std::string* detail = nullptr) {
    Stage stage = layout.begin_stage();
    try {
        const WritePlan plan = plan_fn(stage);
        MemoryV3Codec::apply_write_plan(stage, plan);
        const StageVerdict verdict = stage.check();
        if (!verdict.ok()) {
            if (detail != nullptr) *detail = verdict.detail;
            return Attempt::StageRefused;
        }
        return stage.commit() ? Attempt::Committed : Attempt::CommitDeclined;
    } catch (const WriteRefused& refused) {
        if (detail != nullptr) *detail = refused.what();
        return Attempt::PlanRefused;
    }
}

// The refusal a read gives, as text; empty when the read succeeds.
template <typename Read>
std::string refusal_of(Read&& read) {
    try {
        read();
        return {};
    } catch (const StoredSegmentCorrupt& error) {
        return "corrupt:" + std::to_string(static_cast<int>(error.reason()));
    } catch (const RecordV3Error& error) {
        return "decode:" + std::to_string(static_cast<int>(error.code()));
    }
}
std::string corrupt_text(CorruptReason reason) { return "corrupt:" + std::to_string(static_cast<int>(reason)); }

WritePlan publish(World& world, const ProgramTransitionPublication& publication, PublishOptions options = {}) {
    auto      prepared = prepare(world, publication, std::move(options));
    Stage     stage    = world.layout.begin_stage();
    WritePlan plan     = world.codec.plan_publication(stage, world.layout, prepared->write());
    stage_and_commit(world, stage, plan);
    record_typed(world.typed, *prepared);
    return plan;
}

// Plans `publication`, lets `tamper` change the plan, and stages and commits it.
Attempt publish_tampered(World& world, const ProgramTransitionPublication& publication, const PublishOptions& options,
                         const std::function<void(WritePlan&)>& tamper, std::string* detail = nullptr) {
    auto          prepared = prepare(world, publication, options);
    const Attempt result   = attempt(world.layout, [&](Stage& stage) {
        WritePlan plan = world.codec.plan_publication(stage, world.layout, prepared->write());
        if (tamper) tamper(plan);
        return plan;
    }, detail);
    if (result == Attempt::Committed) record_typed(world.typed, *prepared);
    return result;
}

// A standalone insert of a child row, planned by the validator against the typed state of `world`.
struct ValidatedInsert {
    transition::RelationPlan                planned;
    std::optional<ProgramChildRelationHead> before;
    [[nodiscard]] RelationWrite write() const { return RelationWrite{kOwner, *planned.row, *planned.head, before, planned.parent_read}; }
};
ValidatedInsert validate_insert(World& world, const std::string& parent_id, const std::string& child_id) {
    ScenarioReads reads(world.typed);
    ValidatedInsert out{transition::plan_relation_insert(
                            reads, kOwner, parent_id, 1,
                            child_record(child_id, leaf_grant(), parent_id, 1, ProgramChildState::Publishing), false),
                        std::nullopt};
    must(out.planned.status == ProgramChildRelationStatus::Applied && out.planned.row && out.planned.head,
         "the relation insert was not applied");
    out.before = head_before(world.typed, out.planned.head);
    return out;
}
Attempt commit_insert(World& world, const ValidatedInsert& insert) {
    return attempt(world.layout, [&](Stage& stage) { return world.codec.plan_relation(stage, world.layout, insert.write()); });
}
void insert_child(World& world, const std::string& parent_id, const std::string& child_id) {
    const ValidatedInsert insert = validate_insert(world, parent_id, child_id);
    must(commit_insert(world, insert) == Attempt::Committed, "the standalone insert did not commit");
    world.typed.heads.insert_or_assign(parent_id, *insert.planned.head);
    world.typed.rows.insert_or_assign({parent_id, child_id}, *insert.planned.row);
}

void take_over(World& world, const std::string& run_id) {
    const auto                       run     = world.typed.runs.at(run_id);
    const auto                       journal = world.typed.journals.at(run_id);
    std::optional<ProgramRunLineage> lineage;
    if (const auto found = world.typed.lineage_of_run.find(run_id); found != world.typed.lineage_of_run.end()) {
        lineage = world.typed.lineages.at(found->second);
    }
    auto takeover = transition::prepare_takeover(kOwner, run_id, journal.id, run.continuation().fence, run, journal, lineage);
    must(takeover.has_value(), "prepare_takeover refused " + run_id);
    const TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *takeover, nullptr};
    must(attempt(world.layout, [&](Stage& stage) { return world.codec.plan_takeover(stage, world.layout, write); }) ==
             Attempt::Committed,
         "the takeover did not commit");
    world.typed.runs.insert_or_assign(run_id, takeover->run_record);
    world.typed.journals.insert_or_assign(run_id, takeover->journal_record);
    world.typed.bytes.insert_or_assign(run_id, std::string());
    if (takeover->run_lineage) world.typed.lineages.insert_or_assign(takeover->run_lineage->lineage_id(), *takeover->run_lineage);
}

// ---------------------------------------------------------------------------------------------------------------------
// The planner against a layout that moved after the transaction was validated.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecTransactions, APublicationIsNotCommittedOverARelationSetThatChangedAfterItWasValidated) {
    {
        SCOPED_TRACE("a final publication validated while its parent had no relation rows");
        World world(1);
        const auto parent = first_pub("run-1", parent_budget(), 10);
        publish(world, parent);
        auto closing = prepare(world, terminal_pub(parent, 50));
        ASSERT_FALSE(closing->plan.closed_relation_head.has_value()) << "validated against an empty set";
        insert_child(world, "run-1", "x1");
        const Attempt result = attempt(world.layout, [&](Stage& stage) {
            return world.codec.plan_publication(stage, world.layout, closing->write());
        });
        EXPECT_TRUE(result != Attempt::Committed)
            << "the publication ended the parent over a set that gained an open child after the validator read it: " << result;
    }
    {
        SCOPED_TRACE("a publication that names epoch 0 of the parent's relation set");
        World world(1);
        const auto parent = first_pub("run-1", parent_budget(), 10);
        publish(world, parent);
        auto guarded_publication = next_pub(parent, 20);
        guarded_publication.child_relations = ProgramChildRelationPart{};
        guarded_publication.child_relations->expected_epoch = 0;
        auto guarded = prepare(world, guarded_publication);
        insert_child(world, "run-1", "x1");
        const Attempt result = attempt(world.layout, [&](Stage& stage) {
            return world.codec.plan_publication(stage, world.layout, guarded->write());
        });
        EXPECT_TRUE(result != Attempt::Committed)
            << "the publication states epoch 0 over a set that is at epoch 1: " << result;
    }
}

TEST(MemoryV3CodecTransactions, ATakeoverWithoutALineageHeadIsRefusedForARunThatHasALineage) {
    World world(1);
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    publish(world, first);
    const auto run     = world.typed.runs.at("lin-1");
    const auto journal = world.typed.journals.at("lin-1");
    auto takeover = transition::prepare_takeover(kOwner, "lin-1", journal.id, run.continuation().fence, run, journal,
                                                 std::optional<ProgramRunLineage>());
    ASSERT_TRUE(takeover.has_value());
    ASSERT_FALSE(takeover->run_lineage.has_value());
    const TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *takeover, nullptr};
    const Attempt result = attempt(world.layout, [&](Stage& stage) { return world.codec.plan_takeover(stage, world.layout, write); });
    std::string sound = "n/a";
    if (result == Attempt::Committed) {
        const std::string refusal = refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("lin-1"), 2); });
        sound = refusal.empty() ? "the reader accepts it" : "the reader refuses it: " + refusal;
    }
    EXPECT_TRUE(result != Attempt::Committed)
        << "the run's lineage is " << (world.layout.run_lineage(world.run("lin-1")) ? "set" : "unset") << " in the layout; outcome: "
        << result << "; " << sound;
}

TEST(MemoryV3CodecTransactions, ARelationInsertIsNotCommittedOverAParentThatTookOverOrEndedAfterItWasValidated) {
    {
        SCOPED_TRACE("the parent was taken over");
        World world(1);
        publish(world, first_pub("run-1", parent_budget(), 10));
        const ValidatedInsert insert = validate_insert(world, "run-1", "x1");
        take_over(world, "run-1");
        EXPECT_EQ(world.layout.run_ref(world.run("run-1"))->fence, 2u);
        const Attempt result = commit_insert(world, insert);
        EXPECT_TRUE(result != Attempt::Committed)
            << "the insert was validated at the parent's fence 1 and the parent now holds fence 2: " << result;
    }
    {
        SCOPED_TRACE("the parent ended");
        World world(1);
        const auto parent = first_pub("run-1", parent_budget(), 10);
        publish(world, parent);
        const ValidatedInsert insert = validate_insert(world, "run-1", "x1");
        publish(world, terminal_pub(parent, 50));
        const Attempt result = commit_insert(world, insert);
        EXPECT_TRUE(result != Attempt::Committed)
            << "the insert was validated for a Running parent and the parent is Completed: " << result;
    }
}

// The publication after `previous` that spends one unit of the run's money: the run record and the journal record say so.
ProgramTransitionPublication spending_pub(const ProgramTransitionPublication& previous, std::int64_t time) {
    const auto& prev   = previous.run_record;
    auto        budget = prev.remaining_budget();
    budget.monetary_microunits -= 1;
    auto journal = ProgramJournalRecord::create({previous.journal_record.id, prev.run_id(), digest('1'), digest('2'),
                                                 previous.journal_record.sequence + 1, prev.continuation(), budget,
                                                 previous.journal_record.inflight_reservation,
                                                 previous.journal_record.core_checkpoint, time});
    auto data              = copy_run_record_data(prev);
    data.remaining_budget  = budget;
    data.journal_head      = journal.id;
    data.updated_at_ms     = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

TEST(MemoryV3CodecTransactions, ASpendIsNotCommittedOverARelationSetThatGainedAChildAfterItWasValidated) {
    World world(1);
    const auto parent = first_pub("run-1", parent_budget(), 10);
    publish(world, parent);
    auto spend = prepare(world, spending_pub(parent, 20));
    ASSERT_TRUE(spend->plan.own_relation_read.has_value()) << "the spend was validated against the parent's relation set";
    insert_child(world, "run-1", "x1");
    const Attempt result = attempt(world.layout, [&](Stage& stage) {
        return world.codec.plan_publication(stage, world.layout, spend->write());
    });
    EXPECT_TRUE(result != Attempt::Committed)
        << "the spend was validated against an empty set and the set now holds a child's grant: " << result;
}

TEST(MemoryV3CodecTransactions, ARefusedReadRefNamesItsReason) {
    {
        World world(1);
        const auto parent = first_pub("run-1", parent_budget(), 10);
        publish(world, parent);
        auto closing = prepare(world, terminal_pub(parent, 50));
        insert_child(world, "run-1", "x1");
        Stage stage = world.layout.begin_stage();
        expect_write_refused(RefusalReason::OwnRelationRefDisagrees, [&] {
            (void)world.codec.plan_publication(stage, world.layout, closing->write());
        });
    }
    {
        World world(1);
        auto first = first_pub("lin-1", solo_budget(), 10);
        attach_initial_lineage(first);
        publish(world, first);
        const auto run     = world.typed.runs.at("lin-1");
        const auto journal = world.typed.journals.at("lin-1");
        auto takeover = transition::prepare_takeover(kOwner, "lin-1", journal.id, run.continuation().fence, run, journal,
                                                     std::optional<ProgramRunLineage>());
        ASSERT_TRUE(takeover.has_value());
        const TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *takeover, nullptr};
        Stage stage = world.layout.begin_stage();
        expect_write_refused(RefusalReason::RunLineageDisagrees, [&] {
            (void)world.codec.plan_takeover(stage, world.layout, write);
        });
    }
    {
        World world(1);
        publish(world, first_pub("run-1", parent_budget(), 10));
        const ValidatedInsert insert = validate_insert(world, "run-1", "x1");
        take_over(world, "run-1");
        Stage stage = world.layout.begin_stage();
        expect_write_refused(RefusalReason::ParentRunRefDisagrees, [&] {
            (void)world.codec.plan_relation(stage, world.layout, insert.write());
        });
    }
}

TEST(MemoryV3CodecTransactions, AReadRefThatMovedBetweenPlanningAndTheCheckIsRefusedByTheStage) {
    {
        SCOPED_TRACE("the relation set of a final publication");
        World world(1);
        const auto parent = first_pub("run-1", parent_budget(), 10);
        publish(world, parent);
        auto closing = prepare(world, terminal_pub(parent, 50));
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_publication(stage, world.layout, closing->write());
        ASSERT_EQ(plan.read_refs.size(), 1u);
        MemoryV3Codec::apply_write_plan(stage, plan);
        insert_child(world, "run-1", "x1");
        const StageVerdict verdict = stage.check();
        EXPECT_EQ(verdict.kind, VerdictKind::RefMismatch);
        ASSERT_EQ(verdict.refs.size(), 1u);
        EXPECT_EQ(verdict.refs.at(0).kind, StreamKind::Relation);
        EXPECT_FALSE(stage.commit());
    }
    {
        SCOPED_TRACE("the parent run of a relation write");
        World world(1);
        publish(world, first_pub("run-1", parent_budget(), 10));
        const ValidatedInsert insert = validate_insert(world, "run-1", "x1");
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_relation(stage, world.layout, insert.write());
        ASSERT_EQ(plan.read_refs.size(), 1u);
        MemoryV3Codec::apply_write_plan(stage, plan);
        take_over(world, "run-1");
        const StageVerdict verdict = stage.check();
        EXPECT_EQ(verdict.kind, VerdictKind::RefMismatch);
        ASSERT_EQ(verdict.refs.size(), 1u);
        EXPECT_EQ(verdict.refs.at(0).kind, StreamKind::Run);
        EXPECT_FALSE(stage.commit());
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The plan as data.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecTransactions, ThePeersOfAPlannedSegmentAreInTheOrderTheStoredColumnSortsThem) {
    World world(1);
    auto source = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(source);
    publish(world, source);
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                             kOwner, "lin-1", digest('1'), "checkpoint-1", digest('1'),
                             ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::nullopt, json{{"resume", true}});
    auto fork = with_run_data(first_pub("fork-1", solo_budget(), 40),
                              [&](ProgramRunRecordData& data) { data.fork_receipt = receipt; });
    attach_initial_lineage(fork);
    fork.fork_source_lineage = debited_head(*source.run_lineage, 40);
    const WritePlan plan = publish(world, fork, unchecked());
    const auto      runs = segments_of(plan, StreamKind::Run);
    ASSERT_EQ(runs.size(), 1u);
    const std::vector<TransactionPeer>& peers = runs.at(0)->columns.peers;
    ASSERT_EQ(peers.size(), 2u);
    const auto key = [](const TransactionPeer& peer) {
        return std::make_tuple(find_stream_kind(peer.kind)->code, peer.subject, peer.sequence);
    };
    std::ostringstream text;
    for (const TransactionPeer& peer : peers) text << " (" << kind_text(peer.kind) << ", " << peer.subject << ", " << peer.sequence << ")";
    EXPECT_TRUE(std::is_sorted(peers.begin(), peers.end(),
                               [&](const TransactionPeer& a, const TransactionPeer& b) { return key(a) < key(b); }))
        << "the planned peers:" << text.str();
}

// ---------------------------------------------------------------------------------------------------------------------
// The reader against stored segments that contradict their columns or their neighbours.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecStoredSegments, ALeaseOfAnotherRunInARunSegmentIsRefusedOnRead) {
    const auto read_with = [](bool foreign) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        const auto other = first_pub("run-2", solo_budget(), 10);
        PublishOptions options = unchecked();
        options.next_lease     = lease_for(foreign ? other : start, digest('6'));
        publish(world, start, options);
        return refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    };
    EXPECT_EQ(read_with(false), "") << "the run's own lease reads back";
    EXPECT_NE(read_with(true), "") << "a lease that names another run is accepted by the reader";
}

TEST(MemoryV3CodecStoredSegments, AnEarlierSegmentThatTookALeaseReturnsItAfterTheLeaseWasReplaced) {
    World world(1);
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto lease1 = lease_for(start, digest('6'));
    PublishOptions acquire;
    acquire.next_lease = lease1;
    publish(world, start, acquire);
    const auto second = next_pub(start, 20);
    const auto lease2 = lease_for(second, digest('7'));
    PublishOptions replace = unchecked();
    replace.expected_lease = lease1;
    replace.next_lease     = lease2;
    publish(world, second, replace);
    const RunSegmentContent earlier = world.codec.read_run_segment(world.layout, world.run("run-1"), 1);
    ASSERT_TRUE(earlier.lease.has_value()) << "the first segment holds the first lease";
    EXPECT_EQ(earlier.lease->id(), lease1.id());
}

// A same-generation increment of "lin-1" whose lineage segment is stored under another lineage's stream, with the run
// segment's peer naming that stream.
std::string read_after_a_lineage_peer_subject_swap(bool tamper, Attempt* staged, std::string* detail) {
    World world(1);
    auto other = first_pub("lin-2", solo_budget(), 10);
    attach_initial_lineage(other);
    publish(world, other);
    auto first = first_pub("lin-1", solo_budget(), 11);
    attach_initial_lineage(first);
    publish(world, first);
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    const std::uint64_t other_lineage = world.lineage(other.run_lineage->lineage_id());
    *staged = publish_tampered(world, second, {}, [&](WritePlan& plan) {
        if (!tamper) return;
        for (PlannedSegment& segment : plan.segments) {
            if (segment.key.kind == StreamKind::Lineage) segment.key.subject = other_lineage;
            for (TransactionPeer& peer : segment.columns.peers) {
                if (peer.kind == StreamKind::Lineage) peer.subject = other_lineage;
            }
        }
        PlannedLineageMove& move = plan.lineage_moves.at(0);
        move.lineage             = other_lineage;
        move.expected            = RefTuple{1, std::nullopt, other.run_lineage->id()};
    }, detail);
    if (*staged != Attempt::Committed) return {};
    return refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("lin-1"), 2); });
}

TEST(MemoryV3CodecStoredSegments, ThePeerSubjectOfALineageHeadIsComparedWithThePublicationsLineage) {
    Attempt     staged = Attempt::PlanRefused;
    std::string detail;
    EXPECT_EQ(read_after_a_lineage_peer_subject_swap(false, &staged, &detail), "") << "the untouched increment reads back";
    ASSERT_EQ(staged, Attempt::Committed);
    const std::string refusal = read_after_a_lineage_peer_subject_swap(true, &staged, &detail);
    if (staged != Attempt::Committed) {
        std::cout << "STAGE_REFUSED|peer swap|" << staged << "|" << detail << std::endl;
        SUCCEED() << "the layout refuses the swapped stage: " << staged << ": " << detail;
        return;
    }
    EXPECT_EQ(refusal.rfind("corrupt:", 0), 0u) << "the run segment's peer names another lineage than the publication's: read result '"
                                                << refusal << "'";
}

TEST(MemoryV3CodecStoredSegments, TheRunOfAGenerationRowIsComparedWithTheRunOfTheGeneration) {
    const auto run_case = [](bool tamper, Attempt* staged, std::string* detail, std::string* run_side) {
        World world(1);
        publish(world, first_pub("other", solo_budget(), 10));
        auto first = first_pub("lin-1", solo_budget(), 11);
        attach_initial_lineage(first);
        *staged = publish_tampered(world, first, {}, [&](WritePlan& plan) {
            if (tamper) plan.generation_rows.at(0).locator.run_ordinal = world.run("other");
        }, detail);
        if (*staged != Attempt::Committed) return std::string();
        *run_side = refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("lin-1"), 1); });
        return refusal_of([&] {
            (void)world.codec.read_lineage_segment(world.layout, world.lineage(first.run_lineage->lineage_id()), 1);
        });
    };
    Attempt     staged = Attempt::PlanRefused;
    std::string detail;
    std::string run_side;
    EXPECT_EQ(run_case(false, &staged, &detail, &run_side), "") << "the untouched first publication reads back";
    ASSERT_EQ(staged, Attempt::Committed);
    const std::string lineage_side = run_case(true, &staged, &detail, &run_side);
    if (staged != Attempt::Committed) {
        std::cout << "STAGE_REFUSED|" << staged << "|" << detail << std::endl;
        SUCCEED() << "the layout refuses the stage: " << staged << ": " << detail;
        return;
    }
    std::cout << "GENERATION_ROW|lineage side='" << lineage_side << "'|run side='" << run_side << "'" << std::endl;
    EXPECT_EQ(lineage_side.rfind("corrupt:", 0), 0u)
        << "the generation row names the run 'other' while the generation record names 'lin-1'; the lineage segment read gives '"
        << lineage_side << "'; the read of the run segment it names gives '" << run_side << "'";
}

TEST(MemoryV3CodecStoredSegments, APeerNoTagNamesIsRefusedOnARelationSegment) {
    World world(1);
    publish(world, first_pub("run-1", parent_budget(), 10));
    const ValidatedInsert insert = validate_insert(world, "run-1", "x1");
    std::string           detail;
    const Attempt staged = attempt(world.layout, [&](Stage& stage) {
        WritePlan plan = world.codec.plan_relation(stage, world.layout, insert.write());
        plan.segments.at(0).columns.peers.push_back(TransactionPeer{StreamKind::Run, world.run("run-1"), 1});
        return plan;
    }, &detail);
    if (staged != Attempt::Committed) {
        std::cout << "STAGE_REFUSED|" << staged << "|" << detail << std::endl;
        SUCCEED() << "the layout refuses the stage: " << staged << ": " << detail;
        return;
    }
    EXPECT_EQ(refusal_of([&] { (void)world.codec.read_relation_segment(world.layout, world.relation("run-1"), 1); }),
              "decode:" + std::to_string(static_cast<int>(RecordV3ErrorCode::UnusedPeer)));
}

TEST(MemoryV3CodecStoredSegments, AnIndexRowNoSegmentBacksIsRefusedWhenReadThroughItsKey) {
    World world(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, start);
    std::string   detail;
    const Attempt staged = publish_tampered(world, interrupted_effect_pub(start), {}, [&](WritePlan& plan) {
        PlannedDigestRow ghost = plan.effect_rows.at(0);
        ghost.digest           = index_digest("ghost-effect");
        plan.effect_rows.push_back(ghost);
    }, &detail);
    if (staged != Attempt::Committed) {
        std::cout << "STAGE_REFUSED|" << staged << "|" << detail << std::endl;
        SUCCEED() << "the layout refuses the stage: " << staged << ": " << detail;
        return;
    }
    EXPECT_EQ(refusal_of([&] { (void)world.codec.read_by_effect_id(world.layout, world.owner(), world.run("run-1"), "ghost-effect"); }),
              corrupt_text(CorruptReason::IndexRowRecord));
}

// ---------------------------------------------------------------------------------------------------------------------
// The stage after a failed plan or a failed apply.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecTransactions, AStageWhoseApplyThrewInTheMiddleIsRefusedByItsCheck) {
    World world(1);
    auto prepared = prepare(world, first_pub("run-1", solo_budget(), 10));
    Stage     stage = world.layout.begin_stage();
    WritePlan plan  = world.codec.plan_publication(stage, world.layout, prepared->write());
    world.layout.set_fault_hook([](FaultStep step) {
        if (step == FaultStep::RefMove) throw std::runtime_error("a fault at the ref move");
    });
    EXPECT_THROW(MemoryV3Codec::apply_write_plan(stage, plan), std::runtime_error);
    world.layout.set_fault_hook({});
    const StageVerdict verdict = stage.check();
    EXPECT_FALSE(verdict.ok()) << "a stage that holds a segment and no ref move for its stream is committable";
    if (verdict.ok()) EXPECT_FALSE(stage.commit());
}

TEST(MemoryV3CodecTransactions, TheWriteFunctionsLeaveNoSubjectBehindWhenThePlanIsRefused) {
    World world(1);
    publish(world, first_pub("run-1", solo_budget(), 10));
    World ghost(1);
    const auto ghost_start = first_pub("run-7", solo_budget(), 11);
    publish(ghost, ghost_start);
    auto prepared = prepare(ghost, next_pub(ghost_start, 20));
    EXPECT_THROW((void)world.codec.write_publication(world.layout, prepared->write()), WriteRefused);
    EXPECT_FALSE(world.layout.find_run(world.owner(), "run-7").has_value());

    // What the documented rule leaves to the caller: a stage that a refused plan has already named subjects in.
    Stage refused = world.layout.begin_stage();
    bool  was_refused = false;
    try {
        (void)world.codec.plan_publication(refused, world.layout, prepared->write());
    } catch (const WriteRefused&) {
        was_refused = true;
    }
    ASSERT_TRUE(was_refused);
    const StageVerdict verdict   = refused.check();
    const bool         committed = verdict.ok() && refused.commit();
    std::cout << "REFUSED_PLAN_STAGE|check_ok=" << verdict.ok() << "|committed=" << committed
              << "|run-7 in the layout=" << world.layout.find_run(world.owner(), "run-7").has_value() << std::endl;
}

// ---------------------------------------------------------------------------------------------------------------------
// Limits.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecLimits, ASegmentThatNoReaderCanTakeIsNotWrittenAtTheLastSequence) {
    World world(1);
    publish(world, first_pub("run-1", solo_budget(), 10));
    const std::uint64_t run    = world.run("run-1");
    StreamSnapshotSource source = world.layout.capture({StreamId{StreamKind::Run, run}});
    std::optional<StreamHead> head = source.head(StreamKind::Run, run);
    ASSERT_TRUE(head.has_value());
    head->sequence = std::numeric_limits<std::uint64_t>::max() - 1;  // the head a stream would have one segment before the last
    const StreamReadEnv env = world.codec.read_env();
    std::string         got = "the scope of sequence ";
    const auto code = decode_refusal_of([&] {
        const CheckedWriteScope scope =
            build_write_state(env, source, StreamKind::Run, run, head, world.codec.write_profile_id(), false, nullptr);
        got += std::to_string(scope.sequence) + " was built";
    });
    EXPECT_EQ(code, std::optional<RecordV3ErrorCode>(RecordV3ErrorCode::FrameBroken)) << got;
}

TEST(MemoryV3CodecLimits, ARestartFrameSizeAboveTheDeclaredDecoderLimitIsRefusedWhenTheCodecIsBuilt) {
    auto configuration                       = config_with_k(8);
    configuration.decoder_max_restart_frame_k = 4;
    const auto code = decode_refusal_of([&] { const MemoryV3Codec codec(configuration); });
    EXPECT_TRUE(code.has_value()) << "the codec accepts restart_frame_k 8 under a declared decoder limit of 4";
}

TEST(MemoryV3CodecLimits, ADecoderDepthThatDoesNotFitTheSizeTypeIsRefusedWhenTheCodecIsBuilt) {
    // The largest declared depth the configuration type holds. Where the size type is narrower than that, the value does
    // not fit and the codec must refuse it; where it is as wide, the codec is built.
    auto configuration               = config_with_k(1);
    configuration.decoder_max_depth  = std::numeric_limits<std::int64_t>::max();
    const bool fits = static_cast<std::uint64_t>(configuration.decoder_max_depth) <= std::numeric_limits<std::size_t>::max();
    bool refused = false;
    try {
        const MemoryV3Codec codec(configuration);
    } catch (const std::invalid_argument&) {
        refused = true;
    }
    EXPECT_EQ(refused, !fits);
}

// ---------------------------------------------------------------------------------------------------------------------
// An existing test whose refusal branch asserts nothing.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecHistory, AnEventEmbeddedAgainOutsideTheFrameWindowIsWrittenAsASecondCopyTheScanFinds) {
    World world(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, start);
    auto second   = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    publish(world, second, unchecked());
    auto again   = next_pub(second, 30);
    again.events = second.events;
    auto  prepared = prepare(world, again, unchecked());
    Stage stage    = world.layout.begin_stage();
    ASSERT_NO_THROW({
        WritePlan plan = world.codec.plan_publication(stage, world.layout, prepared->write());
        stage_and_commit(world, stage, plan);
    });
    EXPECT_FALSE(duplicate_entries(world, StreamKind::Run, world.run("run-1")).empty()) << "the scan must find the second copy";
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

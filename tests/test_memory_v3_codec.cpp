// The writer and the reader of the v3 in-memory store over the layout (memory_v3_codec.h), for the uncompressed codec.
// The transactions are built with the product's own types; where the validator can decide a transaction it does (the
// record per shape says which), and the relation rows and heads come from the validator's own planners.

#include "fixtures/record_v3_cases.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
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
// The shapes table: what a transaction wrote, from the plan.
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

std::string describe_plan(const WritePlan& plan) {
    std::ostringstream out;
    for (const PlannedSegment& segment : plan.segments) {
        out << " [" << kind_text(segment.key.kind) << " #" << segment.key.subject << " @" << segment.key.sequence << ":";
        for (const SegmentEntry& entry : segment.entries) {
            const FormatEntry* format = find_format_code(static_cast<std::uint32_t>(entry.format_code));
            out << ' ' << (format != nullptr ? std::string(format->format) : "?");
            if (format != nullptr && format->owning_stream != segment.key.kind) out << "(restated)";
            if (format != nullptr && format->transaction_root) out << "(root)";
        }
        out << " | peers";
        for (const TransactionPeer& peer : sorted(segment.columns.peers)) {
            out << ' ' << kind_text(peer.kind) << "@" << peer.sequence;
        }
        if (segment.columns.child_run_ordinal) out << " | child=" << *segment.columns.child_run_ordinal;
        if (segment.columns.generation_ordinal) out << " | generation=" << *segment.columns.generation_ordinal;
        out << ']';
    }
    out << " rows: effects=" << plan.effect_rows.size() << " capsules=" << plan.capsule_rows.size()
        << " syntheses=" << plan.synthesis_rows.size() << " generations=" << plan.generation_rows.size()
        << " children=" << plan.child_rows.size() << " moves: run=" << plan.run_moves.size()
        << " relation=" << plan.relation_moves.size() << " lineage=" << plan.lineage_moves.size();
    for (const PlannedRunMove& move : plan.run_moves) {
        out << " lease=" << (move.next.lease_id ? "set" : "none")
            << " command=" << (move.next.latest_command_sequence ? std::to_string(*move.next.latest_command_sequence) : "none");
    }
    return out.str();
}

void print_shape(const World& world, const std::string& label, bool validated, const WritePlan& plan) {
    std::cout << "SHAPE|K=" << world.k << "|" << label << "|" << (validated ? "validator-checked" : "not validator-checked")
              << "|" << describe_plan(plan) << std::endl;
}

// ---------------------------------------------------------------------------------------------------------------------
// Publishing through the writer, with the validator when the transaction is one it can decide.
// ---------------------------------------------------------------------------------------------------------------------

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

// Reads every segment of the plan back and compares it with the typed values the transaction was built from.
void expect_publication_reads_back(World& world, const WritePlan& plan, const PreparedPublication& prepared) {
    const auto& pub = prepared.pub;
    for (const PlannedSegment& segment : plan.segments) {
        SCOPED_TRACE(kind_text(segment.key.kind) + " segment " + std::to_string(segment.key.sequence));
        switch (segment.key.kind) {
            case StreamKind::Run: {
                const RunSegmentContent content = world.codec.read_run_segment(world.layout, segment.key.subject, segment.key.sequence);
                ASSERT_TRUE(content.publication.has_value());
                EXPECT_EQ(content.publication->serialize_canonical(), prepared.bytes);
                ASSERT_TRUE(content.publication_text.has_value());
                EXPECT_EQ(*content.publication_text, prepared.bytes);
                EXPECT_EQ(content.peers, sorted(segment.columns.peers));
                // A lease the publication keeps (its expected lease is its next lease) is not written again.
                const bool keeps = prepared.options.next_lease && prepared.options.expected_lease &&
                                   prepared.options.next_lease->id() == prepared.options.expected_lease->id();
                EXPECT_EQ(content.lease.has_value(), prepared.options.next_lease.has_value() && !keeps);
                if (content.lease && prepared.options.next_lease) {
                    EXPECT_EQ(content.lease->serialize_canonical(), prepared.options.next_lease->serialize_canonical());
                }
                EXPECT_EQ(content.capsule.has_value(), prepared.options.capsule.has_value());
                if (content.capsule && prepared.options.capsule) {
                    EXPECT_EQ(content.capsule->serialize_canonical(), prepared.options.capsule->serialize_canonical());
                }
                break;
            }
            case StreamKind::Lineage: {
                const LineageSegmentContent content =
                    world.codec.read_lineage_segment(world.layout, segment.key.subject, segment.key.sequence);
                ASSERT_TRUE(content.head.has_value());
                const ProgramRunLineage* want = nullptr;
                for (const auto* candidate : {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
                    if (*candidate && (*candidate)->id() == content.head->id()) want = &**candidate;
                }
                ASSERT_NE(want, nullptr);
                EXPECT_EQ(content.head->serialize_canonical(), want->serialize_canonical());
                if (want == &*pub.run_lineage && pub.run_generation) {
                    ASSERT_TRUE(content.generation.has_value());
                    EXPECT_EQ(content.generation->serialize_canonical(), pub.run_generation->serialize_canonical());
                } else {
                    EXPECT_FALSE(content.generation.has_value());
                }
                break;
            }
            case StreamKind::Relation: {
                const RelationSegmentContent content = world.codec.read_relation_segment(
                    world.layout, RelationSubject{segment.key.subject}, segment.key.sequence);
                ASSERT_TRUE(content.head.has_value());
                if (prepared.plan.relation_head && content.head->id() == prepared.plan.relation_head->id()) {
                    ASSERT_TRUE(content.row.has_value());
                    EXPECT_EQ(content.row->serialize_canonical(), prepared.plan.relation_row->serialize_canonical());
                    EXPECT_EQ(content.head->serialize_canonical(), prepared.plan.relation_head->serialize_canonical());
                } else {
                    ASSERT_TRUE(prepared.plan.closed_relation_head.has_value());
                    EXPECT_EQ(content.head->serialize_canonical(), prepared.plan.closed_relation_head->serialize_canonical());
                    EXPECT_FALSE(content.row.has_value());
                }
                break;
            }
            case StreamKind::CoreThread: break;
        }
    }
}

WritePlan publish(World& world, const std::string& label, const ProgramTransitionPublication& publication,
                  PublishOptions options = {}) {
    auto prepared = prepare(world, publication, std::move(options));
    Stage     stage = world.layout.begin_stage();
    WritePlan plan  = world.codec.plan_publication(stage, world.layout, prepared->write());
    stage_and_commit(world, stage, plan);
    record_typed(world.typed, *prepared);
    print_shape(world, label, prepared->validated, plan);
    expect_publication_reads_back(world, plan, *prepared);
    return plan;
}

void expect_takeover_reads_back(World& world, const WritePlan& plan, const transition::TakeoverPublication& takeover) {
    for (const PlannedSegment& segment : plan.segments) {
        if (segment.key.kind == StreamKind::Run) {
            const RunSegmentContent content = world.codec.read_run_segment(world.layout, segment.key.subject, segment.key.sequence);
            ASSERT_TRUE(content.takeover.has_value());
            EXPECT_FALSE(content.publication.has_value());
            EXPECT_TRUE(content.peers.empty());
            EXPECT_EQ(content.takeover->run_record.serialize_canonical(), takeover.run_record.serialize_canonical());
            EXPECT_EQ(content.takeover->journal_record.id, takeover.journal_record.id);
        } else if (segment.key.kind == StreamKind::Lineage) {
            const LineageSegmentContent content =
                world.codec.read_lineage_segment(world.layout, segment.key.subject, segment.key.sequence);
            ASSERT_TRUE(content.head.has_value());
            ASSERT_TRUE(takeover.run_lineage.has_value());
            EXPECT_EQ(content.head->serialize_canonical(), takeover.run_lineage->serialize_canonical());
        }
    }
}

// What a test changes in a takeover it writes: the records prepare_takeover made, and the plan made from them.
struct TakeoverTamper {
    std::function<void(transition::TakeoverPublication&)> alter_takeover;
    std::function<void(WritePlan&)>                       alter_plan;
    bool                                                  read_back = true;
};

WritePlan take_over(World& world, const std::string& label, const std::string& run_id,
                    std::optional<ProgramExecutionLease> expected_lease = std::nullopt,
                    const TakeoverTamper&                tamper = {}) {
    const auto& run     = world.typed.runs.at(run_id);
    const auto& journal = world.typed.journals.at(run_id);
    std::optional<ProgramRunLineage> lineage;
    if (const auto found = world.typed.lineage_of_run.find(run_id); found != world.typed.lineage_of_run.end()) {
        lineage = world.typed.lineages.at(found->second);
    }
    auto takeover = transition::prepare_takeover(kOwner, run_id, journal.id, run.continuation().fence, run, journal, lineage);
    must(takeover.has_value(), "prepare_takeover refused " + run_id);
    if (tamper.alter_takeover) tamper.alter_takeover(*takeover);
    TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *takeover,
                        expected_lease ? &*expected_lease : nullptr};
    Stage     stage = world.layout.begin_stage();
    WritePlan plan  = world.codec.plan_takeover(stage, world.layout, write);
    if (tamper.alter_plan) tamper.alter_plan(plan);
    stage_and_commit(world, stage, plan);
    world.typed.runs.insert_or_assign(run_id, takeover->run_record);
    world.typed.journals.insert_or_assign(run_id, takeover->journal_record);
    world.typed.bytes.insert_or_assign(run_id, std::string());
    if (takeover->run_lineage) world.typed.lineages.insert_or_assign(takeover->run_lineage->lineage_id(), *takeover->run_lineage);
    if (expected_lease) world.typed.leases.erase(run_id);
    print_shape(world, label, true, plan);
    if (tamper.read_back) expect_takeover_reads_back(world, plan, *takeover);
    return plan;
}

// A standalone relation write planned by the validator's own planners.
WritePlan relation_write(World& world, const std::string& label, const std::string& parent_id,
                         const std::function<transition::RelationPlan(ScenarioReads&)>& planner) {
    ScenarioReads reads(world.typed);
    auto planned = planner(reads);
    must(planned.status == ProgramChildRelationStatus::Applied && planned.row && planned.head, "the relation write was not applied");
    const auto before = head_before(world.typed, planned.head);
    RelationWrite write{kOwner, *planned.row, *planned.head, before};
    Stage     stage = world.layout.begin_stage();
    WritePlan plan  = world.codec.plan_relation(stage, world.layout, write);
    stage_and_commit(world, stage, plan);
    world.typed.heads.insert_or_assign(parent_id, *planned.head);
    world.typed.rows.insert_or_assign({parent_id, planned.row->child_run_id()}, *planned.row);
    print_shape(world, label, true, plan);
    const PlannedSegment& segment = plan.segments.front();
    const RelationSegmentContent content =
        world.codec.read_relation_segment(world.layout, RelationSubject{segment.key.subject}, segment.key.sequence);
    must(content.row.has_value() && content.head.has_value(), "the relation segment lacks its row or head");
    EXPECT_EQ(content.row->serialize_canonical(), planned.row->serialize_canonical());
    EXPECT_EQ(content.head->serialize_canonical(), planned.head->serialize_canonical());
    return plan;
}

// ---------------------------------------------------------------------------------------------------------------------
// Whole-stream checks.
// ---------------------------------------------------------------------------------------------------------------------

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

void expect_no_duplicate_history(const World& world, const std::vector<std::string>& run_ids,
                                 const std::vector<std::string>& lineage_ids) {
    for (const std::string& id : run_ids) {
        EXPECT_TRUE(duplicate_entries(world, StreamKind::Run, world.run(id)).empty()) << id;
        EXPECT_TRUE(duplicate_entries(world, StreamKind::Relation, world.run(id)).empty()) << id;
    }
    for (const std::string& id : lineage_ids) {
        EXPECT_TRUE(duplicate_entries(world, StreamKind::Lineage, world.lineage(id)).empty()) << id;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The shapes, for each restart frame size.
// ---------------------------------------------------------------------------------------------------------------------

class MemoryV3CodecShapes : public ::testing::TestWithParam<std::uint64_t> {};
INSTANTIATE_TEST_SUITE_P(FrameSizes, MemoryV3CodecShapes, ::testing::Values(1u, 2u, 8u),
                         [](const ::testing::TestParamInfo<std::uint64_t>& info) { return "K" + std::to_string(info.param); });


std::vector<std::string> format_names(const PlannedSegment& segment) {
    std::vector<std::string> names;
    for (const SegmentEntry& entry : segment.entries) {
        const FormatEntry* format = find_format_code(static_cast<std::uint32_t>(entry.format_code));
        names.push_back(format != nullptr ? std::string(format->format) : "?");
    }
    return names;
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

// ---- a run without a lineage ----------------------------------------------------------------------------------------
// First publication, a command, an effect that interrupts the run, results kept across publications, a takeover and
// the publication after it. The validator decides the first three and the takeover; the kept-result publications are
// not validator-checked.
TEST_P(MemoryV3CodecShapes, ARunWithoutALineageRoundTripsThroughItsWholeLife) {
    World world(GetParam());
    const auto start = first_pub("run-1", solo_budget(), 10);
    const WritePlan first = publish(world, "first publication, no lineage", start);
    EXPECT_EQ(first.segments.size(), 1u);
    EXPECT_TRUE(first.segments.at(0).columns.peers.empty());
    EXPECT_FALSE(first.run_moves.at(0).expected.has_value());

    const auto second = next_pub(start, 20);
    const WritePlan increment = publish(world, "plain increment", second);
    EXPECT_EQ(increment.run_moves.at(0).expected, std::optional<RefTuple>(RefTuple{1, 1u, start.journal_record.id}));
    EXPECT_FALSE(increment.run_moves.at(0).next.latest_command_sequence.has_value());

    const auto interrupted = interrupted_effect_pub(second);
    const WritePlan effect_plan = publish(world, "increment with an effect, the run interrupted", interrupted);
    ASSERT_EQ(effect_plan.effect_rows.size(), 1u);
    EXPECT_EQ(effect_plan.effect_rows.at(0).digest, index_digest("effect-one"));
    EXPECT_EQ(effect_plan.effect_rows.at(0).run_segment_sequence, 3u);

    const auto retained = retained_result_pub(interrupted, 30);
    publish(world, "increment that keeps the interrupted result", retained, unchecked());
    const auto again = retained_result_pub(retained, 31);
    publish(world, "second increment that keeps the interrupted result", again, unchecked());

    take_over(world, "takeover of an interrupted run", "run-1");
    const ProgramTransitionPublication taken{world.typed.runs.at("run-1"), world.typed.journals.at("run-1"), {}, {}};
    const WritePlan after = publish(world, "increment after the takeover", next_pub(taken, 70), unchecked());
    EXPECT_EQ(after.run_moves.at(0).next.fence, 2u);

    expect_no_duplicate_history(world, {"run-1"}, {});
}

// ---- commands -------------------------------------------------------------------------------------------------------
TEST_P(MemoryV3CodecShapes, ACommandSetsTheLatestCommandColumnAndLaterIncrementsCarryItForward) {
    World world(GetParam());
    const auto start = first_pub("run-4", solo_budget(), 10);
    publish(world, "first publication", start);
    auto second = next_pub(start, 20);
    second.commands = {command_for("run-4", 1)};
    const WritePlan with_command = publish(world, "increment with a command", second);
    EXPECT_EQ(with_command.run_moves.at(0).next.latest_command_sequence, std::optional<std::uint64_t>(2));
    const WritePlan later = publish(world, "increment without a command", next_pub(second, 30));
    EXPECT_EQ(later.run_moves.at(0).next.latest_command_sequence, std::optional<std::uint64_t>(2))
        << "an increment without a command carries the latest command forward";
    EXPECT_EQ(world.layout.run_ref(world.run("run-4"))->latest_command_sequence, std::optional<std::uint64_t>(2));
}

// ---- leases ---------------------------------------------------------------------------------------------------------
TEST_P(MemoryV3CodecShapes, ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover) {
    World world(GetParam());
    const auto start  = first_pub("run-2", solo_budget(), 10);
    const auto lease1 = lease_for(start, digest('6'));
    PublishOptions acquire;
    acquire.next_lease = lease1;
    const WritePlan first = publish(world, "first publication, lease acquired", start, acquire);
    EXPECT_EQ(world.layout.run_ref(world.run("run-2"))->lease_id, std::optional<std::string>(lease1.id()));
    EXPECT_EQ(world.layout.run_ref(world.run("run-2"))->lease_segment_sequence, std::optional<std::uint64_t>(1));
    {
        const auto names = format_names(first.segments.at(0));
        EXPECT_EQ(std::count(names.begin(), names.end(), std::string("neograph-program-execution-lease")), 1)
            << describe_plan(first);
    }

    const auto second = next_pub(start, 20);
    const auto lease2 = lease_for(second, digest('7'));
    PublishOptions replace = unchecked();
    replace.expected_lease = lease1;
    replace.next_lease     = lease2;
    publish(world, "increment, lease replaced", second, replace);
    EXPECT_EQ(world.layout.run_ref(world.run("run-2"))->lease_id, std::optional<std::string>(lease2.id()));
    EXPECT_EQ(world.layout.run_ref(world.run("run-2"))->lease_segment_sequence, std::optional<std::uint64_t>(2));

    take_over(world, "takeover that ends a lease", "run-2", lease2);
    EXPECT_FALSE(world.layout.run_ref(world.run("run-2"))->lease_id.has_value());
    EXPECT_FALSE(world.layout.run_ref(world.run("run-2"))->lease_segment_sequence.has_value());

    const auto other  = first_pub("run-3", solo_budget(), 10);
    const auto lease3 = lease_for(other, digest('8'));
    PublishOptions take3;
    take3.next_lease = lease3;
    publish(world, "first publication of another run, lease acquired", other, take3);
    PublishOptions release = unchecked();
    release.expected_lease = lease3;
    publish(world, "increment, lease released", next_pub(other, 20), release);
    EXPECT_FALSE(world.layout.run_ref(world.run("run-3"))->lease_id.has_value());
    expect_no_duplicate_history(world, {"run-2", "run-3"}, {});
}

// ---- a run with a lineage -------------------------------------------------------------------------------------------

// A lineage run with two publications: the first carries the lineage head and its generation, the second a new head.
struct LineageRun {
    ProgramTransitionPublication first;
    ProgramTransitionPublication second;
    std::string                  lineage_id;
};
LineageRun publish_lineage_run(World& world) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    const WritePlan first_plan = publish(world, "first publication with a lineage and its generation", first);
    EXPECT_EQ(segments_of(first_plan, StreamKind::Lineage).size(), 1u);
    const PlannedSegment& lineage_segment = *segments_of(first_plan, StreamKind::Lineage).at(0);
    EXPECT_EQ(format_names(lineage_segment).size(), 2u) << "the generation and the head";
    EXPECT_EQ(lineage_segment.columns.generation_ordinal, std::optional<std::uint64_t>(1));
    EXPECT_EQ(first_plan.generation_rows.size(), 1u);
    EXPECT_EQ(first_plan.generation_rows.at(0).locator.run_segment_sequence, 1u);
    EXPECT_EQ(first_plan.generation_rows.at(0).locator.lineage_segment_sequence, 1u);
    EXPECT_EQ(segments_of(first_plan, StreamKind::Run).at(0)->columns.peers.size(), 1u);

    const std::string lineage_id = first.run_lineage->lineage_id();
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    const WritePlan second_plan = publish(world, "increment with a lineage head", second);
    EXPECT_TRUE(second_plan.generation_rows.empty());
    EXPECT_EQ(second_plan.lineage_moves.at(0).expected,
              std::optional<RefTuple>(RefTuple{1, std::nullopt, first.run_lineage->id()}));
    return LineageRun{std::move(first), std::move(second), lineage_id};
}

TEST_P(MemoryV3CodecShapes, ALineageRunATakeoverAndAGenerationSuccessorRoundTrip) {
    World world(GetParam());
    const LineageRun lineage = publish_lineage_run(world);
    const std::string& lineage_id = lineage.lineage_id;
    take_over(world, "takeover of a run with a lineage", "lin-1");

    // The successor generation: a new run in the same lineage, carrying a replacement receipt.
    auto successor = first_pub("lin-2", solo_budget(), 30);
    {
        const auto& previous = world.typed.lineages.at(lineage_id);
        const auto& run      = successor.run_record;
        ProgramReplacementReceiptData receipt;
        receipt.owner_scope                  = kOwner;
        receipt.lineage_id                   = lineage_id;
        receipt.source_generation            = previous.active_generation();
        receipt.source_generation_id         = previous.active_generation_id();
        receipt.source_lineage_head_id       = previous.id();
        receipt.source_run_id                = "lin-1";
        receipt.source_run_record_id         = previous.active_run_record_id();
        receipt.source_journal_head          = previous.active_journal_head();
        receipt.source_program_version_id    = digest('1');
        receipt.source_bundle_id             = digest('2');
        receipt.checkpoint_coordinate_id     = digest('8');
        receipt.checkpoint_entry_id          = digest('9');
        receipt.handoff_value_identity       = digest('a');
        receipt.target_generation            = previous.active_generation() + 1;
        receipt.target_run_id                = "lin-2";
        receipt.target_program_version_id    = digest('1');
        receipt.target_bundle_id             = digest('2');
        receipt.target_input_identity        = digest('d');
        receipt.target_invocation_id         = digest('e');
        receipt.target_binding_fingerprint   = digest('f');
        receipt.target_initial_run_record_id = run.id();
        receipt.target_initial_journal_head  = successor.journal_record.id;
        auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            kOwner, lineage_id, previous.active_generation() + 1, "lin-2", digest('1'), digest('2'), run.id(),
            successor.journal_record.id, previous.active_generation_id(), run.created_at_ms(), 0,
            ProgramReplacementReceipt(std::move(receipt))});
        successor.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            kOwner, lineage_id, previous.root_run_id(), generation.generation(), generation.id(), run.id(),
            successor.journal_record.id, successor.journal_record.remaining_budget,
            successor.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(), run.updated_at_ms()});
        successor.run_generation = std::move(generation);
    }
    const WritePlan successor_plan = publish(world, "first publication of a generation successor", successor, unchecked());
    ASSERT_EQ(successor_plan.generation_rows.size(), 1u);
    EXPECT_EQ(successor_plan.generation_rows.at(0).generation, 2u);
    EXPECT_EQ(successor_plan.generation_rows.at(0).locator.run_ordinal, world.run("lin-2"));
    EXPECT_EQ(successor_plan.generation_rows.at(0).locator.lineage_segment_sequence, 4u);
    EXPECT_EQ(world.layout.run_lineage(world.run("lin-2")), std::optional<std::uint64_t>(world.lineage(lineage_id)));

    // The successor goes on in the same lineage.
    auto third = next_pub(successor, 60);
    attach_same_generation_lineage(third, world.typed.lineages.at(lineage_id));
    publish(world, "increment of the successor", third, unchecked());
    expect_no_duplicate_history(world, {"lin-1", "lin-2"}, {lineage_id});
}

// A fork: its own lineage and the debited head of the source's lineage, in two lineage segments.
TEST_P(MemoryV3CodecShapes, AForkWritesItsOwnLineageAndTheDebitedSourceLineageIntoTwoLineageSegments) {
    World world(GetParam());
    const LineageRun lineage = publish_lineage_run(world);
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                             kOwner, "lin-1", digest('1'), "checkpoint-1", digest('1'),
                             ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::nullopt, json{{"resume", true}});
    auto fork = with_run_data(first_pub("fork-1", solo_budget(), 40),
                              [&](ProgramRunRecordData& data) { data.fork_receipt = receipt; });
    attach_initial_lineage(fork);
    fork.fork_source_lineage = debited_head(world.typed.lineages.at(lineage.lineage_id), 40);
    const WritePlan fork_plan = publish(world, "fork: its own lineage and the debited source lineage", fork, unchecked());
    EXPECT_EQ(segments_of(fork_plan, StreamKind::Lineage).size(), 2u);
    EXPECT_EQ(segments_of(fork_plan, StreamKind::Run).at(0)->columns.peers.size(), 2u);
    for (const PlannedSegment* segment : segments_of(fork_plan, StreamKind::Lineage)) {
        const bool own = segment->key.subject == world.lineage(fork.run_lineage->lineage_id());
        EXPECT_EQ(segment->entries.size(), own ? 2u : 1u) << "the own lineage holds the generation and its head, the source its head";
        EXPECT_EQ(segment->columns.generation_ordinal.has_value(), own);
    }
    expect_no_duplicate_history(world, {"lin-1", "fork-1"}, {lineage.lineage_id, fork.run_lineage->lineage_id()});
}

// A recorded replay: the same two lineage segments, and never together with a fork.
TEST_P(MemoryV3CodecShapes, ARecordedReplayWritesItsOwnLineageAndTheDebitedSourceLineageIntoTwoLineageSegments) {
    World world(GetParam());
    const LineageRun lineage = publish_lineage_run(world);
    auto replay = with_run_data(first_pub("replay-1", solo_budget(), 50),
                                [&](ProgramRunRecordData& data) { data.recorded_binding_set_fingerprint = digest('4'); });
    attach_initial_lineage(replay);
    replay.recorded_replay_source_lineage = debited_head(world.typed.lineages.at(lineage.lineage_id), 50);
    replay.recorded_replay_source = ProgramRecordedReplaySource{"lin-1", digest('e'), digest('f'),
                                                                replay.recorded_replay_source_lineage->id()};
    const WritePlan replay_plan = publish(world, "recorded replay: its own lineage and the debited source lineage", replay, unchecked());
    EXPECT_EQ(segments_of(replay_plan, StreamKind::Lineage).size(), 2u);
    EXPECT_EQ(segments_of(replay_plan, StreamKind::Run).at(0)->columns.peers.size(), 2u);
    expect_no_duplicate_history(world, {"lin-1", "replay-1"}, {lineage.lineage_id, replay.run_lineage->lineage_id()});

    // A publication that names both sources is refused.
    auto both = with_run_data(first_pub("both-1", solo_budget(), 60),
                              [&](ProgramRunRecordData& data) { data.recorded_binding_set_fingerprint = digest('4'); });
    attach_initial_lineage(both);
    both.fork_source_lineage            = debited_head(world.typed.lineages.at(lineage.lineage_id), 60);
    both.recorded_replay_source_lineage = both.fork_source_lineage;
    both.recorded_replay_source = ProgramRecordedReplaySource{"lin-1", digest('e'), digest('f'), both.fork_source_lineage->id()};
    ProgramTransitionPublication unvalidated = both;
    auto request_bytes = std::string("not canonical: the plan refuses before it reads them");
    transition::TransitionPlan plan;
    transition::TransitionRequest request{kOwner, "", 1, unvalidated, request_bytes, nullptr, nullptr, nullptr, nullptr, true};
    PublicationWrite write{request, plan, std::nullopt, std::nullopt};
    const std::string before = world.layout.describe();
    Stage stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::ForkAndReplay, [&] { (void)world.codec.plan_publication(stage, world.layout, write); });
    ASSERT_TRUE(stage.check().ok());
    EXPECT_TRUE(stage.commit());
    EXPECT_EQ(world.layout.describe(), before) << "the refused plan named no owner, run or lineage in its stage";
}

// ---- child relations ------------------------------------------------------------------------------------------------
TEST_P(MemoryV3CodecShapes, ChildRelationRowsAreWrittenByPublicationsAndByStandaloneWrites) {
    World world(GetParam());
    const auto parent = first_pub("run-1", parent_budget(), 10);
    publish(world, "first publication of a parent", parent);

    const auto x1 = child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
    const WritePlan insert = relation_write(world, "standalone relation insert", "run-1", [&](ScenarioReads& reads) {
        return transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
    });
    ASSERT_EQ(insert.segments.size(), 1u);
    EXPECT_EQ(insert.segments.at(0).key.sequence, 1u) << "the relation sequence is the head's epoch";
    EXPECT_FALSE(insert.relation_moves.at(0).expected.has_value());
    EXPECT_TRUE(insert.segments.at(0).columns.peers.empty());
    ASSERT_EQ(insert.child_rows.size(), 1u);

    // A child with a spawn row, and a grandchild under it.
    auto c_first = first_pub("child-c", child_grant(), 20, "run-1", 1);
    const auto c_row = child_record("child-c", child_grant(), "run-1", 1, ProgramChildState::Dispatched);
    c_first.child_relations = ProgramChildRelationPart{};
    c_first.child_relations->spawn = ProgramChildRelationSpawn{"run-1", 1, c_row};
    const WritePlan spawn = publish(world, "child first publication with a spawn row", c_first);
    ASSERT_EQ(segments_of(spawn, StreamKind::Relation).size(), 1u);
    EXPECT_EQ(segments_of(spawn, StreamKind::Relation).at(0)->key.sequence, 2u);
    EXPECT_TRUE(segments_of(spawn, StreamKind::Relation).at(0)->columns.peers.empty());
    EXPECT_EQ(spawn.relation_moves.at(0).expected->sequence, 1u);

    auto g_first = first_pub("child-g", leaf_grant(), 25, "child-c", 2);
    g_first.child_relations = ProgramChildRelationPart{};
    g_first.child_relations->spawn =
        ProgramChildRelationSpawn{"child-c", 1, child_record("child-g", leaf_grant(), "child-c", 2, ProgramChildState::Dispatched)};
    publish(world, "grandchild first publication with a spawn row", g_first);

    relation_write(world, "standalone relation update, Publishing to Dispatched", "run-1", [&](ScenarioReads& reads) {
        auto next  = x1;
        next.state = ProgramChildState::Dispatched;
        return transition::plan_relation_update(reads, kOwner, "run-1", 1, std::nullopt, next, nullptr);
    });
    const WritePlan ended = relation_write(world, "standalone relation update with a terminal result", "run-1",
                                           [&](ScenarioReads& reads) {
        auto next            = x1;
        next.state           = ProgramChildState::Cancelled;
        next.terminal_result = record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);
        return transition::plan_relation_update(reads, kOwner, "run-1", 1, std::nullopt, next, nullptr);
    });
    EXPECT_TRUE(ended.segments.at(0).columns.peers.empty()) << "the result is restated: no run segment is in the transaction";
    {
        std::size_t results = 0;
        for (const SegmentEntry& entry : ended.segments.at(0).entries) {
            results += find_format_code(static_cast<std::uint32_t>(entry.format_code))->reference_only ? 1u : 0u;
        }
        EXPECT_EQ(results, 1u);
    }

    // The child ends: the completion of its row in the parent's set, and the close of its own set.
    auto c_done = terminal_pub(c_first, 40);
    auto c_completed = c_row;
    c_completed.state           = ProgramChildState::Completed;
    c_completed.terminal_result = c_done.run_record.terminal_result();
    c_done.child_relations = ProgramChildRelationPart{};
    c_done.child_relations->completion = ProgramChildRelationCompletion{"run-1", 1, std::nullopt, c_completed};
    const WritePlan completion = publish(world, "child terminal publication: completion and close", c_done);
    const auto relations = segments_of(completion, StreamKind::Relation);
    ASSERT_EQ(relations.size(), 2u) << "the parent's set and the child's own set";
    for (const PlannedSegment* segment : relations) {
        if (segment->key.subject == world.run("run-1")) {
            ASSERT_EQ(segment->columns.peers.size(), 1u) << "the completion row names the child's result in its run segment";
            EXPECT_EQ(segment->columns.peers.at(0).kind, StreamKind::Run);
            EXPECT_TRUE(segment->columns.child_run_ordinal.has_value());
        } else {
            EXPECT_EQ(segment->key.subject, world.run("child-c"));
            EXPECT_TRUE(segment->columns.peers.empty());
            EXPECT_FALSE(segment->columns.child_run_ordinal.has_value()) << "a close holds a head and no row";
            EXPECT_EQ(segment->entries.size(), 1u);
        }
    }

    // The parent ends: its set closes.
    const WritePlan closed = publish(world, "parent terminal publication: close", terminal_pub(parent, 50));
    EXPECT_EQ(segments_of(closed, StreamKind::Relation).size(), 1u);
    EXPECT_EQ(world.layout.head_sequence(StreamKind::Relation, world.run("run-1")), std::optional<std::uint64_t>(6));
    EXPECT_EQ(world.layout.head_sequence(StreamKind::Relation, world.run("child-c")), std::optional<std::uint64_t>(2));

    // The whole parent set replays: six relation segments, each decoding.
    const auto replayed = world.codec.replay_relation_stream(world.layout, world.relation("run-1"));
    ASSERT_EQ(replayed.size(), 6u);
    EXPECT_TRUE(replayed.back().head->closed());
    expect_no_duplicate_history(world, {"run-1", "child-c", "child-g"}, {});
}

// ---- fixtures: a synthesis record, and a safe point with its capsule ----------------------------------------------
TEST_P(MemoryV3CodecShapes, ASynthesisRecordAndASafePointCapsuleAreIndexedAndReadBack) {
    {
        World world(GetParam());
        world.scope = "owner-golden";
        const WritePlan plan = publish(world, "first publication with a synthesis record, a lineage and a generation",
                                       record_v3_cases::child_synthesis_publication(false), unchecked());
        ASSERT_EQ(plan.synthesis_rows.size(), 1u);
        ASSERT_EQ(plan.generation_rows.size(), 1u);
    }
    World world(GetParam());
    auto start = first_pub("capsule-run", solo_budget(), 10);
    attach_initial_lineage(start);
    const auto lease = lease_for(start, digest('6'));
    PublishOptions acquire;
    acquire.next_lease = lease;
    publish(world, "first publication with a lineage, lease acquired", start, acquire);
    auto safe = next_pub(start, 20);
    attach_same_generation_lineage(safe, *start.run_lineage);
    PublishOptions point = unchecked();
    point.expected_lease = lease;
    point.capsule        = record_v3_cases::graph_migration_capsule();
    const WritePlan plan = publish(world, "safe point: the capsule stored, the lease released", safe, point);
    ASSERT_EQ(plan.capsule_rows.size(), 1u);
    EXPECT_EQ(plan.capsule_rows.at(0).digest, index_digest(point.capsule->source_lineage_head_id()));
    EXPECT_FALSE(plan.run_moves.at(0).next.lease_id.has_value());
    EXPECT_EQ(world.layout.capsule_segment(world.owner(), world.run("capsule-run"),
                                           index_digest(point.capsule->source_lineage_head_id())),
              std::optional<std::uint64_t>(2));
    expect_no_duplicate_history(world, {"capsule-run"}, {start.run_lineage->lineage_id()});
}

TEST_P(MemoryV3CodecShapes, ARecordedReplayFromTheFixturesRoundTripsWithItsSynthesisRecord) {
    World world(GetParam());
    world.scope = "owner-golden";
    const WritePlan plan = publish(world, "recorded replay with a synthesis record (fixture)",
                                   record_v3_cases::publication_v7(true), unchecked());
    EXPECT_EQ(segments_of(plan, StreamKind::Lineage).size(), 2u);
    EXPECT_EQ(plan.synthesis_rows.size(), 1u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Frames: each segment sits at its frame position, and a point read fetches exactly its frame.
// ---------------------------------------------------------------------------------------------------------------------

class RecordingSource final : public SegmentSource {
public:
    explicit RecordingSource(SegmentSource& inner) : inner_(inner) {}
    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override {
        for (const SegmentKey& key : keys) fetched.push_back(key);
        return inner_.fetch(keys);
    }
    std::vector<SegmentKey> fetched;

private:
    SegmentSource& inner_;
};

TEST_P(MemoryV3CodecShapes, SegmentKDecodesFromItsFrameStartThroughK) {
    World world(GetParam());
    std::vector<ProgramTransitionPublication> pubs{first_pub("run-1", solo_budget(), 10)};
    for (std::uint64_t n = 2; n <= 11; ++n) pubs.push_back(next_pub(pubs.back(), 10 + static_cast<std::int64_t>(n)));
    for (const auto& pub : pubs) publish(world, "plain increment", pub);
    const std::uint64_t run = world.run("run-1");
    const StreamReadEnv env = world.codec.read_env();
    for (std::uint64_t n = 1; n <= 11; ++n) {
        SCOPED_TRACE("segment " + std::to_string(n));
        const auto record = world.layout.stream(StreamKind::Run, run).at(n);
        ASSERT_TRUE(record);
        const SegmentHeader header = decode_segment_header(record->segment.header);
        EXPECT_EQ(header.index_in_frame, (n - 1) % world.k);
        EXPECT_EQ(world.codec.write_profile().restart_frame_k, std::optional<std::uint64_t>(world.k));

        const SegmentKey      key{StreamKind::Run, run, n};
        StreamSnapshotSource  snapshot = world.layout.capture_point_read(key);
        RecordingSource       source(snapshot);
        PointRead             read = assemble_point_read(env, source, key);
        (void)read;
        std::set<std::uint64_t> fetched;
        for (const SegmentKey& fetched_key : source.fetched) {
            ASSERT_EQ(fetched_key.kind, StreamKind::Run);
            fetched.insert(fetched_key.sequence);
        }
        std::set<std::uint64_t> expected{1};
        for (std::uint64_t s = n - header.index_in_frame; s <= n; ++s) expected.insert(s);
        EXPECT_EQ(fetched, expected);

        const RunSegmentContent content = world.codec.read_run_segment(world.layout, run, n);
        EXPECT_EQ(content.publication->serialize_canonical(), pubs.at(static_cast<std::size_t>(n - 1)).serialize_canonical());
    }
    const auto replayed = world.codec.replay_run_stream(world.layout, run);
    ASSERT_EQ(replayed.size(), 11u);
    for (std::size_t i = 0; i < replayed.size(); ++i) EXPECT_EQ(replayed.at(i).sequence, i + 1);
}

// A reference-only record (a result the run record keeps) is restated at most once per frame.
TEST_P(MemoryV3CodecShapes, AReferenceOnlyRecordIsRestatedOnceAFrameAndAHistoryRecordNever) {
    World world(GetParam());
    const auto start       = first_pub("run-1", solo_budget(), 10);
    publish(world, "first", start);
    std::vector<ProgramTransitionPublication> pubs{interrupted_effect_pub(start)};
    publish(world, "interrupted", pubs.back());
    for (std::int64_t n = 0; n < 8; ++n) {
        pubs.push_back(retained_result_pub(pubs.back(), 30 + n));
        publish(world, "kept result", pubs.back(), unchecked());
    }
    const std::uint64_t result_code = find_format(kResultFormat)->code;
    const std::uint64_t run         = world.run("run-1");
    StreamSnapshotSource source = world.layout.capture({StreamId{StreamKind::Run, run}});
    const StreamReadEnv  env    = world.codec.read_env();
    StreamReplay         replay(env, source, StreamKind::Run, run, 10);
    while (std::optional<ReplayedSegment> next = replay.next()) {
        std::size_t results = 0;
        for (const SegmentEntry& entry : next->entries) results += entry.format_code == result_code ? 1u : 0u;
        if (next->sequence < 2) {
            EXPECT_EQ(results, 0u);
        } else {
            const bool restated = next->sequence == 2 || next->header.index_in_frame == 0;
            EXPECT_EQ(results, restated ? 1u : 0u) << "segment " << next->sequence;
        }
    }
    EXPECT_TRUE(duplicate_entries(world, StreamKind::Run, run).empty());
}

// ---------------------------------------------------------------------------------------------------------------------
// No publication embeds an unchanged record of another stream that is not reference-only: every record the shape tests
// write is new to its stream, which the scan of the stream finds. The scan is able to fail: a history record embedded
// again outside the frame's window is found by it.
// Inside the frame a record that is already there is named by its id: the encoder writes no second copy.
TEST(MemoryV3CodecHistory, AnEventEmbeddedAgainInsideTheFrameIsNamedByIdAndNotWrittenAgain) {
    World world(8);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, "first", start);
    auto second   = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    publish(world, "second, with its own event", second, unchecked());
    auto again   = next_pub(second, 30);
    again.events = second.events;
    auto      prepared = prepare(world, again, unchecked());
    Stage     stage    = world.layout.begin_stage();
    WritePlan plan     = world.codec.plan_publication(stage, world.layout, prepared->write());
    const std::uint32_t event_code = find_format(kEventFormat)->code;
    for (const PlannedSegment& segment : plan.segments) {
        for (const SegmentEntry& entry : segment.entries) EXPECT_NE(entry.format_code, event_code);
    }
    stage_and_commit(world, stage, plan);
    EXPECT_TRUE(duplicate_entries(world, StreamKind::Run, world.run("run-1")).empty());
}

TEST(MemoryV3CodecHistory, AHistoryRecordEmbeddedAgainLeavesASecondCopyThatTheScanFinds) {
    World world(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, "first", start);
    auto second   = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    publish(world, "second, with its own event", second, unchecked());
    auto again   = next_pub(second, 30);
    again.events = second.events;  // the event of the second publication, embedded again outside the frame's window
    auto prepared = prepare(world, again, unchecked());
    Stage stage   = world.layout.begin_stage();
    WritePlan plan = world.codec.plan_publication(stage, world.layout, prepared->write());
    // Outside the window nothing tells the old record from a new one: it is written as an entry.
    const std::uint32_t event_code = find_format(kEventFormat)->code;
    std::size_t         written = 0;
    for (const PlannedSegment& segment : plan.segments) {
        for (const SegmentEntry& entry : segment.entries) written += entry.format_code == event_code ? 1u : 0u;
    }
    EXPECT_EQ(written, 1u);
    stage_and_commit(world, stage, plan);
    EXPECT_FALSE(duplicate_entries(world, StreamKind::Run, world.run("run-1")).empty())
        << "the scan must find the second copy";
}

// ---------------------------------------------------------------------------------------------------------------------
// The compare-and-swap, the profile, and the refusals of the plan.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3CodecWriter, AStagePlannedBeforeAnotherCommitIsRefusedByItsOwnCompareAndSwap) {
    World world(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, "first", start);

    auto late  = prepare(world, next_pub(start, 20));
    Stage late_stage = world.layout.begin_stage();
    WritePlan late_plan = world.codec.plan_publication(late_stage, world.layout, late->write());
    MemoryV3Codec::apply_write_plan(late_stage, late_plan);

    // Another transaction moves the ref first (through the convenience that returns a stage).
    auto winner = prepare(world, next_pub(start, 21));
    Stage won   = world.codec.write_publication(world.layout, winner->write());
    ASSERT_TRUE(won.check().ok());
    ASSERT_TRUE(won.commit());
    record_typed(world.typed, *winner);

    const std::string before  = world.layout.describe();
    const StageVerdict verdict = late_stage.check();
    EXPECT_EQ(verdict.kind, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 1u);
    EXPECT_TRUE(verdict.refs.at(0).sequence_differs);
    EXPECT_TRUE(verdict.refs.at(0).head_id_differs);
    EXPECT_FALSE(verdict.refs.at(0).fence_differs);
    EXPECT_FALSE(late_stage.commit());
    EXPECT_EQ(world.layout.describe(), before);

    // A plan made now, against the typed state the first publication left, disagrees with the layout.
    Stage stale_stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::RunSequenceMismatch, [&] {
        (void)world.codec.plan_publication(stale_stage, world.layout, late->write());
    });
}

// The expected tuple comes from the typed state the transaction was validated against, not from the layout: a
// publication validated against another head of the same sequence is refused when it is planned, where a tuple read from
// the layout would agree with the layout and let it commit.
TEST(MemoryV3CodecWriter, APublicationValidatedAgainstAnotherHeadOfTheSameSequenceIsRefusedWhenPlanned) {
    World world(1);
    publish(world, "first", first_pub("run-1", solo_budget(), 10));

    World       ghost(1);
    const auto  ghost_start = first_pub("run-1", solo_budget(), 11);
    publish(ghost, "first, in another world", ghost_start);
    auto prepared = prepare(ghost, next_pub(ghost_start, 20));

    Stage refused = world.layout.begin_stage();
    expect_write_refused(RefusalReason::RunRefDisagrees, [&] {
        (void)world.codec.plan_publication(refused, world.layout, prepared->write());
    });
    Stage own = ghost.layout.begin_stage();
    EXPECT_NO_THROW((void)ghost.codec.plan_publication(own, ghost.layout, prepared->write()));
}

TEST(MemoryV3CodecWriter, TheWriteProfileComesFromTheConfigurationAndAStreamedCodecIsRefused) {
    MemoryV3Codec codec;
    EXPECT_EQ(codec.write_profile().restart_frame_k, std::optional<std::uint64_t>(schema_data().configuration.restart_frame_k));
    EXPECT_EQ(codec.write_profile().codec_id, static_cast<std::uint64_t>(schema_data().configuration.write_codec));
    EXPECT_FALSE(codec.write_profile().dictionary_id.has_value());
    EXPECT_FALSE(codec.write_profile().level.has_value());
    EXPECT_FALSE(codec.write_profile().window_log.has_value());

    for (const std::uint64_t k : {1u, 2u, 8u}) {
        MemoryV3Codec sized(config_with_k(k));
        EXPECT_EQ(sized.write_profile().restart_frame_k, std::optional<std::uint64_t>(k));
    }

    auto streamed = schema_data().configuration;
    for (const CodecEntry& entry : schema_data().codecs) {
        if (entry.construction != DeclaredCodec::None) streamed.write_codec = entry.id;
    }
    ASSERT_NE(streamed.write_codec, schema_data().configuration.write_codec) << "the registry declares a streamed codec";
    try {
        MemoryV3Codec refused(streamed);
        ADD_FAILURE() << "a streamed write codec must be refused";
    } catch (const RecordV3Error& error) {
        EXPECT_EQ(error.code(), RecordV3ErrorCode::CodecUnavailable);
    }

    auto no_frame = schema_data().configuration;
    no_frame.restart_frame_k = 0;
    EXPECT_THROW(MemoryV3Codec{no_frame}, std::invalid_argument);
}

TEST(MemoryV3CodecWriter, TheWriteProfileCarriesTheDeclaredWriteContainerVersion) {
    MemoryV3Codec codec;
    EXPECT_EQ(codec.rules().write_container_version, schema_data().write_container_version);
    EXPECT_EQ(codec.write_profile().container_version, codec.rules().write_container_version);
    EXPECT_EQ(codec.profiles().at(codec.write_profile_id()).container_version,
              codec.rules().write_container_version);

    World world(1);
    publish(world, "first", first_pub("run-1", solo_budget(), 10));
    const auto head = world.layout.stream(StreamKind::Run, world.run("run-1")).at(1);
    ASSERT_NE(head, nullptr);
    const std::uint64_t stored_profile_id = decode_segment_header(head->segment.header).profile_id;
    EXPECT_EQ(world.codec.profiles().at(stored_profile_id).container_version,
              world.codec.rules().write_container_version);
}

TEST(MemoryV3CodecWriter, ASegmentTheLayoutDoesNotHoldIsRefusedOnRead) {
    World world(1);
    publish(world, "first", first_pub("run-1", solo_budget(), 10));
    for (const std::uint64_t sequence : {std::uint64_t{0}, std::uint64_t{2}}) {
        EXPECT_EQ(corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), sequence); }),
                  std::optional<CorruptReason>(CorruptReason::SegmentNotHeld));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Columns against bodies: each column is changed together with the index row that names it, so that the layout accepts
// the stage, and the read must refuse the stored segment. Each test runs the same flow untouched as its control.
// ---------------------------------------------------------------------------------------------------------------------

template <typename Case>
void expect_tamper_refused(CorruptReason expected, Case&& run_case) {
    EXPECT_FALSE(run_case(false).has_value()) << "the untouched transaction reads back";
    const std::optional<CorruptReason> got = run_case(true);
    ASSERT_TRUE(got.has_value()) << "the tampered transaction is refused on read";
    EXPECT_EQ(*got, expected);
}

// Plans `publication` on `world`, lets `tamper` change the plan, and stages and commits it: the layout must accept it.
std::unique_ptr<PreparedPublication> stage_tampered(World& world, const ProgramTransitionPublication& publication,
                                                    const PublishOptions& options, const std::function<void(WritePlan&, Stage&)>& tamper) {
    auto prepared = prepare(world, publication, options);
    Stage     stage = world.layout.begin_stage();
    WritePlan plan  = world.codec.plan_publication(stage, world.layout, prepared->write());
    if (tamper) tamper(plan, stage);
    stage_and_commit(world, stage, plan);
    record_typed(world.typed, *prepared);
    return prepared;
}

TEST(MemoryV3CodecColumns, TheRunRefHeadIdIsComparedWithTheJournalRecord) {
    expect_tamper_refused(CorruptReason::RefHeadId, [](bool tamper) {
        World world(1);
        (void)stage_tampered(world, first_pub("run-1", solo_budget(), 10), {},
                             [&](WritePlan& plan, Stage&) { if (tamper) plan.run_moves.at(0).next.head_id = digest('e'); });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheRunRefFenceIsComparedWithTheJournalRecord) {
    expect_tamper_refused(CorruptReason::RefFence, [](bool tamper) {
        World world(1);
        (void)stage_tampered(world, first_pub("run-1", solo_budget(), 10), {},
                             [&](WritePlan& plan, Stage&) { if (tamper) plan.run_moves.at(0).next.fence += 1; });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheRunRefLeaseColumnsAreComparedWithTheLeaseEntry) {
    expect_tamper_refused(CorruptReason::LeaseColumns, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        PublishOptions options;
        options.next_lease = lease_for(start, digest('6'));
        (void)stage_tampered(world, start, options,
                             [&](WritePlan& plan, Stage&) { if (tamper) plan.run_moves.at(0).next.lease_id = digest('e'); });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    });
}

// Appends to the run segment of `plan` an entry that no reader of the segment parses: a copy of one of its record entries
// that is neither the publication root, nor a lease, nor a capsule. With `break_own_id` the copy keeps its body and carries
// an own id that is not the id of that body.
void append_unreferenced_entry(World& world, WritePlan& plan, bool break_own_id) {
    for (PlannedSegment& planned : plan.segments) {
        if (planned.key.kind != StreamKind::Run) continue;
        const record_v3::DecodedSegment decoded = record_v3::decode_segment(planned.segment, world.codec.profiles(), world.codec.rules());
        std::vector<SegmentEntry>       entries = decoded.entries;
        std::optional<SegmentEntry>     copy;
        for (const SegmentEntry& entry : entries) {
            const FormatEntry* format = find_format_code(static_cast<std::uint32_t>(entry.format_code));
            if (format == nullptr || !entry.own_id || format->transaction_root) continue;
            if (format->format == ProgramExecutionLease::format_name() || format->format == GraphMigrationCapsule::format_name()) continue;
            copy = entry;
            break;
        }
        must(copy.has_value(), "the run segment holds no record entry to copy");
        if (break_own_id) (*copy->own_id)[0] = static_cast<char>((*copy->own_id)[0] ^ 0x01);
        entries.push_back(std::move(*copy));
        planned.segment = record_v3::encode_segment(decoded.header.profile_id, decoded.header.index_in_frame, entries,
                                                    world.codec.profiles(), world.codec.rules());
        planned.entries = entries;
    }
}

// A run whose first publication carries an unreferenced entry as `break_own_id` says (none when empty), read back by a point
// read of its segment and by the public head read over the same layout.
struct UnreferencedEntryReads {
    std::optional<RecordV3ErrorCode> point;
    std::optional<RecordV3ErrorCode> head;
};
UnreferencedEntryReads read_after_unreferenced_entry(std::optional<bool> break_own_id) {
    World world(1);
    (void)stage_tampered(world, first_pub("run-1", solo_budget(), 10), {}, [&](WritePlan& plan, Stage&) {
        if (break_own_id) append_unreferenced_entry(world, plan, *break_own_id);
    });
    MemoryV3LayoutAdapter adapter(world.layout);
    const V3Reader        reader(make_v3_codec_env(world.codec), adapter);
    UnreferencedEntryReads out;
    out.point = decode_refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    out.head  = decode_refusal_of([&] { (void)reader.current_run(kOwner, "run-1", "", false); });
    return out;
}

TEST(MemoryV3CodecColumns, AnEntryNoReaderParsesStillHasItsOwnIdVerified) {
    const auto untouched = read_after_unreferenced_entry(std::nullopt);
    EXPECT_FALSE(untouched.point.has_value()) << "the untouched segment reads back by a point read";
    EXPECT_FALSE(untouched.head.has_value()) << "the untouched segment reads back by a head read";
    const auto broken = read_after_unreferenced_entry(true);
    EXPECT_EQ(broken.point, std::optional<RecordV3ErrorCode>(RecordV3ErrorCode::IdMismatch)) << "point read";
    EXPECT_EQ(broken.head, std::optional<RecordV3ErrorCode>(RecordV3ErrorCode::IdMismatch)) << "head read";
}

TEST(MemoryV3CodecColumns, TheLineageRefHeadIdIsComparedWithTheLineageHead) {
    expect_tamper_refused(CorruptReason::RefHeadId, [](bool tamper) {
        World world(1);
        auto first = first_pub("run-1", solo_budget(), 10);
        attach_initial_lineage(first);
        (void)stage_tampered(world, first, {}, [&](WritePlan& plan, Stage&) {
            if (tamper) plan.lineage_moves.at(0).next.head_id = digest('e');
        });
        return corruption_of([&] { (void)world.codec.read_lineage_segment(world.layout, world.lineage(first.run_lineage->lineage_id()), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheGenerationOrdinalColumnIsComparedWithTheGeneration) {
    expect_tamper_refused(CorruptReason::GenerationColumn, [](bool tamper) {
        World world(1);
        auto first = first_pub("run-1", solo_budget(), 10);
        attach_initial_lineage(first);
        (void)stage_tampered(world, first, {}, [&](WritePlan& plan, Stage&) {
            if (!tamper) return;
            for (PlannedSegment& segment : plan.segments) {
                if (segment.key.kind == StreamKind::Lineage) segment.columns.generation_ordinal = 2;
            }
            plan.generation_rows.at(0).generation = 2;
        });
        return corruption_of([&] { (void)world.codec.read_lineage_segment(world.layout, world.lineage(first.run_lineage->lineage_id()), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheEffectIdIndexKeyIsComparedWithTheEffectsOfTheSegment) {
    expect_tamper_refused(CorruptReason::EffectRow, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        publish(world, "first", start);
        (void)stage_tampered(world, interrupted_effect_pub(start), {}, [&](WritePlan& plan, Stage&) {
            if (tamper) plan.effect_rows.at(0).digest = index_digest("another-effect");
        });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); });
    });
}

TEST(MemoryV3CodecColumns, TheSynthesisHeadIndexKeyIsComparedWithTheSynthesisRecords) {
    expect_tamper_refused(CorruptReason::SynthesisRow, [](bool tamper) {
        World world(1);
        world.scope = "owner-golden";
        const auto publication = record_v3_cases::child_synthesis_publication(false);
        (void)stage_tampered(world, publication, unchecked(), [&](WritePlan& plan, Stage&) {
            if (tamper) plan.synthesis_rows.at(0).digest = index_digest("another-head");
        });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-golden"), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheCapsuleIndexKeyIsComparedWithTheCapsule) {
    expect_tamper_refused(CorruptReason::CapsuleRow, [](bool tamper) {
        World world(1);
        const auto start = first_pub("capsule-run", solo_budget(), 10);
        const auto lease = lease_for(start, digest('6'));
        PublishOptions acquire;
        acquire.next_lease = lease;
        publish(world, "first", start, acquire);
        PublishOptions point = unchecked();
        point.expected_lease = lease;
        point.capsule        = record_v3_cases::graph_migration_capsule();
        (void)stage_tampered(world, next_pub(start, 20), point, [&](WritePlan& plan, Stage&) {
            if (tamper) plan.capsule_rows.at(0).digest = index_digest("another-head");
        });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("capsule-run"), 2); });
    });
}

TEST(MemoryV3CodecColumns, TheChildRunOrdinalColumnIsComparedWithTheRowsChild) {
    expect_tamper_refused(CorruptReason::ChildColumn, [](bool tamper) {
        World world(1);
        publish(world, "parent", first_pub("run-1", parent_budget(), 10));
        const auto x1 = child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
        ScenarioReads reads(world.typed);
        auto planned = transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
        RelationWrite write{kOwner, *planned.row, *planned.head, std::nullopt};
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_relation(stage, world.layout, write);
        if (tamper) {
            const std::uint64_t other = world.run("run-1");  // a run the tables hold, which is not the row's child
            plan.segments.at(0).columns.child_run_ordinal = other;
            plan.child_rows.at(0).child_run               = other;
        }
        stage_and_commit(world, stage, plan);
        return corruption_of([&] { (void)world.codec.read_relation_segment(world.layout, world.relation("run-1"), 1); });
    });
}

TEST(MemoryV3CodecColumns, TheRelationRefHeadIdIsComparedWithTheRelationHead) {
    expect_tamper_refused(CorruptReason::RefHeadId, [](bool tamper) {
        World world(1);
        publish(world, "parent", first_pub("run-1", parent_budget(), 10));
        const auto x1 = child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
        ScenarioReads reads(world.typed);
        auto planned = transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
        RelationWrite write{kOwner, *planned.row, *planned.head, std::nullopt};
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_relation(stage, world.layout, write);
        if (tamper) plan.relation_moves.at(0).next.head_id = digest('e');
        stage_and_commit(world, stage, plan);
        return corruption_of([&] { (void)world.codec.read_relation_segment(world.layout, world.relation("run-1"), 1); });
    });
}

// The epoch is the relation segment's sequence: a head of epoch 2 stored at sequence 1 (with the ref's head id changed
// to match, so that only the epoch differs) is refused.
TEST(MemoryV3CodecColumns, TheRelationSequenceIsComparedWithTheHeadsEpoch) {
    expect_tamper_refused(CorruptReason::RelationEpoch, [](bool tamper) {
        World world(1);
        publish(world, "parent", first_pub("run-1", parent_budget(), 10));
        const auto x1 = child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing);

        // The second write of the same set, planned in another world that already holds the first.
        World other(1);
        publish(other, "parent", first_pub("run-1", parent_budget(), 10));
        relation_write(other, "first row", "run-1", [&](ScenarioReads& reads) {
            return transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
        });
        auto dispatched = x1;
        dispatched.state = ProgramChildState::Dispatched;
        ScenarioReads other_reads(other.typed);
        auto second = transition::plan_relation_update(other_reads, kOwner, "run-1", 1, std::nullopt, dispatched, nullptr);
        RelationWrite second_write{kOwner, *second.row, *second.head, other.typed.heads.at("run-1")};
        Stage     other_stage = other.layout.begin_stage();
        WritePlan second_plan = other.codec.plan_relation(other_stage, other.layout, second_write);

        ScenarioReads reads(world.typed);
        auto planned = transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
        RelationWrite write{kOwner, *planned.row, *planned.head, std::nullopt};
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_relation(stage, world.layout, write);
        if (tamper) {
            plan.segments.at(0).segment = second_plan.segments.at(0).segment;
            plan.relation_moves.at(0).next.head_id = second_plan.relation_moves.at(0).next.head_id;
        }
        stage_and_commit(world, stage, plan);
        return corruption_of([&] { (void)world.codec.read_relation_segment(world.layout, world.relation("run-1"), 1); });
    });
}


// ---- the expected tuple of every ref move comes from the typed state ------------------------------------------------

TEST(MemoryV3CodecWriter, ATakeoverValidatedAgainstAnotherHeadIsRefusedWhenPlanned) {
    World world(1);
    publish(world, "first", first_pub("run-1", solo_budget(), 10));
    World ghost(1);
    publish(ghost, "first, in another world", first_pub("run-1", solo_budget(), 11));
    const auto& run     = ghost.typed.runs.at("run-1");
    const auto& journal = ghost.typed.journals.at("run-1");
    const auto  takeover = transition::prepare_takeover(kOwner, "run-1", journal.id, run.continuation().fence, run, journal);
    ASSERT_TRUE(takeover.has_value());
    const TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *takeover, nullptr};
    Stage stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::RunRefDisagrees, [&] { (void)world.codec.plan_takeover(stage, world.layout, write); });
    Stage own = ghost.layout.begin_stage();
    EXPECT_NO_THROW((void)ghost.codec.plan_takeover(own, ghost.layout, write));
}

TEST(MemoryV3CodecWriter, ALineageHeadValidatedAgainstAnotherPredecessorIsRefusedWhenPlanned) {
    World world(1);
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    publish(world, "first, with a lineage", first);
    World ghost(1);
    auto ghost_first = first_pub("lin-1", solo_budget(), 11);
    attach_initial_lineage(ghost_first);
    publish(ghost, "first, with a lineage, in another world", ghost_first);

    // A fork whose source debit names the head the other world holds.
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                             kOwner, "lin-1", digest('1'), "checkpoint-1", digest('1'),
                             ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::nullopt, json{{"resume", true}});
    auto fork = with_run_data(first_pub("fork-1", solo_budget(), 40),
                              [&](ProgramRunRecordData& data) { data.fork_receipt = receipt; });
    attach_initial_lineage(fork);
    fork.fork_source_lineage = debited_head(ghost.typed.lineages.at(first.run_lineage->lineage_id()), 40);
    auto prepared = prepare(world, fork, unchecked());
    Stage stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::LineageRefDisagrees, [&] {
        (void)world.codec.plan_publication(stage, world.layout, prepared->write());
    });
}

TEST(MemoryV3CodecWriter, ARelationWriteValidatedAgainstAnotherHeadIsRefusedWhenPlanned) {
    World world(1);
    publish(world, "parent", first_pub("run-1", parent_budget(), 10));
    relation_write(world, "insert x1", "run-1", [&](ScenarioReads& reads) {
        return transition::plan_relation_insert(reads, kOwner, "run-1", 1,
                                                child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing), false);
    });
    World ghost(1);
    publish(ghost, "parent, in another world", first_pub("run-1", parent_budget(), 10));
    relation_write(ghost, "insert y1", "run-1", [&](ScenarioReads& reads) {
        return transition::plan_relation_insert(reads, kOwner, "run-1", 1,
                                                child_record("y1", RunBudget{100, 10, 10, 1, 6, 6, 0, 0, 0}, "run-1", 1, ProgramChildState::Publishing), false);
    });
    // The heads differ at epoch 1 because the children hold different budgets.
    ScenarioReads reads(ghost.typed);
    auto planned = transition::plan_relation_insert(
        reads, kOwner, "run-1", 1, child_record("z1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing), false);
    ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied);
    const RelationWrite write{kOwner, *planned.row, *planned.head, ghost.typed.heads.at("run-1")};
    Stage stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::RelationRefDisagrees, [&] { (void)world.codec.plan_relation(stage, world.layout, write); });
}

// ---- the peers column ----------------------------------------------------------------------------------------------

TEST(MemoryV3CodecColumns, ADroppedPeerLeavesTheTaggedReferenceUnresolved) {
    const auto run_case = [](bool tamper) {
        World world(1);
        auto first = first_pub("run-1", solo_budget(), 10);
        attach_initial_lineage(first);
        (void)stage_tampered(world, first, {}, [&](WritePlan& plan, Stage&) {
            if (!tamper) return;
            for (PlannedSegment& segment : plan.segments) {
                if (segment.key.kind == StreamKind::Run) segment.columns.peers.clear();
            }
        });
        return decode_refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    };
    EXPECT_FALSE(run_case(false).has_value());
    EXPECT_EQ(run_case(true), std::optional<RecordV3ErrorCode>(RecordV3ErrorCode::MissingReference));
}

TEST(MemoryV3CodecColumns, APeerNoTagNamesIsRefused) {
    const auto run_case = [](bool tamper) {
        World world(1);
        publish(world, "parent", first_pub("run-1", parent_budget(), 10));
        auto c_first = first_pub("child-c", child_grant(), 20, "run-1", 1);
        c_first.child_relations = ProgramChildRelationPart{};
        c_first.child_relations->spawn =
            ProgramChildRelationSpawn{"run-1", 1, child_record("child-c", child_grant(), "run-1", 1, ProgramChildState::Dispatched)};
        (void)stage_tampered(world, c_first, {}, [&](WritePlan& plan, Stage&) {
            if (!tamper) return;
            std::optional<TransactionPeer> relation;
            for (const PlannedSegment& segment : plan.segments) {
                if (segment.key.kind == StreamKind::Relation) {
                    relation = TransactionPeer{segment.key.kind, segment.key.subject, segment.key.sequence};
                }
            }
            for (PlannedSegment& segment : plan.segments) {
                if (segment.key.kind == StreamKind::Run) segment.columns.peers.push_back(*relation);
            }
        });
        return decode_refusal_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("child-c"), 1); });
    };
    EXPECT_FALSE(run_case(false).has_value());
    EXPECT_EQ(run_case(true), std::optional<RecordV3ErrorCode>(RecordV3ErrorCode::UnusedPeer));
}


// ---- the latest-command column, both ways ---------------------------------------------------------------------------

// A run whose second publication carries a command; `tamper` edits that publication's run ref.
std::optional<CorruptReason> read_command_segment_after(const std::function<void(RunRef&)>& tamper) {
    World world(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    publish(world, "first", start);
    auto second     = next_pub(start, 20);
    second.commands = {command_for("run-1", 1)};
    (void)stage_tampered(world, second, {}, [&](WritePlan& plan, Stage&) {
        if (tamper) tamper(plan.run_moves.at(0).next);
    });
    return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); });
}

TEST(MemoryV3CodecColumns, ASegmentWithACommandNeedsTheLatestCommandColumnToNameItOrALaterOne) {
    EXPECT_FALSE(read_command_segment_after({}).has_value()) << "the untouched transaction reads back";
    EXPECT_EQ(read_command_segment_after([](RunRef& ref) { ref.latest_command_sequence = std::nullopt; }),
              std::optional<CorruptReason>(CorruptReason::CommandColumn))
        << "an empty column";
    EXPECT_EQ(read_command_segment_after([](RunRef& ref) { ref.latest_command_sequence = 1; }),
              std::optional<CorruptReason>(CorruptReason::CommandColumn))
        << "a column that names an earlier segment";
}

TEST(MemoryV3CodecColumns, ATakeoverCarriesTheLatestCommandColumnForwardUnchanged) {
    expect_tamper_refused(CorruptReason::CommandColumn, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        publish(world, "first", start);
        auto second     = next_pub(start, 20);
        second.commands = {command_for("run-1", 1)};
        publish(world, "increment with a command", second);
        TakeoverTamper alter;
        alter.read_back = false;
        if (tamper) alter.alter_plan = [](WritePlan& plan) { plan.run_moves.at(0).next.latest_command_sequence = std::nullopt; };
        take_over(world, "takeover", "run-1", std::nullopt, alter);
        return corruption_of([&] { (void)world.codec.replay_run_stream(world.layout, world.run("run-1")); });
    });
}


// ---- the lease columns of the head segment --------------------------------------------------------------------------
// The lease columns of a ref are exactly what the head segment's publication took: the lease it carries as an entry,
// with its own segment, or no lease when it carries none (a publication leaves a run with its next lease or with none).

TEST(MemoryV3CodecColumns, ASegmentThatTookALeaseNeedsTheLeaseColumnsToNameItAndItself) {
    expect_tamper_refused(CorruptReason::LeaseColumns, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        const auto lease1 = lease_for(start, digest('6'));
        PublishOptions acquire;
        acquire.next_lease = lease1;
        publish(world, "first, lease acquired", start, acquire);
        const auto second = next_pub(start, 20);
        PublishOptions replace = unchecked();
        replace.expected_lease = lease1;
        replace.next_lease     = lease_for(second, digest('7'));
        (void)stage_tampered(world, second, replace, [&](WritePlan& plan, Stage&) {
            if (tamper) plan.run_moves.at(0).next.lease_segment_sequence = 1;  // the previous lease's segment
        });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); });
    });
}

TEST(MemoryV3CodecColumns, ASegmentThatTookALeaseCannotLeaveTheLeaseColumnsClear) {
    expect_tamper_refused(CorruptReason::LeaseColumns, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        PublishOptions acquire;
        acquire.next_lease = lease_for(start, digest('6'));
        (void)stage_tampered(world, start, acquire, [&](WritePlan& plan, Stage&) {
            if (!tamper) return;
            plan.run_moves.at(0).next.lease_id               = std::nullopt;
            plan.run_moves.at(0).next.lease_segment_sequence = std::nullopt;
        });
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 1); });
    });
}


// ---- reads entered through an index row ------------------------------------------------------------------------------
// A row names a segment; the segment must hold the record the row is keyed by. An effect, synthesis or capsule case adds a
// row for a record the segment does not hold. A generation or child row is tied to its segment's column by the layout, so
// those cases change the column and the row together, and the segment's own columns refuse the read first.

TEST(MemoryV3CodecColumns, AnEffectIdRowNamesASegmentThatHoldsTheEffect) {
    expect_tamper_refused(CorruptReason::IndexRowRecord, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        publish(world, "first", start);
        (void)stage_tampered(world, interrupted_effect_pub(start), {}, [&](WritePlan& plan, Stage&) {
            if (tamper) {
                PlannedDigestRow extra = plan.effect_rows.at(0);
                extra.digest = index_digest("another-effect");
                plan.effect_rows.push_back(extra);
            }
        });
        return corruption_of([&] {
            const auto found = world.codec.read_by_effect_id(world.layout, world.owner(), world.run("run-1"),
                                                             tamper ? "another-effect" : "effect-one");
            if (!found || found->sequence != 2) throw std::runtime_error("the row names no segment 2");
        });
    });
}

TEST(MemoryV3CodecColumns, ASynthesisHeadRowNamesASegmentThatHoldsTheRecord) {
    expect_tamper_refused(CorruptReason::IndexRowRecord, [](bool tamper) {
        World world(1);
        world.scope = "owner-golden";
        const auto publication = record_v3_cases::child_synthesis_publication(false);
        (void)stage_tampered(world, publication, unchecked(), [&](WritePlan& plan, Stage&) {
            if (tamper) {
                PlannedDigestRow extra = plan.synthesis_rows.at(0);
                extra.digest = index_digest("another-head");
                plan.synthesis_rows.push_back(extra);
            }
        });
        return corruption_of([&] {
            const auto found = world.codec.read_by_synthesis_head(
                world.layout, world.owner(), world.run("run-golden"),
                tamper ? std::string("another-head") : publication.child_synthesis_records.front().id());
            if (!found || found->sequence != 1) throw std::runtime_error("the row names no segment 1");
        });
    });
}

TEST(MemoryV3CodecColumns, ACapsuleRowNamesASegmentThatHoldsTheCapsule) {
    expect_tamper_refused(CorruptReason::IndexRowRecord, [](bool tamper) {
        World world(1);
        const auto start = first_pub("capsule-run", solo_budget(), 10);
        const auto lease = lease_for(start, digest('6'));
        PublishOptions acquire;
        acquire.next_lease = lease;
        publish(world, "first", start, acquire);
        PublishOptions point = unchecked();
        point.expected_lease = lease;
        point.capsule        = record_v3_cases::graph_migration_capsule();
        (void)stage_tampered(world, next_pub(start, 20), point, [&](WritePlan& plan, Stage&) {
            if (tamper) {
                PlannedDigestRow extra = plan.capsule_rows.at(0);
                extra.digest = index_digest("another-head");
                plan.capsule_rows.push_back(extra);
            }
        });
        return corruption_of([&] {
            const auto found = world.codec.read_by_capsule(world.layout, world.owner(), world.run("capsule-run"),
                                                           tamper ? std::string("another-head")
                                                                  : point.capsule->source_lineage_head_id());
            if (!found || found->sequence != 2) throw std::runtime_error("the row names no segment 2");
        });
    });
}

TEST(MemoryV3CodecColumns, AGenerationRowNamesAPublicationThatCarriedTheGeneration) {
    expect_tamper_refused(CorruptReason::GenerationRow, [](bool tamper) {
        World world(1);
        auto first = first_pub("run-1", solo_budget(), 10);
        attach_initial_lineage(first);
        (void)stage_tampered(world, first, {}, [&](WritePlan& plan, Stage&) {
            if (!tamper) return;
            for (PlannedSegment& segment : plan.segments) {
                if (segment.key.kind == StreamKind::Lineage) segment.columns.generation_ordinal = 2;
            }
            plan.generation_rows.at(0).generation = 2;
        });
        return corruption_of([&] {
            const auto found = world.codec.read_generation_initial(world.layout, world.owner(),
                                                                   world.lineage(first.run_lineage->lineage_id()),
                                                                   tamper ? 2 : 1);
            if (!found || found->sequence != 1) throw std::runtime_error("the row names no segment 1");
        });
    });
}

TEST(MemoryV3CodecColumns, AChildRowNamesARelationSegmentThatHoldsTheChild) {
    expect_tamper_refused(CorruptReason::ChildColumn, [](bool tamper) {
        World world(1);
        publish(world, "parent", first_pub("run-1", parent_budget(), 10));
        const auto x1 = child_record("x1", leaf_grant(), "run-1", 1, ProgramChildState::Publishing);
        ScenarioReads reads(world.typed);
        auto planned = transition::plan_relation_insert(reads, kOwner, "run-1", 1, x1, false);
        const RelationWrite write{kOwner, *planned.row, *planned.head, std::nullopt};
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_relation(stage, world.layout, write);
        if (tamper) {
            const std::uint64_t other = world.run("run-1");
            plan.segments.at(0).columns.child_run_ordinal = other;
            plan.child_rows.at(0).child_run               = other;
        }
        stage_and_commit(world, stage, plan);
        return corruption_of([&] {
            const auto found = world.codec.read_by_child(world.layout, world.owner(), world.relation("run-1"),
                                                         tamper ? world.run("run-1") : world.run("x1"));
            if (!found || found->sequence != 1) throw std::runtime_error("the row names no segment 1");
        });
    });
}


// ---- the takeover read path and the chain of a run stream -------------------------------------------------------------

// The publication `base` with another predecessor and/or another fence in its journal record (the run record follows).
ProgramTransitionPublication with_journal(const ProgramTransitionPublication& base, std::optional<std::string> previous,
                                          std::optional<std::uint64_t> fence) {
    const auto& j            = base.journal_record;
    auto        continuation = j.continuation;
    if (fence) continuation.fence = *fence;
    auto journal = ProgramJournalRecord::create({previous ? *previous : j.previous_id, j.run_id, j.program_version_id,
                                                 j.bundle_id, j.sequence, continuation, j.remaining_budget,
                                                 j.inflight_reservation, j.core_checkpoint, j.timestamp_ms});
    auto data         = copy_run_record_data(base.run_record);
    data.continuation = continuation;
    data.journal_head = journal.id;
    ProgramTransitionPublication out = base;
    out.run_record     = ProgramRunRecord::create(std::move(data));
    out.journal_record = std::move(journal);
    return out;
}

TEST(MemoryV3CodecColumns, ATakeoverNeedsTheLineageHeadItWroteToBindTheTakeover) {
    expect_tamper_refused(CorruptReason::TakeoverLineage, [](bool tamper) {
        World world(1);
        auto first = first_pub("run-1", solo_budget(), 10);
        attach_initial_lineage(first);
        publish(world, "first, with a lineage", first);
        TakeoverTamper alter;
        alter.read_back = false;
        if (tamper) {
            alter.alter_takeover = [](transition::TakeoverPublication& takeover) {
                const auto& head = *takeover.run_lineage;
                takeover.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                    head.owner_scope(), head.lineage_id(), head.root_run_id(), head.active_generation(),
                    head.active_generation_id(), head.active_run_record_id(), digest('e'), head.remaining_budget(),
                    head.inflight_reservation(), head.predecessor_head_id(), head.created_at_ms(), head.updated_at_ms(),
                    head.committed_descendant_budget()});
            };
        }
        take_over(world, "takeover", "run-1", std::nullopt, alter);
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); });
    });
}

TEST(MemoryV3CodecColumns, AReplayRefusesAJournalRecordThatDoesNotNameItsPredecessor) {
    expect_tamper_refused(CorruptReason::JournalChain, [](bool tamper) {
        World world(1);
        const auto start = first_pub("run-1", solo_budget(), 10);
        publish(world, "first", start);
        auto second = next_pub(start, 20);
        if (tamper) second = with_journal(second, digest('e'), std::nullopt);
        (void)stage_tampered(world, second, unchecked(), {});
        return corruption_of([&] { (void)world.codec.replay_run_stream(world.layout, world.run("run-1")); });
    });
}

TEST(MemoryV3CodecColumns, AReplayRefusesAFenceThatWentDown) {
    expect_tamper_refused(CorruptReason::FenceDecreased, [](bool tamper) {
        World world(1);
        publish(world, "first", first_pub("run-1", solo_budget(), 10));
        take_over(world, "takeover", "run-1");  // the fence is 2 from segment 2 on
        const ProgramTransitionPublication taken{world.typed.runs.at("run-1"), world.typed.journals.at("run-1"), {}, {}};
        auto third = next_pub(taken, 70);
        if (tamper) third = with_journal(third, std::nullopt, 1);
        auto prepared = prepare(world, third, unchecked());
        prepared->request->expected_fence = 2;  // the fence of the head the publication follows
        Stage     stage = world.layout.begin_stage();
        WritePlan plan  = world.codec.plan_publication(stage, world.layout, prepared->write());
        stage_and_commit(world, stage, plan);
        return corruption_of([&] { (void)world.codec.replay_run_stream(world.layout, world.run("run-1")); });
    });
}

// ---- planning leaves the stage as it was until nothing typed can refuse any more ------------------------------------

TEST(MemoryV3CodecWriter, ARefusalDecidedFromTheRequestAloneLeavesTheStageUntouched) {
    World world(1);
    publish(world, "first", first_pub("run-1", solo_budget(), 10));
    const std::string before = world.layout.describe();

    auto prepared = prepare(world, first_pub("run-2", solo_budget(), 10), unchecked());
    prepared->request->owner_scope = "owner-b";
    Stage stage = world.layout.begin_stage();
    expect_write_refused(RefusalReason::OwnerMismatch, [&] {
        (void)world.codec.plan_publication(stage, world.layout, prepared->write());
    });
    ASSERT_TRUE(stage.check().ok());
    EXPECT_TRUE(stage.commit());
    EXPECT_EQ(world.layout.describe(), before) << "the refused plan named no owner, run or lineage in its stage";
}


// ---- a lease the publication keeps ----------------------------------------------------------------------------------
// A publication that names the lease the run holds as both its expected and its next lease keeps it: the lease entry is
// not written again, and the ref's lease columns keep naming the segment that took it. The publications are not
// validator-checked (the keep rule reads the system clock).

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

bool holds_lease_entry(const PlannedSegment& segment) {
    for (const SegmentEntry& entry : segment.entries) {
        if (find_format_code(static_cast<std::uint32_t>(entry.format_code))->format == ProgramExecutionLease::format_name()) return true;
    }
    return false;
}

TEST_P(MemoryV3CodecShapes, AKeptLeaseIsWrittenOnceAndTheColumnsKeepNamingTheSegmentThatTookIt) {
    World world(GetParam());
    const auto start = recording_start();
    const auto lease = lease_for(start, digest('6'));
    PublishOptions acquire;
    acquire.next_lease = lease;
    const WritePlan taken = publish(world, "first publication, lease acquired", start, acquire);
    ASSERT_TRUE(holds_lease_entry(taken.segments.at(0)));

    ProgramTransitionPublication previous = start;
    for (std::uint64_t n = 1; n <= 3; ++n) {
        const auto      keep = keeping(previous, 10 + static_cast<std::int64_t>(n), n);
        const WritePlan plan = publish(world, "command increment, lease kept", keep, keeps(lease));
        EXPECT_FALSE(holds_lease_entry(plan.segments.at(0))) << "the kept lease is not written again, at segment " << n + 1;
        EXPECT_EQ(plan.run_moves.at(0).next.lease_id, std::optional<std::string>(lease.id()));
        EXPECT_EQ(plan.run_moves.at(0).next.lease_segment_sequence, std::optional<std::uint64_t>(1))
            << "the columns keep naming the segment that took the lease";
        previous = keep;
    }
    EXPECT_EQ(world.layout.run_ref(world.run("run-1"))->lease_segment_sequence, std::optional<std::uint64_t>(1));
    expect_no_duplicate_history(world, {"run-1"}, {});
}

// ---- tamper: a kept lease -------------------------------------------------------------------------------------------
// The reader checks that stored things agree with each other, and nothing else: a head segment without a lease entry whose
// ref has lease columns needs both columns set, the segment column naming a segment from 1 to below the head, and that
// segment holding a lease entry with the column's id. It does not ask whether the publication could keep a lease today; that
// is the validator's question at write time. A publication states no lease it holds after it, so a release that left the
// columns set reads as a keep, and a keep whose columns were cleared reads as a release.

// A run that takes a lease in its second segment (the first holds none) and keeps it in the third with `third`; `tamper`
// edits the third segment's run ref.
std::optional<CorruptReason> read_kept_lease_segment_after(
    const std::function<void(RunRef&)>& tamper,
    const std::function<ProgramTransitionPublication(const ProgramTransitionPublication&)>& third = {}) {
    World world(1);
    const auto start = recording_start();
    publish(world, "first publication, no lease", start);
    auto second = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    const auto lease = lease_for(second, digest('7'));
    PublishOptions acquire = unchecked();
    acquire.next_lease = lease;
    publish(world, "increment, lease acquired", second, acquire);
    (void)stage_tampered(world, third ? third(second) : keeping(second, 30, 1), keeps(lease), [&](WritePlan& plan, Stage&) {
        if (tamper) tamper(plan.run_moves.at(0).next);
    });
    return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 3); });
}

TEST(MemoryV3CodecColumns, AKeptLeaseNeedsTheColumnsToNameTheSegmentThatTookIt) {
    EXPECT_FALSE(read_kept_lease_segment_after({}).has_value()) << "the untouched transaction reads back";
    EXPECT_EQ(read_kept_lease_segment_after([](RunRef& ref) { ref.lease_segment_sequence = 3; }),
              std::optional<CorruptReason>(CorruptReason::LeaseColumns))
        << "columns that name the head itself, which holds no lease entry";
    EXPECT_THROW((void)read_kept_lease_segment_after([](RunRef& ref) { ref.lease_segment_sequence = 4; }), std::runtime_error)
        << "columns that name a later sequence, where no segment is: the layout refuses the stage";
    EXPECT_EQ(read_kept_lease_segment_after([](RunRef& ref) { ref.lease_segment_sequence = 1; }),
              std::optional<CorruptReason>(CorruptReason::LeaseColumns))
        << "columns that name a segment that holds no lease";
    EXPECT_EQ(read_kept_lease_segment_after([](RunRef& ref) { ref.lease_id = digest('e'); }),
              std::optional<CorruptReason>(CorruptReason::LeaseColumns))
        << "columns whose id is not the lease the named segment holds";
    EXPECT_THROW((void)read_kept_lease_segment_after([](RunRef& ref) { ref.lease_segment_sequence = std::nullopt; }), std::runtime_error)
        << "a lease id without the segment that took it: the layout refuses the stage";
    EXPECT_THROW((void)read_kept_lease_segment_after([](RunRef& ref) { ref.lease_id = std::nullopt; }), std::runtime_error)
        << "a segment without the lease id: the layout refuses the stage";
}

// The public reads over a run ref whose lease columns name another lease than the segment they point to holds. The segment
// is sound and so is the ref row; the two disagree. The head segment took the lease in one shape, an earlier segment took it
// and the head keeps it in the other.
TEST(MemoryV3CodecColumns, TheLeaseReadsRefuseARefNamingAnotherLeaseThanTheSegmentHolds) {
    for (const bool kept : {false, true}) {
        SCOPED_TRACE(kept ? "the lease was taken by an earlier segment and kept" : "the head segment took the lease");
        for (const bool tamper : {false, true}) {
            SCOPED_TRACE(tamper ? "the lease id column is another id" : "the untouched ref");
            World world(1);
            const auto start = recording_start();
            ProgramTransitionPublication head = start;
            ProgramExecutionLease        lease = lease_for(start, digest('6'));
            const auto tampered_move = [&](WritePlan& plan, Stage&) {
                if (tamper) plan.run_moves.at(0).next.lease_id = digest('e');
            };
            if (kept) {
                publish(world, "first publication, no lease", start);
                auto second = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
                second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
                lease = lease_for(second, digest('7'));
                PublishOptions acquire = unchecked();
                acquire.next_lease = lease;
                publish(world, "increment, lease acquired", second, acquire);
                head = keeping(second, 30, 1);
                (void)stage_tampered(world, head, keeps(lease), tampered_move);
            } else {
                PublishOptions acquire = unchecked();
                acquire.next_lease = lease;
                (void)stage_tampered(world, start, acquire, tampered_move);
            }
            MemoryV3LayoutAdapter adapter(world.layout);
            const V3Reader        reader(make_v3_codec_env(world.codec), adapter);
            const auto            lease_read = corruption_of([&] { (void)reader.execution_lease(kOwner, "run-1"); });
            const auto            head_read  = corruption_of([&] { (void)reader.current_run(kOwner, "run-1", "", false); });
            if (!tamper) {
                EXPECT_FALSE(lease_read.has_value());
                EXPECT_FALSE(head_read.has_value());
                const auto held = reader.execution_lease(kOwner, "run-1");
                ASSERT_TRUE(held.has_value());
                EXPECT_TRUE(held->id() == lease.id());
            } else {
                EXPECT_EQ(lease_read, std::optional<CorruptReason>(CorruptReason::LeaseColumns));
                EXPECT_EQ(head_read, std::optional<CorruptReason>(CorruptReason::LeaseColumns));
            }
        }
    }
}

// The reader does not re-derive the keep rule: a stored keep that today's transition rule would not allow (no command, a time
// past the lease's window) reads back when the columns agree with the segments.
TEST(MemoryV3CodecColumns, AKeptLeaseReadsBackWhetherOrNotTheKeepRuleWouldAllowItNow) {
    EXPECT_FALSE(read_kept_lease_segment_after({}, [](const ProgramTransitionPublication& second) {
                     return next_pub(second, 30);
                 }).has_value())
        << "a keep without a command";
    EXPECT_FALSE(read_kept_lease_segment_after({}, [](const ProgramTransitionPublication& second) {
                     return keeping(second, 4000000000000LL, 1);
                 }).has_value())
        << "a keep at a time past the lease's window";
}

// A publication states no lease held after it, so a release whose columns were left set is not detectable from a head read:
// it reads as a keep.
TEST(MemoryV3CodecColumns, AReleaseThatLeftTheLeaseColumnsSetReadsAsAKeep) {
    World world(1);
    const auto start  = recording_start();
    const auto lease1 = lease_for(start, digest('6'));
    PublishOptions acquire;
    acquire.next_lease = lease1;
    publish(world, "first, lease acquired", start, acquire);
    PublishOptions release = unchecked();
    release.expected_lease = lease1;
    (void)stage_tampered(world, next_pub(start, 20), release, [&](WritePlan& plan, Stage&) {
        plan.run_moves.at(0).next.lease_id               = lease1.id();
        plan.run_moves.at(0).next.lease_segment_sequence = 1;
    });
    EXPECT_FALSE(corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); }).has_value());
}

// A takeover ends the lease it was given in every store, so a takeover head never keeps one.
TEST(MemoryV3CodecColumns, ATakeoverHeadCannotLeaveALeaseHeld) {
    expect_tamper_refused(CorruptReason::LeaseColumns, [](bool tamper) {
        World world(1);
        const auto start = recording_start();
        const auto lease = lease_for(start, digest('6'));
        PublishOptions acquire;
        acquire.next_lease = lease;
        publish(world, "first, lease acquired", start, acquire);
        TakeoverTamper alter;
        alter.read_back = false;
        if (tamper) {
            alter.alter_plan = [&](WritePlan& plan) {
                plan.run_moves.at(0).next.lease_id               = lease.id();
                plan.run_moves.at(0).next.lease_segment_sequence = 1;
            };
        }
        take_over(world, "takeover that ends a lease", "run-1", lease, alter);
        return corruption_of([&] { (void)world.codec.read_run_segment(world.layout, world.run("run-1"), 2); });
    });
}

TEST(MemoryV3CodecSeeded, SeededRestartFramesKeepAndReuseScopesAcrossK2Boundaries) {
    // 1. Seed a Running run at sequence 5 (predecessor in v2 at seq 4) across K=2 frames [5,6] and [7,8] with kept scopes enabled.
    {
        MemoryV3Codec codec(config_with_k(2), KeptScopeOptions{1u << 20, 1u << 20});
        MemoryV3Layout layout(LayoutOptions{4});
        Typed          v2_typed;
        Typed          v3_typed;
        auto           p1 = first_pub("seed-codec", solo_budget(), 10);
        auto           p2 = next_pub(p1, 20);
        auto           p3 = next_pub(p2, 30);
        auto           p4 = next_pub(p3, 40);
        for (const auto& p : {p1, p2, p3, p4}) {
            v2_typed.runs.insert_or_assign("seed-codec", p.run_record);
            v2_typed.journals.insert_or_assign("seed-codec", p.journal_record);
            v2_typed.bytes.insert_or_assign("seed-codec", p.serialize_canonical());
        }

        auto write_step = [&](const ProgramTransitionPublication& pred_pub,
                              const ProgramTransitionPublication& pub,
                              bool                                seed_from_v2,
                              std::optional<ProgramResult>        v2_terminal = std::nullopt) -> WritePlan {
            const std::string             bytes      = pub.serialize_canonical();
            const std::string             pred_bytes = pred_pub.serialize_canonical();
            transition::TransitionRequest request{kOwner, pred_pub.journal_record.id, pub.run_record.continuation().fence,
                                                  pub,    bytes, nullptr, nullptr, nullptr, nullptr, true};
            transition::CurrentHead       head{pred_pub.run_record, pred_pub.journal_record, std::nullopt, pred_bytes};
            ScenarioReads                 reads(seed_from_v2 ? v2_typed : v3_typed);
            transition::TransitionPlan    plan;
            EXPECT_EQ(transition::validate_transition(request, &head, nullptr, reads, plan),
                      transition::TransitionVerdict::Proceed);
            PublicationWrite write{request, plan, std::nullopt, std::nullopt};
            write.seed_run_from_v2        = seed_from_v2;
            write.v2_head_terminal_result = std::move(v2_terminal);
            Stage     stage               = layout.begin_stage();
            WritePlan planned             = codec.plan_publication(stage, layout, write);
            MemoryV3Codec::apply_write_plan(stage, planned);
            const StageVerdict verdict = stage.check();
            if (!verdict.ok()) ADD_FAILURE() << verdict.detail;
            if (!stage.commit()) ADD_FAILURE() << "commit failed";
            v3_typed.runs.insert_or_assign("seed-codec", pub.run_record);
            v3_typed.journals.insert_or_assign("seed-codec", pub.journal_record);
            v3_typed.bytes.insert_or_assign("seed-codec", bytes);
            return planned;
        };

        const auto p5 = next_pub(p4, 50);
        const auto p6 = next_pub(p5, 60);
        const auto p7 = next_pub(p6, 70);
        const auto p8 = next_pub(p7, 80);

        const WritePlan w5 = write_step(p4, p5, true);
        EXPECT_EQ(w5.segments.at(0).key.sequence, 5u);
        EXPECT_TRUE(w5.run_moves.at(0).next.from_v2);

        const std::uint64_t kept_before = codec.scope_stats().kept;
        const WritePlan     w6          = write_step(p5, p6, false);
        const WritePlan     w7          = write_step(p6, p7, false);
        const WritePlan     w8          = write_step(p7, p8, false);
        EXPECT_EQ(w6.segments.at(0).key.sequence, 6u);
        EXPECT_EQ(w7.segments.at(0).key.sequence, 7u);
        EXPECT_EQ(w8.segments.at(0).key.sequence, 8u);
        EXPECT_GT(codec.scope_stats().kept, kept_before);

        const std::uint64_t run_ord = *layout.find_run(*layout.find_owner(kOwner), "seed-codec");
        EXPECT_EQ(layout.first_sequence(StreamKind::Run, run_ord), std::optional<std::uint64_t>(5u));
        EXPECT_TRUE(layout.run_ref(run_ord)->from_v2);

        const auto kept_list = codec.kept_streams();
        ASSERT_FALSE(kept_list.empty());
        EXPECT_TRUE(codec.kept_scope(kept_list.front()).has_value());

        const auto replayed = codec.replay_run_stream(layout, run_ord);
        ASSERT_EQ(replayed.size(), 4u);
        for (std::uint64_t i = 0; i < 4; ++i) {
            EXPECT_EQ(replayed[i].sequence, 5u + i);
        }
        codec.drop_kept_scopes();
        EXPECT_EQ(codec.read_run_segment(layout, run_ord, 8).run().journal_head(),
                  p8.journal_record.id);
    }

    // 1b. Seed an interrupted retained-result publication with explicit v2_head_terminal_result carry-forward.
    {
        World      world(2);
        const auto p1 = first_pub("seed-retained", solo_budget(), 10);
        const auto p2 = interrupted_effect_pub(p1);
        const auto p3 = retained_result_pub(p2, 30);
        const std::string bytes = p3.serialize_canonical();
        transition::TransitionRequest req{kOwner, p2.journal_record.id, p3.run_record.continuation().fence, p3, bytes,
                                          nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan    plan;
        PublicationWrite              pw{req, plan, std::nullopt, std::nullopt};
        pw.seed_run_from_v2        = true;
        pw.v2_head_terminal_result = p2.run_record.terminal_result();
        Stage     stage            = world.layout.begin_stage();
        WritePlan wp               = world.codec.plan_publication(stage, world.layout, pw);
        stage_and_commit(world, stage, wp);

        const std::uint64_t     run_ord = world.run("seed-retained");
        const RunSegmentContent seg     = world.codec.read_run_segment(world.layout, run_ord, 3);
        ASSERT_TRUE(seg.publication.has_value());
        ASSERT_TRUE(seg.publication->run_record.terminal_result().has_value());
        EXPECT_EQ(seg.publication->run_record.terminal_result()->id(), p2.run_record.terminal_result()->id());
    }

    // 2. Seed via TakeoverWrite over an interrupted run with v2_head_terminal_result carry-forward.
    {
        World world(2);
        auto  p1 = first_pub("seed-takeover", solo_budget(), 10);
        auto  p2 = interrupted_effect_pub(p1);
        auto  takeover = transition::prepare_takeover(kOwner, "seed-takeover", p2.journal_record.id,
                                                      p2.run_record.continuation().fence, p2.run_record,
                                                      p2.journal_record, std::nullopt);
        ASSERT_TRUE(takeover.has_value());
        TakeoverWrite tw{kOwner, p2.journal_record.id, p2.run_record.continuation().fence, *takeover, nullptr, true,
                         false,  p2.run_record.terminal_result()};
        Stage         stage = world.layout.begin_stage();
        WritePlan     plan  = world.codec.plan_takeover(stage, world.layout, tw);
        stage_and_commit(world, stage, plan);

        const std::uint64_t run_ord = world.run("seed-takeover");
        EXPECT_EQ(world.layout.first_sequence(StreamKind::Run, run_ord), std::optional<std::uint64_t>(3u));
        const RunSegmentContent seg = world.codec.read_run_segment(world.layout, run_ord, 3);
        ASSERT_TRUE(seg.takeover.has_value());
        EXPECT_EQ(seg.takeover->journal_record.sequence, 3u);
    }

    // 3. Corruptions: broken journal chain across seeded seam or segments triggers JournalChain; tampering closed frame triggers RecordV3Error.
    {
        World world(2);
        auto  p1 = first_pub("bad-chain", solo_budget(), 10);
        auto  p2 = next_pub(p1, 20);
        auto  p3 = next_pub(p2, 30);
        auto  p4 = next_pub(p3, 40);
        auto  p5 = next_pub(p4, 50);
        {
            const std::string             bytes = p5.serialize_canonical();
            transition::TransitionRequest req{kOwner, p4.journal_record.id, 1, p5, bytes, nullptr, nullptr, nullptr, nullptr, true};
            transition::TransitionPlan    plan;
            PublicationWrite              write{req, plan, std::nullopt, std::nullopt};
            write.seed_run_from_v2 = true;
            Stage     stage        = world.layout.begin_stage();
            WritePlan wp           = world.codec.plan_publication(stage, world.layout, write);
            stage_and_commit(world, stage, wp);
        }

        // Write segment 6 whose journal previous_id is a valid sha256 digest that does NOT match p5.journal_record.id.
        {
            auto broken_j = ProgramJournalRecord::create(
                {digest('e'), "bad-chain", digest('1'), digest('2'), 6, {"root", ContinuationState::Running, 1},
                 solo_budget(), {}, std::nullopt, 60});
            auto broken_data         = copy_run_record_data(p5.run_record);
            broken_data.journal_head = broken_j.id;
            broken_data.updated_at_ms = 60;
            ProgramTransitionPublication  broken_pub{ProgramRunRecord::create(std::move(broken_data)), broken_j, {}, {}};
            const std::string             bytes = broken_pub.serialize_canonical();
            transition::TransitionRequest req{kOwner, p5.journal_record.id, 1, broken_pub, bytes, nullptr, nullptr, nullptr, nullptr, true};
            transition::TransitionPlan    plan;
            PublicationWrite              write{req, plan, std::nullopt, std::nullopt};
            Stage     stage = world.layout.begin_stage();
            WritePlan wp    = world.codec.plan_publication(stage, world.layout, write);
            stage_and_commit(world, stage, wp);
        }

        const std::uint64_t run_ord = world.run("bad-chain");
        EXPECT_EQ(corruption_of([&] { (void)world.codec.replay_run_stream(world.layout, run_ord); }),
                  std::optional<CorruptReason>(CorruptReason::JournalChain));
        EXPECT_EQ(corruption_of([&] {
                      const MemoryV3LayoutAdapter adapter(world.layout);
                      with_v3_read_scope(adapter, [&](V3ScopedLayout scoped) {
                          walk_v3_run_segments_backward(scoped, make_v3_codec_env(world.codec), run_ord, 6,
                                                        world.layout.run_ref(run_ord),
                                                        [](RunSegmentContent) { return true; });
                      });
                  }),
                  std::optional<CorruptReason>(CorruptReason::JournalChain));
    }

    {
        World world(2);
        auto  p1 = first_pub("tamper-closed", solo_budget(), 10);
        auto  p2 = next_pub(p1, 20);
        auto  p3 = next_pub(p2, 30);
        auto  takeover = transition::prepare_takeover(kOwner, "tamper-closed", p3.journal_record.id,
                                                      p3.run_record.continuation().fence, p3.run_record,
                                                      p3.journal_record, std::nullopt);
        ASSERT_TRUE(takeover.has_value());
        TakeoverWrite tw{kOwner, p3.journal_record.id, p3.run_record.continuation().fence, *takeover, nullptr, true, false};
        Stage         s4 = world.layout.begin_stage();
        WritePlan     w4 = world.codec.plan_takeover(s4, world.layout, tw);
        stage_and_commit(world, s4, w4);

        // Corrupt body byte of segment 4 (closed frame when seq 5/6 are written or direct read_run_segment at 4).
        MemoryV3Layout bad_layout(LayoutOptions{4});
        const auto     owner = *world.layout.find_owner(kOwner);
        const auto     run   = world.run("tamper-closed");
        Stage          copy  = bad_layout.begin_stage();
        const auto     o2    = copy.owner_ordinal(kOwner);
        const auto     r2    = copy.run_ordinal(o2, "tamper-closed");
        Segment        corrupt = world.layout.stream(StreamKind::Run, run).at(4)->segment;
        corrupt.body.back() ^= static_cast<char>(0xFF);
        copy.append_segment(SegmentKey{StreamKind::Run, r2, 4}, corrupt);
        RunRef rr = *world.layout.run_ref(run);
        copy.move_run_ref(r2, std::nullopt, rr);
        ASSERT_TRUE(copy.check().ok() && copy.commit());
        EXPECT_TRUE(decode_refusal_of([&] { (void)world.codec.read_run_segment(bad_layout, r2, 4); }).has_value());
        (void)owner;
    }
}

TEST(MemoryV3Codec, PreEncodedPublicationMatchesPlanPublicationBitForBit) {
    World serial_world(4);
    World split_world(4);

    const auto publish_both = [&](const std::string& label, const ProgramTransitionPublication& pub) {
        SCOPED_TRACE(label);
        (void)publish(serial_world, label + " [serial]", pub);

        auto                  prepared = prepare(split_world, pub);
        PreEncodedPublication pre = split_world.codec.pre_encode_publication(split_world.layout, *prepared->request);
        EXPECT_TRUE(split_world.codec.pre_encoded_refs_match(split_world.layout, pre));

        Stage     stage = split_world.layout.begin_stage();
        WritePlan plan  = split_world.codec.finish_pre_encoded_publication(
            stage, split_world.layout, std::move(pre), prepared->write());
        EXPECT_FALSE(pre);
        stage_and_commit(split_world, stage, plan);
        record_typed(split_world.typed, *prepared);
        expect_publication_reads_back(split_world, plan, *prepared);

        EXPECT_EQ(split_world.layout.describe(), serial_world.layout.describe());
        const ScopeStats s_split  = split_world.codec.scope_stats();
        const ScopeStats s_serial = serial_world.codec.scope_stats();
        EXPECT_EQ(s_split.kept_streams, s_serial.kept_streams);
        EXPECT_EQ(s_split.kept_bytes, s_serial.kept_bytes);
        EXPECT_EQ(s_split.released, s_serial.released);
    };

    const auto parent = first_pub("split-parent", parent_budget(), 10);
    publish_both("parent initial", parent);

    auto       c_first = first_pub("split-child", child_grant(), 20, "split-parent", 1);
    const auto c_row   = child_record("split-child", child_grant(), "split-parent", 1, ProgramChildState::Dispatched);
    c_first.child_relations        = ProgramChildRelationPart{};
    c_first.child_relations->spawn = ProgramChildRelationSpawn{"split-parent", 1, c_row};
    publish_both("child spawn", c_first);

    const auto c_mid = next_pub(c_first, 30);
    publish_both("child mid-run", c_mid);

    auto c_done                      = terminal_pub(c_mid, 40);
    auto c_completed                 = c_row;
    c_completed.state                = ProgramChildState::Completed;
    c_completed.terminal_result      = c_done.run_record.terminal_result();
    c_done.child_relations           = ProgramChildRelationPart{};
    c_done.child_relations->completion = ProgramChildRelationCompletion{"split-parent", 1, std::nullopt, c_completed};
    publish_both("child completion", c_done);

    const auto p_done = terminal_pub(parent, 50);
    publish_both("parent close", p_done);

    // Reference matching invalidates when the same run/lineage advances, and stays valid across unrelated runs.
    {
        World      w(4);
        const auto a1 = first_pub("run-a", solo_budget(), 10);
        (void)publish(w, "a1", a1);

        const auto            a2    = next_pub(a1, 20);
        const auto            prep2 = prepare(w, a2);
        PreEncodedPublication pre_a = w.codec.pre_encode_publication(w.layout, *prep2->request);
        EXPECT_TRUE(w.codec.pre_encoded_refs_match(w.layout, pre_a));

        const auto            b1     = first_pub("run-b", solo_budget(), 30);
        const auto            prep_b = prepare(w, b1);
        PreEncodedPublication pre_b  = w.codec.pre_encode_publication(w.layout, *prep_b->request);
        EXPECT_TRUE(w.codec.pre_encoded_refs_match(w.layout, pre_b));

        const auto c1 = first_pub("run-c", solo_budget(), 35);
        (void)publish(w, "c1", c1);
        EXPECT_TRUE(w.codec.pre_encoded_refs_match(w.layout, pre_a));
        EXPECT_TRUE(w.codec.pre_encoded_refs_match(w.layout, pre_b));

        (void)publish(w, "a2", a2);
        EXPECT_FALSE(w.codec.pre_encoded_refs_match(w.layout, pre_a));
        EXPECT_TRUE(w.codec.pre_encoded_refs_match(w.layout, pre_b));

        (void)publish(w, "b1", b1);
        EXPECT_FALSE(w.codec.pre_encoded_refs_match(w.layout, pre_b));
    }
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

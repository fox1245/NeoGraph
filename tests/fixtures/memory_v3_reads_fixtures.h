#pragma once

// The fixtures of the reads test of the v3 in-memory store (test_memory_v3_reads.cpp): the typed builders, the two stores
// side by side, the steps that apply one publication, takeover or relation write to both and compare every read, and the
// scripts of the differential test as functions, so that another test can drive the same scripts.

#include "memory_store_shadow.h"
#include "record_v3_cases.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "runtime_clock.h"
#include "transition_validator.h"
#include "vouched_text.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#pragma clang diagnostic ignored "-Wunused-variable"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif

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

// The run stops on an effect: an Interrupted result, the pending effect and its outbox entry. `time` is the
// publication's timestamp; it must not be earlier than the time of `start`.
ProgramTransitionPublication interrupted_effect_pub(const ProgramTransitionPublication& start,
                                                    std::int64_t                        time = 20) {
    const auto& prev    = start.run_record;
    const auto  kept    = prev.remaining_budget();
    auto        pending = pending_effect();
    const auto  cp      = checkpoint_of(prev.run_id());
    auto journal = ProgramJournalRecord::create({start.journal_record.id, prev.run_id(), digest('1'), digest('2'),
                                                 start.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Interrupted, 1}, kept, {}, cp, time});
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
    data.updated_at_ms     = time;
    const auto sequence    = data.event_sequence;
    const auto effect_seq  = data.effect_sequence;
    return {ProgramRunRecord::create(std::move(data)), journal,
            {make_event(prev.run_id(), sequence, ProgramEventKind::Terminal,
                        ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time)},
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

ProgramTransitionPublication with_run_data(ProgramTransitionPublication publication,
                                           const std::function<void(ProgramRunRecordData&)>& edit) {
    auto data = copy_run_record_data(publication.run_record);
    edit(data);
    publication.run_record = ProgramRunRecord::create(std::move(data));
    return publication;
}

record_v3::Configuration config_with_k(std::uint64_t k) {
    auto configuration            = schema_data().configuration;
    configuration.restart_frame_k = static_cast<std::int64_t>(k);
    return configuration;
}

// A system clock the lease keep rule can read: the leases below are valid from 10 ms to about 1000 ms.
struct ScopedSimulatedClock {
    ::neograph::async::detail::SimulatedClock clock{
        std::chrono::steady_clock::time_point(std::chrono::hours(1)),
        std::chrono::system_clock::time_point(std::chrono::milliseconds(500))};
    ScopedSimulatedClock() { ::neograph::async::detail::set_simulated_clock_for_testing(&clock); }
    ~ScopedSimulatedClock() { ::neograph::async::detail::set_simulated_clock_for_testing(nullptr); }
    ScopedSimulatedClock(const ScopedSimulatedClock&)            = delete;
    ScopedSimulatedClock& operator=(const ScopedSimulatedClock&) = delete;
};


// A run with a recorded binding set, whose lease can be taken by the first publication or by the second (which starts the
// run again, as a lease needs), and a command increment after each that keeps the lease.
struct LeaseRun {
    ProgramTransitionPublication start;
    ProgramTransitionPublication second;
    ProgramExecutionLease        lease_first;
    ProgramExecutionLease        lease_second;
    ProgramTransitionPublication kept_from_first;
    ProgramTransitionPublication kept_from_second;
};
LeaseRun kept_lease_run(const std::string& run_id) {
    auto start = with_run_data(first_pub(run_id, solo_budget(), 10), [](ProgramRunRecordData& data) {
        data.recorded_binding_set_fingerprint = digest('4');
    });
    auto second = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event(run_id, 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    auto lease_first  = lease_for(start, digest('6'));
    auto lease_second = lease_for(second, digest('7'));
    auto from_first   = next_pub(start, 30);
    from_first.commands = {command_for(run_id, 1)};
    auto from_second   = next_pub(second, 30);
    from_second.commands = {command_for(run_id, 1)};
    return LeaseRun{std::move(start), std::move(second), std::move(lease_first), std::move(lease_second), std::move(from_first),
                    std::move(from_second)};
}

// ---------------------------------------------------------------------------------------------------------------------
// The text of typed values, and the comparison of two layouts' reads: shared with the shadow check of the memory store
// (fixtures/memory_store_shadow.h).
// ---------------------------------------------------------------------------------------------------------------------

using test_support::canon;
using test_support::StoreReads;
using test_support::text;

template <typename A, typename B>
void same(const A& today, const B& v3, const std::string& what) {
    test_support::Differences found;
    test_support::Diff        diff(found);
    diff.same(today, v3, what);
    for (const std::string& entry : found) ADD_FAILURE() << entry;
}
std::string plan_text(const transition::TransitionPlan& plan) {
    return std::string(plan.run_lineage_recorded ? "recorded" : "unrecorded") + "|" +
           (plan.lineage_head_exists ? "head" : "nohead") + "|" + text(plan.relation_row) + "|" +
           text(plan.relation_head) + "|" + text(plan.closed_relation_head);
}

// ---------------------------------------------------------------------------------------------------------------------
// The two stores, side by side.
// ---------------------------------------------------------------------------------------------------------------------

// The kept-scope byte budget of a pair's v3 storage and the budget of its codec's decode memo, unless a test says
// other bounds.
constexpr KeptScopeOptions kFixtureKeptScopes{67108864, 67108864};

struct Both;
// What a pair made while the hooks are installed does, whoever makes it: another bound than the one it was given, and a look
// at it after every step. A test installs them around a script that builds its own pairs.
struct BothHooks {
    std::optional<KeptScopeOptions>                scopes;
    std::optional<std::int64_t>                    shared_blob_threshold_bytes;
    std::function<void(Both&, const std::string&)> on_step;
    detail::ShadowPlanHook                         on_store_plan;
    // Called with every transaction the pair's v3 layout committed, right after it committed: another store can write
    // the same validated transaction through its own planner.
    std::function<void(Both&, const PublicationWrite&)> on_v3_publication;
    std::function<void(Both&, const TakeoverWrite&)>    on_v3_takeover;
    std::function<void(Both&, const RelationWrite&)>    on_v3_relation;
    // Called when a pair is dropped: a store that mirrors the pair's writes starts again with the next pair.
    std::function<void(const Both&)> on_pair_end;
    // Called with every call a step made on the pair's in-memory store and that store's answer: another store can be
    // given the same call and its answer compared.
    std::function<void(Both&, const std::string& expected_head, std::uint64_t fence, const ProgramTransitionPublication&,
                       const std::optional<ProgramExecutionLease>& expected_lease,
                       const std::optional<ProgramExecutionLease>& next_lease, ProgramTransitionPublishResult)>
        on_store_publish;
    std::function<void(Both&, const std::string& run_id, const std::string& expected_head, std::uint64_t fence,
                       const std::optional<ProgramExecutionLease>& expected_lease, ProgramTransitionPublishResult)>
        on_store_takeover;
    std::function<void(Both&, bool insert, const std::string& parent, std::uint64_t fence,
                       std::optional<std::uint64_t> expected_row_version, const ProgramChildRecord&,
                       const ProgramChildRelationOutcome&)>
        on_store_relation;
};
inline BothHooks& both_hooks() {
    static BothHooks hooks;
    return hooks;
}

struct Both {
    explicit Both(std::uint64_t frame_k, std::string owner_scope = kOwner, KeptScopeOptions scopes = kFixtureKeptScopes);
    /// A script that writes to the layout alone never compares: the hook looks at the pair once more when it is dropped.
    ~Both() {
        if (on_step) on_step(*this, "the end of the pair");
        if (both_hooks().on_pair_end) both_hooks().on_pair_end(*this);
    }
    Both(const Both&)            = delete;
    Both& operator=(const Both&) = delete;
    InMemoryProgramTransitionStore                   store{
        detail::InMemoryStoreShadowAccess::make_store(detail::InMemoryStoreShadowAccess::InternalOptions{true})};
    MemoryV3Storage                                  v3;
    std::string                                      owner;
    std::map<std::string, std::string, std::less<>>  last_bytes;  // the bytes of the last published publication of a run
    std::set<std::string>                            runs;
    std::set<std::string>                            lineages;
    std::map<std::string, std::set<std::string>>     lineage_heads;
    std::set<std::string>                            effect_ids;
    std::map<std::string, std::set<std::string>>     children;  // parent -> children
    /// Called at the end of every comparison with the step's label: lets a test look at the pair after each step.
    std::function<void(Both&, const std::string&)>   on_step;
    std::string head_id(const std::string& run_id) const {
        const auto latest = store.latest_sync(owner, run_id);
        return latest ? latest->id : std::string();
    }
};

inline Both::Both(std::uint64_t frame_k, std::string owner_scope, KeptScopeOptions scopes)
    : v3([&] {
          auto cfg = config_with_k(frame_k);
          if (both_hooks().shared_blob_threshold_bytes.has_value()) {
              cfg.shared_blob_threshold_bytes = *both_hooks().shared_blob_threshold_bytes;
          }
          return cfg;
      }(), LayoutOptions{3}, both_hooks().scopes.value_or(scopes)), owner(std::move(owner_scope)),
      on_step(both_hooks().on_step) {
    if (both_hooks().on_store_plan) {
        detail::InMemoryStoreShadowAccess::set_plan_hook(store, both_hooks().on_store_plan);
    }
}

// The subjects the differential reads after each step: everything the script has touched, and ids it has not.
test_support::ShadowSubjects subjects_of_both(const Both& b) {
    test_support::ShadowSubjects subjects;
    subjects.owner = b.owner;
    subjects.runs  = b.runs;
    for (const auto& [parent, kids] : b.children) {
        subjects.runs.insert(parent);
        subjects.children.insert(kids.begin(), kids.end());
    }
    subjects.lineages      = b.lineages;
    subjects.lineage_heads = b.lineage_heads;
    subjects.effect_ids    = b.effect_ids;
    subjects.afters        = {0, 1, 2, 3, 4, 1000};
    subjects.last_bytes    = &b.last_bytes;
    return subjects;
}

// Every public read and every method of the validator's reads, on the store and on the v3 layout of the pair.
void compare_all(Both& b, const std::string& label) {
    SCOPED_TRACE("after: " + label);
    const auto                 subjects = subjects_of_both(b);
    test_support::Differences found;
    test_support::compare_public_reads(b.store, b.v3, subjects, found);
    test_support::compare_validator_reads(b.store, b.v3, subjects, found);
    for (const std::string& entry : found) ADD_FAILURE() << entry;
    if (b.on_step) b.on_step(b, label);
}

// ---------------------------------------------------------------------------------------------------------------------
// A publication, decided three ways: by the validator on the adapter over the store's loads, by the validator on the v3
// reads (which then writes the transaction through the 7b writer), and by the store itself.
// ---------------------------------------------------------------------------------------------------------------------

struct Decision {
    bool                          validated = false;  // the request passed prepare_transition
    bool                          stale = false;      // the writer's fence is below the stored one: answered before the validator
    transition::TransitionVerdict verdict = transition::TransitionVerdict::Conflict;
    transition::TransitionPlan    plan;
};

ProgramTransitionPublishResult to_result(const Decision& decision) {
    if (!decision.validated) return ProgramTransitionPublishResult::Conflict;
    if (decision.stale) return ProgramTransitionPublishResult::Stale;
    switch (decision.verdict) {
        case transition::TransitionVerdict::Proceed: return ProgramTransitionPublishResult::Published;
        case transition::TransitionVerdict::AlreadyPresent: return ProgramTransitionPublishResult::AlreadyPresent;
        case transition::TransitionVerdict::Conflict: return ProgramTransitionPublishResult::Conflict;
    }
    return ProgramTransitionPublishResult::Conflict;
}

const char* result_name(ProgramTransitionPublishResult result) {
    switch (result) {
        case ProgramTransitionPublishResult::Published: return "Published";
        case ProgramTransitionPublishResult::AlreadyPresent: return "AlreadyPresent";
        case ProgramTransitionPublishResult::Conflict: return "Conflict";
        case ProgramTransitionPublishResult::Stale: return "Stale";
        case ProgramTransitionPublishResult::Unknown: return "Unknown";
        case ProgramTransitionPublishResult::Collected: return "Collected";
        case ProgramTransitionPublishResult::RetryableConflict: return "RetryableConflict";
    }
    return "?";
}

void commit_stage(Stage& stage) {
    const StageVerdict verdict = stage.check();
    if (!verdict.ok()) throw std::runtime_error("the layout refused the stage: " + verdict.detail);
    if (!stage.commit()) throw std::runtime_error("the stage did not commit");
}

Decision oracle_decide(Both& b, const std::string& expected, std::uint64_t fence, const ProgramTransitionPublication& pub,
                       const ProgramExecutionLease* expected_lease, const ProgramExecutionLease* next_lease) {
    Decision decision;
    const auto bytes = transition::prepare_transition(b.owner, expected, fence, pub, nullptr, nullptr, expected_lease, next_lease);
    if (!bytes) return decision;
    decision.validated = true;
    const std::string run_id = pub.run_record.run_id();
    const auto run     = b.store.load_sync(b.owner, run_id);
    if (run && transition::writer_fence_is_below_stored(fence, run->continuation().fence)) {
        decision.stale = true;
        return decision;
    }
    const auto journal = b.store.latest_sync(b.owner, run_id);
    const auto plan    = b.store.load_migration_plan_sync(b.owner, run_id);
    const auto lease   = b.store.load_execution_lease_sync(b.owner, run_id);
    const auto found   = b.last_bytes.find(run_id);
    const std::string last = found == b.last_bytes.end() ? std::string() : found->second;
    std::optional<transition::CurrentHead> head;
    if (run && journal) head.emplace(transition::CurrentHead{*run, *journal, plan, last});
    StoreReads                    reads(b.store, b.owner);
    transition::TransitionRequest request{b.owner, expected, fence, pub, *bytes, nullptr, nullptr, expected_lease, next_lease, true};
    decision.verdict = transition::validate_transition(request, head ? &*head : nullptr, lease ? &*lease : nullptr, reads, decision.plan);
    return decision;
}

Decision v3_decide_and_write(Both& b, const std::string& expected, std::uint64_t fence, const ProgramTransitionPublication& pub,
                             const ProgramExecutionLease* expected_lease, const ProgramExecutionLease* next_lease) {
    Decision decision;
    const auto vouched = transition::prepare_vouched_transition(b.owner, expected, fence, pub, nullptr, nullptr, expected_lease, next_lease);
    if (!vouched) return decision;
    decision.validated = true;
    MemoryV3Reader reader(b.v3);
    if (reader.writer_is_stale(b.owner, pub.run_record.run_id(), fence)) {
        decision.stale = true;
        return decision;
    }
    const auto current = reader.current_run(b.owner, pub.run_record.run_id(), pub.journal_record.id, true);
    std::optional<transition::CurrentHead> head;
    if (current) head.emplace(current->head());
    MemoryV3Reads                 reads(b.v3, b.owner);
    transition::TransitionRequest request{b.owner, expected, fence, pub, vouched->text(), nullptr, nullptr,
                                          expected_lease, next_lease, true, &*vouched};
    decision.verdict = transition::validate_transition(
        request, head ? &*head : nullptr, current && current->lease ? &*current->lease : nullptr, reads, decision.plan);
    if (decision.verdict != transition::TransitionVerdict::Proceed) return decision;
    std::optional<ProgramChildRelationHead> parent_before;
    std::optional<ProgramChildRelationHead> own_before;
    if (decision.plan.relation_head) {
        parent_before = reads.relation_head(decision.plan.relation_head->data().parent_run_id, transition::TransitionReads::Lock::None);
    }
    if (decision.plan.closed_relation_head) {
        own_before = reads.relation_head(decision.plan.closed_relation_head->data().parent_run_id, transition::TransitionReads::Lock::None);
    }
    PublicationWrite write{request, decision.plan, parent_before, own_before};
    Stage            stage = b.v3.codec().write_publication(b.v3.layout(), write);
    commit_stage(stage);
    if (both_hooks().on_v3_publication) both_hooks().on_v3_publication(b, write);
    return decision;
}

struct Step {
    std::optional<ProgramExecutionLease> expected_lease;
    std::optional<ProgramExecutionLease> next_lease;
    std::optional<std::string>           expected_head;
    std::optional<std::uint64_t>         fence;
    ProgramTransitionPublishResult       expect = ProgramTransitionPublishResult::Published;
};

void track(Both& b, const ProgramTransitionPublication& pub, const transition::TransitionPlan& plan) {
    b.runs.insert(pub.run_record.run_id());
    for (const auto* lineage : {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
        if (!*lineage) continue;
        b.lineages.insert((*lineage)->lineage_id());
        b.lineage_heads[(*lineage)->lineage_id()].insert((*lineage)->id());
    }
    for (const auto& effect : pub.effects) b.effect_ids.insert(effect.effect().effect_id());
    if (plan.relation_row) b.children[plan.relation_row->parent_run_id()].insert(plan.relation_row->child_run_id());
    if (plan.relation_row) b.runs.insert(plan.relation_row->child_run_id());
}

// What the store holds for the runs and parents a script touched, as text: a Stale answer must leave it as it was.
std::string store_fingerprint(Both& b) {
    std::string out;
    std::set<std::string> ids = b.runs;
    for (const auto& [parent, kids] : b.children) {
        (void)kids;
        ids.insert(parent);
    }
    for (const std::string& r : ids) {
        out += "|" + r + ":" + text(b.store.load_sync(b.owner, r)) + text(b.store.latest_sync(b.owner, r)) +
               text(b.store.load_events_sync(b.owner, r, 0)) + text(b.store.load_effects_sync(b.owner, r, 0)) +
               text(b.store.load_javascript_commands_sync(b.owner, r, 0)) + text(b.store.load_execution_lease_sync(b.owner, r)) +
               text(b.store.load_child_relation_head_sync(b.owner, r)) + text(b.store.load_child_relations_sync(b.owner, r, false));
    }
    return out;
}

ProgramTransitionPublishResult step_publish(Both& b, const std::string& label, const ProgramTransitionPublication& pub, Step step = {}) {
    SCOPED_TRACE("step: " + label);
    const std::string run_id   = pub.run_record.run_id();
    const std::string expected = step.expected_head ? *step.expected_head : b.head_id(run_id);
    const std::uint64_t fence  = step.fence ? *step.fence : pub.run_record.continuation().fence;
    const ProgramExecutionLease* expected_lease = step.expected_lease ? &*step.expected_lease : nullptr;
    const ProgramExecutionLease* next_lease     = step.next_lease ? &*step.next_lease : nullptr;

    const std::string store_before = store_fingerprint(b);
    const std::string layout_before = b.v3.layout().describe();
    const Decision oracle = oracle_decide(b, expected, fence, pub, expected_lease, next_lease);
    const Decision v3     = v3_decide_and_write(b, expected, fence, pub, expected_lease, next_lease);
    const auto     result = b.store.compare_publish_execution_sync(
        b.owner, expected, fence, pub, step.expected_lease, step.next_lease);
    if (both_hooks().on_store_publish) {
        both_hooks().on_store_publish(b, expected, fence, pub, step.expected_lease, step.next_lease, result);
    }

    EXPECT_EQ(result, step.expect) << "the store answered " << result_name(result) << ", the step expects " << result_name(step.expect);
    EXPECT_EQ(to_result(oracle), result) << "the validator on the store's loads answered " << result_name(to_result(oracle));
    EXPECT_EQ(to_result(v3), result) << "the validator on the v3 reads answered " << result_name(to_result(v3));
    EXPECT_TRUE(plan_text(oracle.plan) == plan_text(v3.plan)) << "the plans differ\n  oracle: " << plan_text(oracle.plan).substr(0, 300)
                                                                << "\n  v3:     " << plan_text(v3.plan).substr(0, 300);
    if (result == ProgramTransitionPublishResult::Published) {
        b.last_bytes[run_id] = pub.serialize_canonical();
        track(b, pub, v3.plan);
    }
    if (result == ProgramTransitionPublishResult::Stale) {
        EXPECT_TRUE(store_fingerprint(b) == store_before) << "a Stale answer changed what the store holds";
        EXPECT_TRUE(b.v3.layout().describe() == layout_before) << "a Stale answer changed the layout";
    }
    compare_all(b, label);
    return result;
}

// ---- takeovers -------------------------------------------------------------------------------------------------------

struct StoreSource {
    const InMemoryProgramTransitionStore& store;
    std::optional<ProgramRunRecord>     run(std::string_view o, std::string_view r) const { return store.load_sync(o, r); }
    std::optional<ProgramJournalRecord> journal(std::string_view o, std::string_view r) const { return store.latest_sync(o, r); }
    std::optional<ProgramExecutionLease> lease(std::string_view o, std::string_view r) const { return store.load_execution_lease_sync(o, r); }
    std::optional<ProgramRunLineage>    lineage(std::string_view o, std::string_view r) const { return store.load_run_lineage_sync(o, r); }
    bool stale(std::string_view, std::string_view, std::uint64_t fence, const ProgramRunRecord& run) const {
        return transition::writer_fence_is_below_stored(fence, run.continuation().fence);
    }
};
struct V3Source {
    MemoryV3Reader reader;
    std::optional<ProgramRunRecord>     run(std::string_view o, std::string_view r) const { return reader.run(o, r); }
    std::optional<ProgramJournalRecord> journal(std::string_view o, std::string_view r) const { return reader.latest(o, r); }
    std::optional<ProgramExecutionLease> lease(std::string_view o, std::string_view r) const { return reader.execution_lease(o, r); }
    std::optional<ProgramRunLineage>    lineage(std::string_view o, std::string_view r) const { return reader.run_lineage(o, r); }
    bool stale(std::string_view o, std::string_view r, std::uint64_t fence, const ProgramRunRecord&) const {
        return reader.writer_is_stale(o, r, fence);
    }
};

struct TakeoverDecision {
    bool                                           stale = false;  // the fence is below the stored one: answered before the lease
    std::optional<transition::TakeoverPublication> takeover;
};

template <typename Source>
TakeoverDecision decide_takeover(const Source& source, std::string_view owner, std::string_view run_id,
                                                               std::string_view expected_head, std::uint64_t fence,
                                                               const ProgramExecutionLease* expected_lease) {
    if (!transition::valid_takeover_request(owner, run_id, expected_head, fence)) return {};
    const auto run = source.run(owner, run_id);
    if (!run) return {};
    if (source.stale(owner, run_id, fence, *run)) return TakeoverDecision{true, std::nullopt};
    const auto journal = source.journal(owner, run_id);
    if (!journal) return {};
    const auto lease = source.lease(owner, run_id);
    if (!transition::takeover_lease_binds(owner, *run, lease ? &*lease : nullptr, expected_lease)) return {};
    const auto lineage = source.lineage(owner, run_id);
    return TakeoverDecision{false, transition::prepare_takeover(owner, run_id, expected_head, fence, *run, *journal, lineage)};
}

struct TakeoverStep {
    std::optional<ProgramExecutionLease> expected_lease;
    std::optional<std::string>           expected_head;
    std::optional<std::uint64_t>         fence;
    ProgramTransitionPublishResult       expect = ProgramTransitionPublishResult::Published;
};

TakeoverDecision v3_takeover_decision(Both& b, const std::string& run_id, const std::string& expected_head, std::uint64_t fence,
                                      const ProgramExecutionLease* expected_lease) {
    auto decision = decide_takeover(V3Source{MemoryV3Reader(b.v3)}, b.owner, run_id, expected_head, fence, expected_lease);
    if (decision.takeover) {
        TakeoverWrite write{b.owner, expected_head, fence, *decision.takeover, expected_lease};
        Stage         stage = b.v3.codec().write_takeover(b.v3.layout(), write);
        commit_stage(stage);
        if (both_hooks().on_v3_takeover) both_hooks().on_v3_takeover(b, write);
    }
    return decision;
}
std::optional<transition::TakeoverPublication> v3_takeover(Both& b, const std::string& run_id, const std::string& expected_head,
                                                           std::uint64_t fence, const ProgramExecutionLease* expected_lease) {
    return v3_takeover_decision(b, run_id, expected_head, fence, expected_lease).takeover;
}

ProgramTransitionPublishResult step_takeover(Both& b, const std::string& label, const std::string& run_id, TakeoverStep step = {}) {
    SCOPED_TRACE("step: " + label);
    const std::string expected = step.expected_head ? *step.expected_head : b.head_id(run_id);
    const auto        current  = b.store.load_sync(b.owner, run_id);
    const std::uint64_t fence  = step.fence ? *step.fence : (current ? current->continuation().fence : 1);
    const ProgramExecutionLease* expected_lease = step.expected_lease ? &*step.expected_lease : nullptr;

    const std::string store_before  = store_fingerprint(b);
    const std::string layout_before = b.v3.layout().describe();
    const auto oracle_decision = decide_takeover(StoreSource{b.store}, b.owner, run_id, expected, fence, expected_lease);
    const auto v3_decision     = v3_takeover_decision(b, run_id, expected, fence, expected_lease);
    const auto& oracle = oracle_decision.takeover;
    const auto& v3     = v3_decision.takeover;
    const auto result = step.expected_lease
        ? b.store.compare_publish_takeover_execution_sync(b.owner, run_id, expected, fence, *step.expected_lease)
        : b.store.compare_publish_takeover_sync(b.owner, run_id, expected, fence);
    if (both_hooks().on_store_takeover) both_hooks().on_store_takeover(b, run_id, expected, fence, step.expected_lease, result);

    EXPECT_EQ(result, step.expect) << "the store answered " << result_name(result) << ", the step expects " << result_name(step.expect);
    const auto as_result = [](const TakeoverDecision& d) {
        return d.stale ? ProgramTransitionPublishResult::Stale
                       : d.takeover ? ProgramTransitionPublishResult::Published : ProgramTransitionPublishResult::Conflict;
    };
    EXPECT_EQ(as_result(oracle_decision), result) << "the takeover decided over the store's loads answered " << result_name(as_result(oracle_decision));
    EXPECT_EQ(as_result(v3_decision), result) << "the takeover decided over the v3 reads answered " << result_name(as_result(v3_decision));
    if (result == ProgramTransitionPublishResult::Stale) {
        EXPECT_TRUE(store_fingerprint(b) == store_before) << "a Stale answer changed what the store holds";
        EXPECT_TRUE(b.v3.layout().describe() == layout_before) << "a Stale answer changed the layout";
    }
    if (oracle && v3) {
        EXPECT_TRUE(oracle->run_record.serialize_canonical() == v3->run_record.serialize_canonical());
        EXPECT_TRUE(oracle->journal_record.serialize_canonical() == v3->journal_record.serialize_canonical());
        EXPECT_TRUE(text(oracle->run_lineage) == text(v3->run_lineage));
    }
    if (result == ProgramTransitionPublishResult::Published) {
        b.last_bytes[run_id] = std::string();
        if (v3 && v3->run_lineage) b.lineage_heads[v3->run_lineage->lineage_id()].insert(v3->run_lineage->id());
    }
    compare_all(b, label);
    return result;
}

// ---- standalone relation writes ----------------------------------------------------------------------------------------

struct RelationResult {
    ProgramChildRelationStatus              status = ProgramChildRelationStatus::Refused;
    ProgramChildRelationRefusal             refusal = ProgramChildRelationRefusal::Invalid;
    std::optional<ProgramChildRelation>     row;
    std::optional<ProgramChildRelationHead> head;
};

void expect_same_relation(const RelationResult& a, const RelationResult& b, const std::string& what) {
    EXPECT_TRUE(a.status == b.status) << what << ": status";
    EXPECT_TRUE(a.refusal == b.refusal) << what << ": refusal";
    EXPECT_TRUE(text(a.row) == text(b.row)) << what << ": row";
    EXPECT_TRUE(text(a.head) == text(b.head)) << what << ": head";
}

enum class RelationOp : std::uint8_t { Insert, Update };

void step_relation(Both& b, const std::string& label, RelationOp op, const std::string& parent, std::uint64_t fence,
                   std::optional<std::uint64_t> expected_row_version, const ProgramChildRecord& child,
                   ProgramChildRelationStatus expect_status, ProgramChildRelationRefusal expect_refusal = ProgramChildRelationRefusal::None) {
    SCOPED_TRACE("step: " + label);
    const auto plan = [&](transition::TransitionReads& reads) {
        return op == RelationOp::Insert
                   ? transition::plan_relation_insert(reads, b.owner, parent, fence, child, false)
                   : transition::plan_relation_update(reads, b.owner, parent, fence, expected_row_version, child, nullptr);
    };
    RelationResult oracle;
    {
        StoreReads reads(b.store, b.owner);
        auto       planned = plan(reads);
        oracle = RelationResult{planned.status, planned.refusal, planned.row, planned.head};
    }
    RelationResult v3;
    {
        MemoryV3Reads reads(b.v3, b.owner);
        auto          planned = plan(reads);
        v3 = RelationResult{planned.status, planned.refusal, planned.row, planned.head};
        if (planned.status == ProgramChildRelationStatus::Applied) {
            const auto before = reads.relation_head(parent, transition::TransitionReads::Lock::None);
            RelationWrite write{b.owner, *planned.row, *planned.head, before};
            Stage         stage = b.v3.codec().write_relation(b.v3.layout(), write);
            commit_stage(stage);
            if (both_hooks().on_v3_relation) both_hooks().on_v3_relation(b, write);
        }
    }
    const ProgramChildRelationOutcome out = op == RelationOp::Insert
        ? b.store.insert_child_relation_sync(b.owner, parent, fence, child)
        : b.store.update_child_relation_sync(b.owner, parent, fence, expected_row_version, child);
    if (both_hooks().on_store_relation) {
        both_hooks().on_store_relation(b, op == RelationOp::Insert, parent, fence, expected_row_version, child, out);
    }
    const RelationResult store{out.status, out.refusal, out.relation, out.head};
    EXPECT_TRUE(store.status == expect_status) << "the store's status differs from the step's";
    EXPECT_TRUE(store.refusal == expect_refusal) << "the store's refusal differs from the step's";
    expect_same_relation(oracle, store, "the validator planners on the store's loads");
    expect_same_relation(v3, store, "the validator planners on the v3 reads");
    b.children[parent].insert(child.child_run_id);
    b.runs.insert(child.child_run_id);
    b.runs.insert(parent);
    compare_all(b, label);
}

// ---------------------------------------------------------------------------------------------------------------------
// Shapes the store cannot be given: written to the layout alone, as the writer's own tests do.
// ---------------------------------------------------------------------------------------------------------------------

void v3_write_unchecked(Both& b, const ProgramTransitionPublication& pub, const ProgramExecutionLease* expected_lease = nullptr,
                        const ProgramExecutionLease* next_lease = nullptr, const GraphMigrationCapsule* capsule = nullptr) {
    const record_v3::VouchedText vouched = record_v3::vouch_publication(pub);
    MemoryV3Reader               reader(b.v3);
    const auto                   latest   = reader.latest(b.owner, pub.run_record.run_id());
    const std::string            expected = latest ? latest->id : std::string();
    transition::TransitionRequest request{b.owner, expected, pub.run_record.continuation().fence, pub, vouched.text(), nullptr,
                                          capsule, expected_lease, next_lease, true, &vouched};
    transition::TransitionPlan plan;
    PublicationWrite           write{request, plan, std::nullopt, std::nullopt};
    Stage                      stage = b.v3.codec().write_publication(b.v3.layout(), write);
    commit_stage(stage);
    if (both_hooks().on_v3_publication) both_hooks().on_v3_publication(b, write);
    if (b.on_step) b.on_step(b, "unchecked write: " + pub.run_record.run_id());
}

// What the layout answers for a publication that was written to it: the typed values that went in.
void expect_visible(Both& b, const ProgramTransitionPublication& pub, const std::string& label) {
    SCOPED_TRACE("visible: " + label);
    MemoryV3Reader     reader(b.v3);
    MemoryV3Reads      reads(b.v3, b.owner);
    const std::string& o      = b.owner;
    const std::string  run_id = pub.run_record.run_id();
    same(std::optional<ProgramRunRecord>(pub.run_record), reader.run(o, run_id), "run record");
    same(std::optional<ProgramJournalRecord>(pub.journal_record), reader.latest(o, run_id), "journal record");
    same(std::optional<ProgramRunRecord>(pub.run_record), reads.run_record(run_id, transition::TransitionReads::Lock::None), "run_record");
    for (const auto* lineage : {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
        if (!*lineage) continue;
        const std::string id = (*lineage)->lineage_id();
        same(std::optional<ProgramRunLineage>(**lineage), reader.lineage(o, id), "lineage head of " + id);
        same(std::optional<ProgramRunLineage>(**lineage), reader.lineage_head(o, id, (*lineage)->id()), "lineage head by id");
        same(std::optional<ProgramRunLineage>(**lineage), reads.lineage_head(id, transition::TransitionReads::Lock::None),
             "lineage_head");
    }
    if (pub.run_lineage) {
        same(std::optional<ProgramRunLineage>(*pub.run_lineage), reader.run_lineage(o, run_id), "run lineage");
        EXPECT_TRUE(reads.run_lineage_id(run_id) == std::optional<std::string>(pub.run_lineage->lineage_id())) << "run_lineage_id";
    }
    if (pub.run_generation) {
        const std::string id = pub.run_generation->lineage_id();
        same(std::optional<ProgramRunGeneration>(*pub.run_generation), reader.generation(o, id, pub.run_generation->generation()),
             "generation");
        same(std::optional<ProgramRunGeneration>(*pub.run_generation), reads.generation(id, pub.run_generation->generation()),
             "generation by the validator's read");
        const auto initial = reader.generation_initial_publication(o, id, pub.run_generation->generation());
        ASSERT_TRUE(initial.has_value());
        EXPECT_TRUE(initial->serialize_canonical() == pub.serialize_canonical()) << "the generation-initial publication";
    }
    for (const auto& effect : pub.effects) {
        EXPECT_TRUE(reads.effect_id_published(run_id, effect.effect().effect_id())) << "effect id";
    }
    std::vector<std::string> synthesis_ids;
    for (const auto& record : reader.child_syntheses(o, run_id)) synthesis_ids.push_back(record.id());
    for (const auto& record : pub.child_synthesis_records) {
        EXPECT_TRUE(std::find(synthesis_ids.begin(), synthesis_ids.end(), record.id()) != synthesis_ids.end()) << "synthesis record";
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// The retry cases (design 7, "idempotent retry"): the verdict of a request that repeats a publication.
// ---------------------------------------------------------------------------------------------------------------------

constexpr ProgramTransitionPublishResult kPublishedResult = ProgramTransitionPublishResult::Published;
constexpr ProgramTransitionPublishResult kAlready   = ProgramTransitionPublishResult::AlreadyPresent;
constexpr ProgramTransitionPublishResult kConflict  = ProgramTransitionPublishResult::Conflict;
constexpr ProgramTransitionPublishResult kStale     = ProgramTransitionPublishResult::Stale;

Step expecting(ProgramTransitionPublishResult expect) {
    Step step;
    step.expect = expect;
    return step;
}
Step retry_of(const ProgramTransitionPublication& previous, ProgramTransitionPublishResult expect) {
    Step step;
    step.expected_head = previous.journal_record.id;
    step.expect        = expect;
    return step;
}

// ---------------------------------------------------------------------------------------------------------------------
// The scripts of the differential test. Each one drives a pair of stores from empty through the steps above.
// ---------------------------------------------------------------------------------------------------------------------

ProgramJavaScriptCommandJournalEntry await_for(std::uint64_t sequence) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('2'), 1, JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        std::nullopt, std::nullopt, json{{"root.await.1", 1700000000000LL}}});
}

// The publication after `previous` that carries command entry number `command_sequence` of the run's first command.
ProgramTransitionPublication keep_pub(const ProgramTransitionPublication& previous, std::int64_t time,
                                      std::uint64_t command_sequence) {
    auto pub     = next_pub(previous, time);
    pub.commands = {command_sequence == 1 ? command_for("", 1) : await_for(command_sequence)};
    return pub;
}

// The lease entries the run's segments hold, and the lease columns of its ref.
std::size_t lease_entries_of(Both& b, const std::string& run_id) {
    const auto&       layout = b.v3.layout();
    const std::uint64_t run   = *layout.find_run(*layout.find_owner(kOwner), run_id);
    std::size_t         n     = 0;
    for (const auto& segment : b.v3.codec().replay_run_stream(layout, run)) n += segment.lease.has_value() ? 1u : 0u;
    return n;
}
void expect_lease_columns(Both& b, const std::string& run_id, const std::optional<ProgramExecutionLease>& lease,
                          std::optional<std::uint64_t> sequence) {
    const auto& layout = b.v3.layout();
    const auto  ref    = layout.run_ref(*layout.find_run(*layout.find_owner(kOwner), run_id));
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(ref->lease_id, lease ? std::optional<std::string>(lease->id()) : std::nullopt);
    EXPECT_EQ(ref->lease_segment_sequence, sequence);
}



inline void script_ARunWithoutALineageThroughItsWholeLife(Both& b) {
    const auto start = first_pub("run-1", solo_budget(), 10);
    step_publish(b, "first publication", start);
    step_publish(b, "exact retry of the first publication", start, [] {
        Step step = expecting(kAlready);
        step.expected_head = std::string();
        return step;
    }());
    Step wrong = expecting(kConflict);
    wrong.expected_head = digest('9');
    const auto second = next_pub(start, 20);
    step_publish(b, "increment against a head that is not the head", second, wrong);
    Step wrong_fence = expecting(kConflict);
    wrong_fence.fence = 2;
    step_publish(b, "increment at a fence that is not the stored one", second, wrong_fence);
    step_publish(b, "increment", second);
    step_publish(b, "exact retry of the increment", second, retry_of(start, kAlready));
    const auto interrupted = interrupted_effect_pub(second);
    step_publish(b, "increment with an effect, the run interrupted", interrupted);
    step_takeover(b, "takeover of an interrupted run", "run-1");
    step_publish(b, "retry of the publication from before the takeover", interrupted, retry_of(second, kStale));
    TakeoverStep stale = {};
    stale.expected_head = second.journal_record.id;
    stale.expect = kConflict;
    step_takeover(b, "takeover against a head that is not the head", "run-1", stale);

    const auto other = first_pub("run-3", solo_budget(), 10);
    step_publish(b, "first publication of a second run", other);
    step_takeover(b, "takeover of a running run", "run-3");
    const ProgramTransitionPublication taken{*b.store.load_sync(kOwner, "run-3"), *b.store.latest_sync(kOwner, "run-3"), {}, {}};
    step_publish(b, "increment at the new fence", next_pub(taken, 70));
    step_takeover(b, "second takeover of the same run", "run-3");
}

inline void script_ACommandSetsTheLatestCommandAndLaterIncrementsCarryItForward(Both& b) {
    const auto start = first_pub("run-4", solo_budget(), 10);
    step_publish(b, "first publication", start);
    auto second = next_pub(start, 20);
    second.commands = {command_for("run-4", 1)};
    step_publish(b, "increment with a command", second);
    const auto third = next_pub(second, 30);
    step_publish(b, "increment after the command", third);
    step_takeover(b, "takeover after the command", "run-4");
    const ProgramTransitionPublication taken{*b.store.load_sync(kOwner, "run-4"), *b.store.latest_sync(kOwner, "run-4"), {}, {}};
    step_publish(b, "increment after the takeover", next_pub(taken, 60));
}

inline void script_ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover(Both& b) {
    auto start = with_run_data(first_pub("run-l", solo_budget(), 10), [](ProgramRunRecordData& data) {
        data.recorded_binding_set_fingerprint = digest('4');
    });
    const auto lease1 = lease_for(start, digest('6'));
    Step acquire;
    acquire.next_lease = lease1;
    step_publish(b, "first publication, lease acquired", start, acquire);

    auto second = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-l", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    const auto lease2 = lease_for(second, digest('7'));
    Step replace;
    replace.expected_lease = lease1;
    replace.next_lease     = lease2;
    step_publish(b, "increment, lease replaced", second, replace);

    TakeoverStep without_lease = {};
    without_lease.expect = kConflict;
    step_takeover(b, "takeover that does not name the held lease", "run-l", without_lease);
    TakeoverStep with_lease = {};
    with_lease.expected_lease = lease2;
    step_takeover(b, "takeover that ends the lease", "run-l", with_lease);

    const auto other  = first_pub("run-r", solo_budget(), 10);
    const auto lease3 = lease_for(other, digest('8'));
    Step take;
    take.next_lease = lease3;
    step_publish(b, "first publication of another run, lease acquired", other, take);
    Step release;
    release.expected_lease = lease3;
    step_publish(b, "terminal publication, lease released", terminal_pub(other, 20), release);
}

inline void script_AWriterBelowTheStoredFenceIsStaleAndNothingIsWritten(Both& b) {
    const auto start = first_pub("run-s", solo_budget(), 10);
    step_publish(b, "first publication", start);
    auto progress = next_pub(start, 20);
    progress.commands = {command_for("run-s", 1)};
    step_publish(b, "progress with a command", progress);
    step_publish(b, "exact retry while the writer holds the stored fence", progress, retry_of(start, kAlready));
    const auto superseded = next_pub(start, 21);
    step_publish(b, "equal fence with a moved head: a publication", superseded, retry_of(start, kConflict));
    TakeoverStep moved;
    moved.expected_head = start.journal_record.id;
    moved.expect        = kConflict;
    step_takeover(b, "equal fence with a moved head: a takeover", "run-s", moved);

    step_takeover(b, "takeover", "run-s");
    const std::string taken_head = b.head_id("run-s");
    const ProgramTransitionPublication taken{*b.store.load_sync(kOwner, "run-s"), *b.store.latest_sync(kOwner, "run-s"), {}, {}};

    step_publish(b, "exact retry of a publication made before the takeover", progress, retry_of(start, kStale));
    step_publish(b, "another publication of the superseded writer, naming the old head", superseded, retry_of(start, kStale));
    Step on_new_head = expecting(kStale);
    on_new_head.expected_head = taken_head;
    step_publish(b, "the superseded writer naming the head the takeover wrote", superseded, on_new_head);
    Step disagreeing = expecting(kConflict);
    disagreeing.fence = 1;
    step_publish(b, "a publication that carries fence 2 and names fence 1: the writer's own fences disagree", next_pub(taken, 60),
                 disagreeing);

    TakeoverStep below_old_head;
    below_old_head.expected_head = start.journal_record.id;
    below_old_head.fence         = 1;
    below_old_head.expect        = kStale;
    step_takeover(b, "takeover below the stored fence, old head", "run-s", below_old_head);
    TakeoverStep below_new_head = below_old_head;
    below_new_head.expected_head = taken_head;
    step_takeover(b, "takeover below the stored fence, the head the takeover wrote", "run-s", below_new_head);
    TakeoverStep equal_moved = {};
    equal_moved.expected_head = start.journal_record.id;
    equal_moved.fence         = 2;
    equal_moved.expect        = kConflict;
    step_takeover(b, "takeover at the stored fence naming a head that moved", "run-s", equal_moved);
    TakeoverStep above = {};
    above.expected_head = taken_head;
    above.fence         = 3;
    above.expect        = kConflict;
    step_takeover(b, "takeover above the stored fence", "run-s", above);
    TakeoverStep absent = {};
    absent.expected_head = taken_head;
    absent.fence         = 1;
    absent.expect        = kConflict;
    step_takeover(b, "takeover of a run that is not stored has no fence to be below", "run-9", absent);

    // A lower-fence takeover whose lease does not bind is Stale, not Conflict: the fence is compared before the lease.
    const auto leased = first_pub("run-t", solo_budget(), 10);
    const auto lease  = lease_for(leased, digest('6'));
    Step take;
    take.next_lease = lease;
    step_publish(b, "first publication of a leased run", leased, take);
    TakeoverStep end_lease = {};
    end_lease.expected_lease = lease;
    step_takeover(b, "takeover that ends the lease", "run-t", end_lease);
    TakeoverStep unbound = {};
    unbound.expected_lease = lease;
    unbound.expected_head  = leased.journal_record.id;
    unbound.fence          = 1;
    unbound.expect         = kStale;
    step_takeover(b, "takeover below the stored fence naming a lease that no longer binds", "run-t", unbound);
    TakeoverStep unbound_at_fence = unbound;
    unbound_at_fence.fence  = 2;
    unbound_at_fence.expect = kConflict;
    step_takeover(b, "the same at the stored fence is a Conflict", "run-t", unbound_at_fence);

    // A fence above the stored one is a Conflict, whether the request names it for itself or the publication carries it.
    const auto fresh = first_pub("run-a", solo_budget(), 10);
    step_publish(b, "first publication of a run the fence tests raise", fresh);
    auto raised_data               = copy_run_record_data(fresh.run_record);
    raised_data.continuation.fence = 2;
    const ProgramTransitionPublication raised_base{ProgramRunRecord::create(std::move(raised_data)), fresh.journal_record, {}, {}};
    step_publish(b, "a publication above the stored fence", next_pub(raised_base, 20), expecting(kConflict));
    Step lower_named = retry_of(fresh, kConflict);
    lower_named.fence = 2;
    step_publish(b, "a publication at the stored fence naming fence 2", next_pub(fresh, 20), lower_named);
    TakeoverStep raise = {};
    raise.fence  = 2;
    raise.expect = kConflict;
    step_takeover(b, "takeover above the stored fence of a run at fence 1", "run-a", raise);
}

inline void script_ALineageRunATakeoverAndTheIncrementsAfterIt(Both& b) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    step_publish(b, "first publication with a lineage and its generation", first);
    step_publish(b, "exact retry of the first publication", first, [] {
        Step step = expecting(kAlready);
        step.expected_head = std::string();
        return step;
    }());
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    step_publish(b, "increment with a lineage head", second);
    step_takeover(b, "takeover of a run with a lineage", "lin-1");
    const std::string lineage_id = first.run_lineage->lineage_id();
    const ProgramTransitionPublication taken{*b.store.load_sync(kOwner, "lin-1"), *b.store.latest_sync(kOwner, "lin-1"), {}, {}};
    auto third = next_pub(taken, 60);
    attach_same_generation_lineage(third, *b.store.load_lineage_sync(kOwner, lineage_id));
    step_publish(b, "increment after the takeover", third);
}

inline void script_ChildRelationsThroughPublicationsAndStandaloneWrites(Both& b) {
    const auto parent = first_pub("par-1", parent_budget(), 10);
    step_publish(b, "first publication of a parent", parent);

    const auto x1 = child_record("x1", leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    step_relation(b, "standalone relation insert", RelationOp::Insert, "par-1", 1, std::nullopt, x1,
                  ProgramChildRelationStatus::Applied);
    step_relation(b, "the same insert again", RelationOp::Insert, "par-1", 1, std::nullopt, x1,
                  ProgramChildRelationStatus::AlreadyPresent);
    step_relation(b, "an insert at a fence that is not the parent's", RelationOp::Insert, "par-1", 2, std::nullopt,
                  child_record("x9", leaf_grant(), "par-1", 1, ProgramChildState::Publishing),
                  ProgramChildRelationStatus::Refused, ProgramChildRelationRefusal::FenceMismatch);

    auto c_first = first_pub("child-c", child_grant(), 20, "par-1", 1);
    const auto c_row = child_record("child-c", child_grant(), "par-1", 1, ProgramChildState::Dispatched);
    c_first.child_relations        = ProgramChildRelationPart{};
    c_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
    step_publish(b, "child first publication with a spawn row", c_first);

    auto g_first = first_pub("child-g", leaf_grant(), 25, "child-c", 2);
    g_first.child_relations = ProgramChildRelationPart{};
    g_first.child_relations->spawn =
        ProgramChildRelationSpawn{"child-c", 1, child_record("child-g", leaf_grant(), "child-c", 2, ProgramChildState::Dispatched)};
    step_publish(b, "grandchild first publication with a spawn row", g_first);

    auto dispatched  = x1;
    dispatched.state = ProgramChildState::Dispatched;
    step_relation(b, "standalone relation update, Publishing to Dispatched", RelationOp::Update, "par-1", 1, std::nullopt, dispatched,
                  ProgramChildRelationStatus::Applied);
    auto cancelled            = x1;
    cancelled.state           = ProgramChildState::Cancelled;
    cancelled.terminal_result = record_v3_cases::relation_child_result("x1", ProgramTerminalStatus::Cancelled);
    step_relation(b, "standalone relation update with a terminal result", RelationOp::Update, "par-1", 1, std::nullopt, cancelled,
                  ProgramChildRelationStatus::Applied);
    step_relation(b, "the same update again", RelationOp::Update, "par-1", 1, std::nullopt, cancelled,
                  ProgramChildRelationStatus::AlreadyPresent);
    step_relation(b, "an update of a row that is not there", RelationOp::Update, "par-1", 1, std::nullopt,
                  child_record("x7", leaf_grant(), "par-1", 1, ProgramChildState::Dispatched), ProgramChildRelationStatus::Refused,
                  ProgramChildRelationRefusal::RowMissing);

    auto c_done      = terminal_pub(c_first, 40);
    auto c_completed = c_row;
    c_completed.state           = ProgramChildState::Completed;
    c_completed.terminal_result = c_done.run_record.terminal_result();
    c_done.child_relations      = ProgramChildRelationPart{};
    c_done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_completed};
    step_publish(b, "child terminal publication: completion and close", c_done);

    step_publish(b, "parent terminal publication: close", terminal_pub(parent, 50));
    step_relation(b, "an insert into a closed set", RelationOp::Insert, "par-1", 1, std::nullopt,
                  child_record("x2", leaf_grant(), "par-1", 1, ProgramChildState::Publishing), ProgramChildRelationStatus::Refused,
                  ProgramChildRelationRefusal::Closed);
}

inline void script_ShapesTheStoreCannotBeGivenReadBackAsWritten(Both& b) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    v3_write_unchecked(b, first);
    expect_visible(b, first, "first publication with a lineage");
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    v3_write_unchecked(b, second);
    expect_visible(b, second, "increment with a lineage head");
    const std::string lineage_id = first.run_lineage->lineage_id();
    ASSERT_TRUE(v3_takeover(b, "lin-1", second.journal_record.id, 1, nullptr).has_value());

    // The successor generation: a new run in the same lineage, carrying a replacement receipt.
    auto successor = first_pub("lin-2", solo_budget(), 30);
    {
        MemoryV3Reader reader(b.v3);
        const auto     previous = *reader.lineage(kOwner, lineage_id);
        const auto&    run      = successor.run_record;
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
    v3_write_unchecked(b, successor);
    expect_visible(b, successor, "first publication of a generation successor");
    {
        MemoryV3Reader reader(b.v3);
        const auto     initial_two = reader.generation_initial_publication(kOwner, lineage_id, 2);
        ASSERT_TRUE(initial_two.has_value());
        EXPECT_TRUE(initial_two->serialize_canonical() == successor.serialize_canonical());
        const auto initial_one = reader.generation_initial_publication(kOwner, lineage_id, 1);
        ASSERT_TRUE(initial_one.has_value());
        EXPECT_TRUE(initial_one->serialize_canonical() == first.serialize_canonical());
    }

    // A fork and a recorded replay: their own lineage and the debited head of the source's.
    const auto source_head = *MemoryV3Reader(b.v3).lineage(kOwner, lineage_id);
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                             kOwner, "lin-1", digest('1'), "checkpoint-1", digest('1'),
                             ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::nullopt, json{{"resume", true}});
    auto fork = with_run_data(first_pub("fork-1", solo_budget(), 40),
                              [&](ProgramRunRecordData& data) { data.fork_receipt = receipt; });
    attach_initial_lineage(fork);
    fork.fork_source_lineage = debited_head(source_head, 40);
    v3_write_unchecked(b, fork);
    expect_visible(b, fork, "fork");

    const auto debited = *MemoryV3Reader(b.v3).lineage(kOwner, lineage_id);
    auto replay = with_run_data(first_pub("replay-1", solo_budget(), 50),
                                [&](ProgramRunRecordData& data) { data.recorded_binding_set_fingerprint = digest('4'); });
    attach_initial_lineage(replay);
    replay.recorded_replay_source_lineage = debited_head(debited, 50);
    replay.recorded_replay_source = ProgramRecordedReplaySource{"lin-1", digest('e'), digest('f'), replay.recorded_replay_source_lineage->id()};
    v3_write_unchecked(b, replay);
    expect_visible(b, replay, "recorded replay");
    {
        // Every head of the source lineage is found by its id, in the order they were written.
        MemoryV3Reader reader(b.v3);
        EXPECT_TRUE(reader.lineage_head(kOwner, lineage_id, source_head.id()).has_value());
        EXPECT_TRUE(reader.lineage_head(kOwner, lineage_id, fork.fork_source_lineage->id()).has_value());
        EXPECT_TRUE(reader.lineage_head(kOwner, lineage_id, replay.recorded_replay_source_lineage->id()).has_value());
        EXPECT_FALSE(reader.lineage_head(kOwner, lineage_id, "sha256:not-a-head").has_value());
    }

    const auto retained_start       = first_pub("retained-1", solo_budget(), 10);
    const auto retained_interrupted = interrupted_effect_pub(retained_start);
    const auto retained_one         = retained_result_pub(retained_interrupted, 30);
    const auto retained_two         = retained_result_pub(retained_one, 31);
    v3_write_unchecked(b, retained_start);
    expect_visible(b, retained_start, "retained-1 start");
    v3_write_unchecked(b, retained_interrupted);
    expect_visible(b, retained_interrupted, "retained-1 interrupted");
    v3_write_unchecked(b, retained_one);
    expect_visible(b, retained_one, "retained-1 keeps terminal result");
    v3_write_unchecked(b, retained_two);
    expect_visible(b, retained_two, "retained-1 keeps terminal result again");
}

inline void script_ASynthesisRecordAndASafePointCapsuleAreReadBackAsWritten(std::uint64_t k) {
    {
        Both b(k, "owner-golden");
        const auto pub = record_v3_cases::child_synthesis_publication(false);
        v3_write_unchecked(b, pub);
        expect_visible(b, pub, "first publication with a synthesis record, a lineage and a generation");
        MemoryV3Reader reader(b.v3);
        EXPECT_FALSE(reader.child_syntheses("owner-golden", pub.run_record.run_id()).empty());
    }
    {
        Both b(k, "owner-golden");
        const auto pub = record_v3_cases::publication_v7(true);
        v3_write_unchecked(b, pub);
        expect_visible(b, pub, "recorded replay with a synthesis record (fixture)");
    }
    Both b(k);
    auto start = first_pub("capsule-run", solo_budget(), 10);
    attach_initial_lineage(start);
    const auto lease = lease_for(start, digest('6'));
    v3_write_unchecked(b, start, nullptr, &lease);
    {
        MemoryV3Reader reader(b.v3);
        const auto     held = reader.execution_lease(kOwner, "capsule-run");
        ASSERT_TRUE(held.has_value());
        EXPECT_TRUE(held->id() == lease.id());
    }
    auto safe = next_pub(start, 20);
    attach_same_generation_lineage(safe, *start.run_lineage);
    const auto capsule = record_v3_cases::graph_migration_capsule();
    v3_write_unchecked(b, safe, &lease, nullptr, &capsule);
    expect_visible(b, safe, "safe point: the capsule stored, the lease released");
    MemoryV3Reader reader(b.v3);
    EXPECT_FALSE(reader.execution_lease(kOwner, "capsule-run").has_value());
    const auto stored = reader.graph_migration_capsule(kOwner, "capsule-run", capsule.source_lineage_head_id());
    ASSERT_TRUE(stored.has_value());
    EXPECT_TRUE(stored->serialize_canonical() == capsule.serialize_canonical());
    MemoryV3Reads reads(b.v3, kOwner);
    const auto    through_validator_reads = reads.graph_migration_capsule("capsule-run", capsule.source_lineage_head_id());
    ASSERT_TRUE(through_validator_reads.has_value());
    EXPECT_TRUE(through_validator_reads->id() == capsule.id());
    EXPECT_FALSE(reads.graph_migration_capsule("capsule-run", "sha256:not-a-head").has_value());
    EXPECT_FALSE(reads.graph_migration_capsule("other-run", capsule.source_lineage_head_id()).has_value());
}

inline void script_ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover(Both& b) {
    auto start = with_run_data(first_pub("run-k", solo_budget(), 10), [](ProgramRunRecordData& data) {
        data.recorded_binding_set_fingerprint = digest('4');
    });
    const auto lease1 = lease_for(start, digest('6'));
    Step acquire;
    acquire.next_lease = lease1;
    step_publish(b, "first publication, lease acquired", start, acquire);
    ProgramTransitionPublication previous = start;
    for (std::uint64_t n = 1; n <= 10; ++n) {
        const auto keep = keep_pub(previous, 20 + static_cast<std::int64_t>(n), n);
        Step       kept;
        kept.expected_lease = lease1;
        kept.next_lease     = lease1;
        step_publish(b, "command increment " + std::to_string(n) + ", lease kept", keep, kept);
        expect_lease_columns(b, "run-k", lease1, 1);
        previous = keep;
    }
    EXPECT_EQ(lease_entries_of(b, "run-k"), 1u) << "eleven segments, one lease entry";

    auto replaced = with_run_data(next_pub(previous, 200), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    replaced.events = {make_event("run-k", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 200, 1)};
    const auto lease2 = lease_for(replaced, digest('7'));
    Step replace;
    replace.expected_lease = lease1;
    replace.next_lease     = lease2;
    step_publish(b, "increment, lease replaced", replaced, replace);
    expect_lease_columns(b, "run-k", lease2, 12);

    const auto keep_again = keep_pub(replaced, 210, 11);
    Step       kept_again;
    kept_again.expected_lease = lease2;
    kept_again.next_lease     = lease2;
    step_publish(b, "command increment, the new lease kept", keep_again, kept_again);
    expect_lease_columns(b, "run-k", lease2, 12);
    EXPECT_EQ(lease_entries_of(b, "run-k"), 2u);

    TakeoverStep with_lease = {};
    with_lease.expected_lease = lease2;
    step_takeover(b, "takeover that ends the kept lease", "run-k", with_lease);
    expect_lease_columns(b, "run-k", std::nullopt, std::nullopt);
}

inline void script_ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased(Both& b) {
    const auto run = kept_lease_run("run-k");
    step_publish(b, "first publication, no lease", run.start);
    Step acquire;
    acquire.next_lease = run.lease_second;
    step_publish(b, "increment, lease acquired", run.second, acquire);
    ProgramTransitionPublication previous = run.second;
    for (std::uint64_t n = 1; n <= 10; ++n) {
        const auto keep = keep_pub(previous, 30 + static_cast<std::int64_t>(n), n);
        Step       kept;
        kept.expected_lease = run.lease_second;
        kept.next_lease     = run.lease_second;
        step_publish(b, "command increment " + std::to_string(n) + ", lease kept", keep, kept);
        expect_lease_columns(b, "run-k", run.lease_second, 2);
        previous = keep;
    }
    EXPECT_EQ(lease_entries_of(b, "run-k"), 1u);
    Step release;
    release.expected_lease = run.lease_second;
    step_publish(b, "increment, lease released", next_pub(previous, 300), release);
    expect_lease_columns(b, "run-k", std::nullopt, std::nullopt);
    EXPECT_EQ(lease_entries_of(b, "run-k"), 1u);
}

struct DifferentialScript {
    const char* name;
    bool        needs_simulated_clock;
    void      (*run)(std::uint64_t k);
};
inline std::vector<DifferentialScript> differential_scripts() {
    return {
        {"ARunWithoutALineageThroughItsWholeLife", false, [](std::uint64_t k) { Both b(k); script_ARunWithoutALineageThroughItsWholeLife(b); }},
        {"ACommandSetsTheLatestCommandAndLaterIncrementsCarryItForward", false, [](std::uint64_t k) { Both b(k); script_ACommandSetsTheLatestCommandAndLaterIncrementsCarryItForward(b); }},
        {"ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover", true, [](std::uint64_t k) { Both b(k); script_ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover(b); }},
        {"AWriterBelowTheStoredFenceIsStaleAndNothingIsWritten", true, [](std::uint64_t k) { Both b(k); script_AWriterBelowTheStoredFenceIsStaleAndNothingIsWritten(b); }},
        {"ALineageRunATakeoverAndTheIncrementsAfterIt", false, [](std::uint64_t k) { Both b(k); script_ALineageRunATakeoverAndTheIncrementsAfterIt(b); }},
        {"ChildRelationsThroughPublicationsAndStandaloneWrites", false, [](std::uint64_t k) { Both b(k); script_ChildRelationsThroughPublicationsAndStandaloneWrites(b); }},
        {"ShapesTheStoreCannotBeGivenReadBackAsWritten", false, [](std::uint64_t k) { Both b(k); script_ShapesTheStoreCannotBeGivenReadBackAsWritten(b); }},
        {"ASynthesisRecordAndASafePointCapsuleAreReadBackAsWritten", false, &script_ASynthesisRecordAndASafePointCapsuleAreReadBackAsWritten},
        {"ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover", true, [](std::uint64_t k) { Both b(k); script_ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover(b); }},
        {"ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased", true, [](std::uint64_t k) { Both b(k); script_ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased(b); }},
    };
}
}  // namespace
}  // namespace neograph::program::detail::memory_v3

#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

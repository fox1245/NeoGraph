// The reads of the v3 in-memory store (memory_v3_reads.h) against today's in-memory store.
//
// A scripted sequence of publications, takeovers and relation writes is applied to InMemoryProgramTransitionStore and,
// through the validator on the v3 reads and the 7b writer, to a v3 layout. After every step every read is compared:
// the validator's reads against an adapter over the store's public loads, and the public reads against the store's own.
// Each step declares the result it must have, so a shape the store refused is not counted as covered.
//
// The shapes the store's validator cannot accept without host-only evidence (a graph safe point) or without the
// builders of the store's own tests (a generation successor, a fork, a recorded replay, a synthesis record) are written
// to the layout alone, and their reads are compared with the typed values that were written.

#include "fixtures/memory_v3_reads_fixtures.h"

#include "fixtures/memory_store_shadow.h"
#include "fixtures/record_v3_cases.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "runtime_clock.h"
#include "transition_validator.h"
#include "../src/core/canonical_json.h"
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

namespace neograph::program::detail::memory_v3 {
namespace {

TEST(MemoryV3ReadsRetry, AnExactRetryIsAlreadyPresent) {
    Both b(2);
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(start, 20);
    step_publish(b, "first publication", start);
    step_publish(b, "increment", second);
    step_publish(b, "exact retry of the increment", second, retry_of(start, kAlready));
    // The head is the increment now, so the first publication is superseded, not present.
    Step first_retry = expecting(kConflict);
    first_retry.expected_head = std::string();
    step_publish(b, "exact retry of the superseded first publication", start, first_retry);
}

TEST(MemoryV3ReadsRetry, TheSameJournalIdWithOtherBytesIsConflict) {
    Both b(2);
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(start, 20);
    step_publish(b, "first publication", start);
    step_publish(b, "increment", second);
    const auto other = with_run_data(second, [](ProgramRunRecordData& data) { data.updated_at_ms += 1; });
    ASSERT_EQ(other.journal_record.id, second.journal_record.id);
    ASSERT_NE(other.serialize_canonical(), second.serialize_canonical());
    step_publish(b, "the increment's journal record with another run record", other, retry_of(start, kConflict));
}

TEST(MemoryV3ReadsRetry, AByteMatchWhoseLeaseOutcomeDiffersIsConflict) {
    ScopedSimulatedClock clock;
    Both b(1);
    // A held lease and a retry of the publication that took it, naming another lease.
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto lease1 = lease_for(start, digest('6'));
    const auto lease2 = lease_for(start, digest('7'));
    Step acquire;
    acquire.next_lease = lease1;
    step_publish(b, "first publication, lease acquired", start, acquire);
    Step other_lease;
    other_lease.next_lease    = lease2;
    other_lease.expected_head = std::string();
    other_lease.expect        = kConflict;
    step_publish(b, "exact retry that names another lease", start, other_lease);
    Step same_lease = acquire;
    same_lease.expected_head = std::string();
    same_lease.expect        = kAlready;
    step_publish(b, "exact retry that names the held lease", start, same_lease);

    // A publication that keeps its lease, and a retry of it that asks for the release: the bytes match, the lease is
    // still held.
    const auto run2 = kept_lease_run("run-2");
    step_publish(b, "first publication of a run that keeps a lease", run2.start);
    Step take;
    take.next_lease = run2.lease_second;
    step_publish(b, "increment, lease acquired", run2.second, take);
    Step keep;
    keep.expected_lease = run2.lease_second;
    keep.next_lease     = run2.lease_second;
    step_publish(b, "command increment, lease kept", run2.kept_from_second, keep);
    Step release = retry_of(run2.second, kConflict);
    release.expected_lease = run2.lease_second;
    step_publish(b, "exact retry of the kept publication asking for the release", run2.kept_from_second, release);
    Step keep_again = retry_of(run2.second, kAlready);
    keep_again.expected_lease = run2.lease_second;
    keep_again.next_lease     = run2.lease_second;
    step_publish(b, "exact retry of the kept publication", run2.kept_from_second, keep_again);
}

TEST(MemoryV3ReadsRetry, ARetryAfterATakeoverIsNotAlreadyPresent) {
    Both b(2);
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(start, 20);
    step_publish(b, "first publication", start);
    step_publish(b, "increment", second);
    step_takeover(b, "takeover", "run-1");
    step_publish(b, "exact retry of the increment after the takeover", second, retry_of(start, kStale));

    MemoryV3Reader reader(b.v3);
    const auto     taken = reader.latest(kOwner, "run-1");
    ASSERT_TRUE(taken.has_value());
    const auto at_takeover = reader.current_run(kOwner, "run-1", taken->id, true);
    ASSERT_TRUE(at_takeover.has_value());
    EXPECT_TRUE(at_takeover->last_publication_bytes.empty()) << "a takeover's head segment holds no publication";
    const auto at_old = reader.current_run(kOwner, "run-1", second.journal_record.id, true);
    ASSERT_TRUE(at_old.has_value());
    EXPECT_TRUE(at_old->last_publication_bytes.empty()) << "the increment is not the head any more";
}

TEST(MemoryV3ReadsRetry, ARetryOfASupersededPublicationIsConflictAndThePublicationBytesAreForTheHeadOnly) {
    Both b(2);
    const auto start  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(start, 20);
    const auto third  = next_pub(second, 30);
    step_publish(b, "first publication", start);
    step_publish(b, "second publication", second);
    step_publish(b, "third publication", third);
    step_publish(b, "exact retry of the second publication, which the third supersedes", second, retry_of(start, kConflict));

    MemoryV3Reader reader(b.v3);
    const auto     at_head = reader.current_run(kOwner, "run-1", third.journal_record.id, true);
    ASSERT_TRUE(at_head.has_value());
    EXPECT_TRUE(at_head->last_publication_bytes == third.serialize_canonical());
    const auto at_second = reader.current_run(kOwner, "run-1", second.journal_record.id, true);
    ASSERT_TRUE(at_second.has_value());
    EXPECT_TRUE(at_second->last_publication_bytes.empty()) << "bytes for a journal id that is not the head";
    EXPECT_FALSE(reader.current_run(kOwner, "no-such-run", third.journal_record.id, true).has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// The differential test, for each restart frame size.
// ---------------------------------------------------------------------------------------------------------------------

class MemoryV3ReadsDifferential : public ::testing::TestWithParam<std::uint64_t> {};
INSTANTIATE_TEST_SUITE_P(FrameSizes, MemoryV3ReadsDifferential, ::testing::Values(1u, 2u, 8u),
                         [](const ::testing::TestParamInfo<std::uint64_t>& info) { return "K" + std::to_string(info.param); });

// A run without a lineage: first, increment, a wrong head, an exact retry, an effect that interrupts it, a takeover, and a
// retry from before the takeover; a second run that is taken over while it runs and goes on at the new fence.
TEST_P(MemoryV3ReadsDifferential, ARunWithoutALineageThroughItsWholeLife) {
    Both b(GetParam());
    script_ARunWithoutALineageThroughItsWholeLife(b);
}

TEST_P(MemoryV3ReadsDifferential, ACommandSetsTheLatestCommandAndLaterIncrementsCarryItForward) {
    Both b(GetParam());
    script_ACommandSetsTheLatestCommandAndLaterIncrementsCarryItForward(b);
}

TEST_P(MemoryV3ReadsDifferential, ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover) {
    ScopedSimulatedClock clock;
    Both b(GetParam());
    script_ALeaseIsAcquiredReplacedReleasedAndEndedByATakeover(b);
}

// The fence is compared before the validator and before a takeover's lease: a writer below the stored fence is Stale and
// writes nothing; a fence above it, and an equal fence with a moved head, are Conflicts.
TEST_P(MemoryV3ReadsDifferential, AWriterBelowTheStoredFenceIsStaleAndNothingIsWritten) {
    ScopedSimulatedClock clock;
    Both b(GetParam());
    script_AWriterBelowTheStoredFenceIsStaleAndNothingIsWritten(b);
}

TEST_P(MemoryV3ReadsDifferential, ALineageRunATakeoverAndTheIncrementsAfterIt) {
    Both b(GetParam());
    script_ALineageRunATakeoverAndTheIncrementsAfterIt(b);
}

TEST_P(MemoryV3ReadsDifferential, ChildRelationsThroughPublicationsAndStandaloneWrites) {
    Both b(GetParam());
    script_ChildRelationsThroughPublicationsAndStandaloneWrites(b);
}

// The shapes the store cannot be given are written to the layout alone and read back as they went in.
TEST_P(MemoryV3ReadsDifferential, ShapesTheStoreCannotBeGivenReadBackAsWritten) {
    Both b(GetParam());
    script_ShapesTheStoreCannotBeGivenReadBackAsWritten(b);
}

TEST_P(MemoryV3ReadsDifferential, ASynthesisRecordAndASafePointCapsuleAreReadBackAsWritten) {
    script_ASynthesisRecordAndASafePointCapsuleAreReadBackAsWritten(GetParam());
}

// ---------------------------------------------------------------------------------------------------------------------
// A lease that a publication keeps: the entry is written once, by the segment that took it, and the ref's lease columns keep
// naming that segment.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3ReadsLease, ALeaseKeptByACommandIncrementIsNotWrittenAgain) {
    ScopedSimulatedClock clock;
    Both b(1);
    const auto run = kept_lease_run("run-l");
    step_publish(b, "first publication, no lease", run.start);
    Step acquire;
    acquire.next_lease = run.lease_second;
    step_publish(b, "increment, lease acquired", run.second, acquire);
    Step keep;
    keep.expected_lease = run.lease_second;
    keep.next_lease     = run.lease_second;
    step_publish(b, "command increment, lease kept", run.kept_from_second, keep);
    MemoryV3Reader reader(b.v3);
    const auto     held = reader.execution_lease(kOwner, "run-l");
    ASSERT_TRUE(held.has_value());
    EXPECT_TRUE(held->id() == run.lease_second.id());
    const auto ref = b.v3.layout().run_ref(*b.v3.layout().find_run(*b.v3.layout().find_owner(kOwner), "run-l"));
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(ref->lease_segment_sequence, std::optional<std::uint64_t>(2)) << "the lease columns name the segment that took the lease";
    EXPECT_EQ(ref->sequence, 3u);
    TakeoverStep with_lease = {};
    with_lease.expected_lease = run.lease_second;
    step_takeover(b, "takeover that ends the kept lease", "run-l", with_lease);
}

// Reals built in memory as doubles inside the payload of an event and the arguments of a command, written through the
// store and read back through its public reads: the stored state is the one the canonical text spells, and no read of the
// run is refused.
TEST(MemoryV3ReadsJson, RealsBuiltInMemoryAreWrittenByTheStoreAndReadBack) {
    Both       b(2);
    const auto start = first_pub("run-1", solo_budget(), 10);
    step_publish(b, "first publication", start);
    neograph::json payload = neograph::json::object();
    neograph::json listed  = neograph::json::array();
    for (const double value : {1.0, 2.0, -0.0, 0.0, 5e20, 1e21, 1.5}) {
        payload[std::to_string(payload.size())] = value;
        listed.push_back(neograph::json(value));
    }
    payload["listed"] = listed;
    auto second = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Emit, ProgramEmitEvent{"probe-op", payload}, 20, 1)};
    step_publish(b, "an event whose payload holds reals built in memory", second);
    MemoryV3Reader reader(b.v3);
    const auto     events = reader.events(kOwner, "run-1", 0);
    ASSERT_EQ(events.size(), 2u);
    const auto& emitted = std::get<ProgramEmitEvent>(events.at(1).payload);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(emitted.value), neograph::detail::canonical_json_bytes(payload));
    // The integral ones come back as integers, the others as reals.
    EXPECT_FALSE(emitted.value["listed"][0].is_number_float());
    EXPECT_TRUE(emitted.value["listed"][6].is_number_float());
    // The run reads whole, from its head and from its history.
    EXPECT_TRUE(reader.current_run(kOwner, "run-1", "", false).has_value());
    EXPECT_NO_THROW((void)reader.run(kOwner, "run-1"));
    EXPECT_NO_THROW((void)reader.latest(kOwner, "run-1"));
}

// A lease taken by the first publication, kept through a frame boundary, replaced, kept again, and ended by a takeover.
TEST_P(MemoryV3ReadsDifferential, ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover) {
    ScopedSimulatedClock clock;
    Both b(GetParam());
    script_ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover(b);
}

// A lease taken later, kept through a frame boundary, and released.
TEST_P(MemoryV3ReadsDifferential, ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased) {
    ScopedSimulatedClock clock;
    Both b(GetParam());
    script_ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased(b);
}

// ---------------------------------------------------------------------------------------------------------------------
// Histories that contradict themselves, and a run that names a lineage the layout does not hold.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3ReadsHistory, AnEventWrittenTwiceIsFoundByTheChainOfEventCountsAndNotByAConcatenation) {
    Both b(1);
    const auto start = first_pub("run-1", solo_budget(), 10);
    v3_write_unchecked(b, start);
    auto second   = with_run_data(next_pub(start, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    second.events = {make_event("run-1", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20, 1)};
    v3_write_unchecked(b, second);
    MemoryV3Reader reader(b.v3);
    EXPECT_EQ(reader.events(kOwner, "run-1", 0).size(), 2u);

    // The event of the second publication carried again by the third, outside the frame's window (K = 1).
    auto again   = next_pub(second, 30);
    again.events = second.events;
    bool written = true;
    try {
        v3_write_unchecked(b, again);
    } catch (const record_v3::RecordV3Error&) {
        written = false;  // the writer refused it: nothing to read
    }
    if (!written) GTEST_SKIP() << "the writer refused the second copy";
    // A plain concatenation of the replayed publications holds the event twice.
    std::size_t copies = 0;
    for (const auto& segment : b.v3.codec().replay_run_stream(b.v3.layout(), *b.v3.layout().find_run(*b.v3.layout().find_owner(kOwner), "run-1"))) {
        if (segment.publication) copies += segment.publication->events.size();
    }
    EXPECT_EQ(copies, 3u);
    // The read refuses it: the third segment's count does not follow the second's.
    try {
        (void)reader.events(kOwner, "run-1", 0);
        ADD_FAILURE() << "the duplicate was not detected";
    } catch (const HistoryCorrupt& error) {
        EXPECT_EQ(error.reason(), HistoryReason::EventSequence);
    }
    // A read of the tail alone stops at the head, whose count is already at the bound: it cannot see the duplicate.
    EXPECT_TRUE(reader.events(kOwner, "run-1", 2).empty());
}

TEST(MemoryV3ReadsLineage, ARunNamingALineageTheLayoutHasNoRefForIsCorrupt) {
    Both b(2);
    const auto start = first_pub("run-1", solo_budget(), 10);
    v3_write_unchecked(b, start);
    {
        MemoryV3Layout& layout = b.v3.layout();
        const auto      owner  = *layout.find_owner(kOwner);
        const auto      run    = *layout.find_run(owner, "run-1");
        Stage           stage  = layout.begin_stage();
        const auto      ghost  = stage.lineage_ordinal(owner, "ghost-lineage");
        stage.set_run_lineage(run, ghost);
        commit_stage(stage);
    }
    MemoryV3Reader reader(b.v3);
    try {
        (void)reader.run_lineage(kOwner, "run-1");
        ADD_FAILURE() << "the missing lineage was not refused";
    } catch (const StoredSegmentCorrupt& error) {
        EXPECT_EQ(error.reason(), CorruptReason::NoTableRow);
    }
    MemoryV3Reads reads(b.v3, kOwner);
    try {
        (void)reads.run_lineage_id("run-1");
        ADD_FAILURE() << "the missing lineage was not refused";
    } catch (const StoredSegmentCorrupt& error) {
        EXPECT_EQ(error.reason(), CorruptReason::NoTableRow);
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// The shadow write of the memory store: it stages the v3 layout beside its own typed layout and commits both together.
// The tests drive InMemoryProgramTransitionStore itself and read the layout it keeps through the test access.
// ---------------------------------------------------------------------------------------------------------------------

using Point = ProgramTransitionFaultPoint;

// A store with the check of these tests installed. The check is told about every write the store handles, whatever its
// answer; it records the write and the differences between the layouts that it finds after it.
struct Shadowed {
    Shadowed() {
        InMemoryStoreShadowAccess::install(
            store, [this](const InMemoryProgramTransitionStore& observed, const MemoryV3Storage& storage, const ShadowWrite& write) {
                writes.push_back(write);
                const auto differences = test_support::compare_after_write(observed, storage, write);
                found.insert(found.end(), differences.begin(), differences.end());
            });
    }
    Shadowed(const Shadowed&)            = delete;
    Shadowed& operator=(const Shadowed&) = delete;

    InMemoryProgramTransitionStore store{
        InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true})};
    std::vector<ShadowWrite>       writes;  // every write the check was told about
    test_support::Differences      found;   // every difference it found

    [[nodiscard]] const MemoryV3Storage& storage() const { return InMemoryStoreShadowAccess::storage(store); }
    [[nodiscard]] std::string            layout() const { return storage().layout().describe(); }
};

std::string head_id_of(Shadowed& s, const std::string& run_id) {
    const auto latest = s.store.latest_sync(kOwner, run_id);
    return latest ? latest->id : std::string();
}

ProgramTransitionPublishResult publish_result(Shadowed& s, const ProgramTransitionPublication& pub,
                                              const ProgramExecutionLease* expected_lease = nullptr,
                                              const ProgramExecutionLease* next_lease = nullptr,
                                              std::optional<std::string> expected_head = std::nullopt,
                                              std::optional<std::uint64_t> fence = std::nullopt) {
    return s.store.compare_publish_execution_sync(
        kOwner, expected_head ? *expected_head : head_id_of(s, pub.run_record.run_id()),
        fence ? *fence : pub.run_record.continuation().fence, pub,
        expected_lease ? std::optional<ProgramExecutionLease>(*expected_lease) : std::nullopt,
        next_lease ? std::optional<ProgramExecutionLease>(*next_lease) : std::nullopt);
}
bool publish(Shadowed& s, const ProgramTransitionPublication& pub, const ProgramExecutionLease* expected_lease = nullptr,
             const ProgramExecutionLease* next_lease = nullptr) {
    return publish_result(s, pub, expected_lease, next_lease) == ProgramTransitionPublishResult::Published;
}
bool take_over(Shadowed& s, const std::string& run_id, const ProgramExecutionLease* lease = nullptr) {
    const auto run    = s.store.load_sync(kOwner, run_id);
    const auto latest = s.store.latest_sync(kOwner, run_id);
    if (!run || !latest) return false;
    const std::uint64_t fence = run->continuation().fence;
    const auto          result = lease ? s.store.compare_publish_takeover_execution_sync(kOwner, run_id, latest->id, fence, *lease)
                                       : s.store.compare_publish_takeover_sync(kOwner, run_id, latest->id, fence);
    return result == ProgramTransitionPublishResult::Published;
}
bool relation_insert(Shadowed& s, const std::string& parent, const ProgramChildRecord& child) {
    return s.store.insert_child_relation_sync(kOwner, parent, 1, child).status == ProgramChildRelationStatus::Applied;
}
bool relation_update(Shadowed& s, const std::string& parent, const ProgramChildRecord& child) {
    return s.store.update_child_relation_sync(kOwner, parent, 1, std::nullopt, child).status == ProgramChildRelationStatus::Applied;
}

// A write brought to the point before it: what it does, and what to read around it.
struct Prepared {
    std::function<bool()>        write;  // true when the write has its success answer
    test_support::ShadowSubjects subjects;
};
test_support::ShadowSubjects subjects_of_runs(std::initializer_list<const char*> runs, std::initializer_list<std::string> lineages = {},
                                              std::initializer_list<const char*> children = {}) {
    test_support::ShadowSubjects subjects;
    subjects.owner = kOwner;
    for (const char* run : runs) subjects.runs.insert(run);
    for (const std::string& lineage : lineages) subjects.lineages.insert(lineage);
    for (const char* child : children) subjects.children.insert(child);
    subjects.unknown_ids = false;
    return subjects;
}

Prepared shape_increment(Shadowed& s) {
    const auto first  = first_pub("run-1", solo_budget(), 10);
    EXPECT_TRUE(publish(s, first));
    const auto second = next_pub(first, 20);
    return Prepared{[&s, second] { return publish(s, second); }, subjects_of_runs({"run-1"})};
}
Prepared shape_first_with_lineage(Shadowed& s) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    return Prepared{[&s, first] { return publish(s, first); },
                    subjects_of_runs({"lin-1"}, {first.run_lineage->lineage_id()})};
}
Prepared shape_increment_with_lineage(Shadowed& s) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    EXPECT_TRUE(publish(s, first));
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    return Prepared{[&s, second] { return publish(s, second); },
                    subjects_of_runs({"lin-1"}, {first.run_lineage->lineage_id()})};
}
ProgramTransitionPublication spawned_child(const std::string& id) {
    auto first = first_pub(id, child_grant(), 20, "par-1", 1);
    first.child_relations        = ProgramChildRelationPart{};
    first.child_relations->spawn = ProgramChildRelationSpawn{
        "par-1", 1, child_record(id, child_grant(), "par-1", 1, ProgramChildState::Dispatched)};
    return first;
}
Prepared shape_spawn(Shadowed& s) {
    EXPECT_TRUE(publish(s, first_pub("par-1", parent_budget(), 10)));
    const auto child = spawned_child("child-c");
    return Prepared{[&s, child] { return publish(s, child); }, subjects_of_runs({"par-1", "child-c"}, {}, {"child-c"})};
}
Prepared shape_completion(Shadowed& s) {
    EXPECT_TRUE(publish(s, first_pub("par-1", parent_budget(), 10)));
    const auto child = spawned_child("child-c");
    EXPECT_TRUE(publish(s, child));
    auto done      = terminal_pub(child, 40);
    auto completed = child_record("child-c", child_grant(), "par-1", 1, ProgramChildState::Dispatched);
    completed.state           = ProgramChildState::Completed;
    completed.terminal_result = done.run_record.terminal_result();
    done.child_relations      = ProgramChildRelationPart{};
    done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, completed};
    return Prepared{[&s, done] { return publish(s, done); }, subjects_of_runs({"par-1", "child-c"}, {}, {"child-c"})};
}
Prepared shape_takeover(Shadowed& s) {
    EXPECT_TRUE(publish(s, first_pub("run-1", solo_budget(), 10)));
    return Prepared{[&s] { return take_over(s, "run-1"); }, subjects_of_runs({"run-1"})};
}
Prepared shape_takeover_with_lineage(Shadowed& s) {
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    EXPECT_TRUE(publish(s, first));
    return Prepared{[&s] { return take_over(s, "lin-1"); }, subjects_of_runs({"lin-1"}, {first.run_lineage->lineage_id()})};
}
Prepared shape_relation_insert(Shadowed& s) {
    EXPECT_TRUE(publish(s, first_pub("par-1", parent_budget(), 10)));
    const auto child = child_record("x1", leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    return Prepared{[&s, child] { return relation_insert(s, "par-1", child); }, subjects_of_runs({"par-1"}, {}, {"x1"})};
}
Prepared shape_relation_update(Shadowed& s) {
    EXPECT_TRUE(publish(s, first_pub("par-1", parent_budget(), 10)));
    auto child = child_record("x1", leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
    EXPECT_TRUE(relation_insert(s, "par-1", child));
    child.state = ProgramChildState::Dispatched;
    return Prepared{[&s, child] { return relation_update(s, "par-1", child); }, subjects_of_runs({"par-1"}, {}, {"x1"})};
}

// The points a write of each kind reaches. A publication reaches every point of the typed layout; a takeover and a
// standalone relation write reach only BeforeCommit among them.
std::vector<Point> publication_points(bool lineage, bool relation) {
    std::vector<Point> points{Point::AfterValidate,      Point::AfterEncode,          Point::AfterRunSegment,     Point::AfterIndexRows,
                              Point::AfterRunRefMove,    Point::AfterRunSnapshot,     Point::AfterJournalSnapshot, Point::AfterEventSnapshot,
                              Point::AfterEffectSnapshot, Point::AfterContextSnapshot, Point::AfterHookSnapshot,   Point::AfterLineageSnapshot,
                              Point::AfterRelationSnapshot, Point::BeforeCommit};
    if (lineage) {
        points.push_back(Point::AfterLineageSegment);
        points.push_back(Point::AfterLineageRefMove);
    }
    if (relation) {
        points.push_back(Point::AfterRelationSegment);
        points.push_back(Point::AfterRelationRefMove);
    }
    return points;
}
std::vector<Point> takeover_points(bool lineage) {
    std::vector<Point> points{Point::AfterValidate, Point::AfterEncode, Point::AfterRunSegment, Point::AfterIndexRows,
                              Point::AfterRunRefMove, Point::BeforeCommit};
    if (lineage) {
        points.push_back(Point::AfterLineageSegment);
        points.push_back(Point::AfterLineageRefMove);
    }
    return points;
}
std::vector<Point> relation_points() {
    return {Point::AfterValidate, Point::AfterEncode, Point::AfterRelationSegment, Point::AfterIndexRows,
            Point::AfterRelationRefMove, Point::BeforeCommit};
}

// For each point: a store brought to the point before the write throws at the armed point, and both layouts are as they
// were (the typed reads, and the v3 layout's ordinal tables, refs, streams and index rows as one text), the check found
// nothing, and the next identical write has its success answer: Published (or Applied), never AlreadyPresent.
void expect_a_throw_changes_nothing(const char* shape, const std::function<Prepared(Shadowed&)>& prepare,
                                    const std::vector<Point>& points) {
    for (const Point point : points) {
        SCOPED_TRACE(std::string(shape) + " armed at point " + std::to_string(static_cast<int>(point)));
        Shadowed       s;
        Prepared       p = prepare(s);
        const std::string typed_before  = test_support::fingerprint(s.store, p.subjects);
        const std::string layout_before = s.layout();
        const std::size_t writes_before = s.writes.size();
        s.store.fail_next_publication_for_testing(point);
        try {
            (void)p.write();
            ADD_FAILURE() << "the armed point was not reached";
        } catch (const ProgramTransitionInjectedFault& fault) {
            EXPECT_EQ(static_cast<int>(fault.point()), static_cast<int>(point)) << "another point fired";
        }
        EXPECT_TRUE(test_support::fingerprint(s.store, p.subjects) == typed_before) << "the typed layout changed";
        EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
        ASSERT_GT(s.writes.size(), writes_before) << "the check was not told about the write that threw";
        EXPECT_TRUE(s.writes.back().threw);
        EXPECT_TRUE(p.write()) << "the next identical write did not have its success answer";
        EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
    }
}

TEST(MemoryStoreShadowThrow, AnIncrementLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("increment", shape_increment, publication_points(false, false));
}
TEST(MemoryStoreShadowThrow, AFirstPublicationWithALineageLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("first publication with a lineage", shape_first_with_lineage, publication_points(true, false));
}
TEST(MemoryStoreShadowThrow, AnIncrementWithALineageLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("increment with a lineage", shape_increment_with_lineage, publication_points(true, false));
}
TEST(MemoryStoreShadowThrow, ASpawnLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("spawn", shape_spawn, publication_points(false, true));
}
TEST(MemoryStoreShadowThrow, ACompletionLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("completion", shape_completion, publication_points(false, true));
}
TEST(MemoryStoreShadowThrow, ATakeoverLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("takeover", shape_takeover, takeover_points(false));
}
TEST(MemoryStoreShadowThrow, ATakeoverOfALineageRunLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("takeover with a lineage", shape_takeover_with_lineage, takeover_points(true));
}
TEST(MemoryStoreShadowThrow, AStandaloneRelationInsertLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("relation insert", shape_relation_insert, relation_points());
}
TEST(MemoryStoreShadowThrow, AStandaloneRelationUpdateLeavesBothLayoutsAsTheyWereAtEveryPoint) {
    expect_a_throw_changes_nothing("relation update", shape_relation_update, relation_points());
}

// A point a write does not reach stays armed for the first write that does.
TEST(MemoryStoreShadowThrow, APointTheWriteDoesNotReachStaysArmed) {
    Shadowed s;
    auto first = first_pub("lin-1", solo_budget(), 10);
    attach_initial_lineage(first);
    ASSERT_TRUE(publish(s, first));
    s.store.fail_next_publication_for_testing(Point::AfterLineageSegment);
    EXPECT_TRUE(publish(s, first_pub("run-2", solo_budget(), 10))) << "a run without a lineage has no lineage segment to fail";
    auto second = next_pub(first, 20);
    attach_same_generation_lineage(second, *first.run_lineage);
    try {
        (void)publish(s, second);
        ADD_FAILURE() << "the point stayed armed, and a write with a lineage segment did not reach it";
    } catch (const ProgramTransitionInjectedFault& fault) {
        EXPECT_EQ(static_cast<int>(fault.point()), static_cast<int>(Point::AfterLineageSegment));
    }
    EXPECT_TRUE(publish(s, second));
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}

// A write that is repeated, refused or superseded changes neither layout and consumes no armed fault, and the check is told
// about each.
TEST(MemoryStoreShadowThrow, ARepeatedAConflictingAndAStaleWriteChangeNeitherLayoutAndConsumeNoFault) {
    Shadowed s;
    const auto first  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(first, 20);
    ASSERT_TRUE(publish(s, first));
    ASSERT_TRUE(publish(s, second));
    const auto subjects = subjects_of_runs({"run-1"});
    const auto expect_unchanged = [&](const char* what, ProgramTransitionPublishResult expected,
                                      const std::function<ProgramTransitionPublishResult()>& write) {
        SCOPED_TRACE(what);
        const std::string typed_before  = test_support::fingerprint(s.store, subjects);
        const std::string layout_before = s.layout();
        const std::size_t writes_before = s.writes.size();
        EXPECT_EQ(static_cast<int>(write()), static_cast<int>(expected));
        EXPECT_TRUE(test_support::fingerprint(s.store, subjects) == typed_before) << "the typed layout changed";
        EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
        ASSERT_EQ(s.writes.size(), writes_before + 1) << "the check was not told about the write";
        ASSERT_TRUE(s.writes.back().publish_result.has_value());
        EXPECT_EQ(static_cast<int>(*s.writes.back().publish_result), static_cast<int>(expected));
    };
    s.store.fail_next_publication_for_testing(Point::AfterValidate);
    expect_unchanged("an exact retry", ProgramTransitionPublishResult::AlreadyPresent,
                     [&] { return publish_result(s, second, nullptr, nullptr, first.journal_record.id); });
    expect_unchanged("a publication on a head that moved", ProgramTransitionPublishResult::Conflict,
                     [&] { return publish_result(s, next_pub(first, 25), nullptr, nullptr, first.journal_record.id); });
    // Neither consumed the armed point: a takeover reaches it.
    EXPECT_THROW((void)take_over(s, "run-1"), ProgramTransitionInjectedFault);
    ASSERT_TRUE(take_over(s, "run-1"));

    // Superseded by the takeover: a lower fence is Stale, for a publication and for a takeover.
    s.store.fail_next_publication_for_testing(Point::AfterValidate);
    expect_unchanged("a publication of the superseded attempt", ProgramTransitionPublishResult::Stale,
                     [&] { return publish_result(s, next_pub(second, 30)); });
    expect_unchanged("a takeover of the superseded attempt", ProgramTransitionPublishResult::Stale, [&] {
        return s.store.compare_publish_takeover_sync(kOwner, "run-1", head_id_of(s, "run-1"), 1);
    });
    EXPECT_THROW((void)take_over(s, "run-1"), ProgramTransitionInjectedFault);
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}

// A mis-staged v3 write turns the check red: the typed layout is authoritative and answers, and the check finds that the
// v3 layout does not read as it does. Each mutation drops one thing from the plan of the write; the same writes without the
// mutation are clean.
TEST(MemoryStoreShadowMutation, AnEffectIdIndexRowSkippedIsFound) {
    const auto first = first_pub("run-1", solo_budget(), 10);
    const auto interrupted = interrupted_effect_pub(first);
    {
        Shadowed control;
        ASSERT_TRUE(publish(control, first));
        ASSERT_TRUE(publish(control, interrupted));
        EXPECT_TRUE(control.found.empty()) << (control.found.empty() ? std::string() : control.found.front());
    }
    Shadowed s;
    ASSERT_TRUE(publish(s, first));
    ASSERT_TRUE(s.found.empty());
    InMemoryStoreShadowAccess::set_plan_hook(s.store, [](WritePlan& plan) {
        ASSERT_EQ(plan.effect_rows.size(), 1u);
        plan.effect_rows.clear();  // one index row skipped
    });
    ASSERT_TRUE(publish(s, interrupted)) << "the typed layout is authoritative: the write has its answer";
    EXPECT_FALSE(s.found.empty()) << "the check did not find the skipped index row";
}
// The value comparison itself: the typed reads of one store against the v3 layout of another store that is one publication
// behind. Nothing throws and no column is looked at; only the values the two sides answer differ, so a comparison that
// reads one side twice finds nothing.
TEST(MemoryStoreShadowMutation, AV3LayoutThatLagsTheTypedOneIsFoundByTheValueComparison) {
    const auto first  = first_pub("run-1", solo_budget(), 10);
    const auto second = next_pub(first, 20);
    Shadowed   ahead;
    Shadowed   behind;
    ASSERT_TRUE(publish(ahead, first));
    ASSERT_TRUE(publish(ahead, second));
    ASSERT_TRUE(publish(behind, first));
    const auto subjects = subjects_of_runs({"run-1"});
    test_support::Differences same_store;
    test_support::compare_public_reads(ahead.store, ahead.storage(), subjects, same_store);
    EXPECT_TRUE(same_store.empty()) << (same_store.empty() ? std::string() : same_store.front());
    test_support::Differences lagging;
    test_support::compare_public_reads(ahead.store, behind.storage(), subjects, lagging);
    EXPECT_FALSE(lagging.empty()) << "the value comparison did not find a v3 layout that is a publication behind";
}

// The layout refuses a stage whose relation segment holds a child that no index row names: the skipped row never reaches the
// check, it surfaces as the typed error and nothing changes.
TEST(MemoryStoreShadowRefusal, AChildIndexRowSkippedIsRefusedByTheLayoutAndChangesNothing) {
    Shadowed s;
    ASSERT_TRUE(publish(s, first_pub("par-1", parent_budget(), 10)));
    const auto        subjects = subjects_of_runs({"par-1", "child-c"}, {}, {"child-c"});
    const std::string typed_before  = test_support::fingerprint(s.store, subjects);
    const std::string layout_before = s.layout();
    InMemoryStoreShadowAccess::set_plan_hook(s.store, [](WritePlan& plan) {
        ASSERT_EQ(plan.child_rows.size(), 1u);
        plan.child_rows.clear();
    });
    try {
        (void)publish(s, spawned_child("child-c"));
        ADD_FAILURE() << "the skipped child row was not refused";
    } catch (const ShadowDisagreement& error) {
        EXPECT_EQ(static_cast<int>(error.failure()), static_cast<int>(ShadowFailure::StageVerdict));
        EXPECT_TRUE(error.verdict().has_value());
    }
    EXPECT_TRUE(test_support::fingerprint(s.store, subjects) == typed_before) << "the typed layout changed";
    EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
}
TEST(MemoryStoreShadowMutation, ALeaseColumnLeftSetIsFound) {
    ScopedSimulatedClock clock;
    Shadowed             s;
    const auto           run = kept_lease_run("run-l");
    ASSERT_TRUE(publish(s, run.start));
    ASSERT_TRUE(publish(s, run.second, nullptr, &run.lease_second));
    ASSERT_TRUE(s.found.empty());
    InMemoryStoreShadowAccess::set_plan_hook(s.store, [](WritePlan& plan) {
        ASSERT_EQ(plan.run_moves.size(), 1u);
        plan.run_moves.front().next.lease_id               = "a-lease-that-was-released";
        plan.run_moves.front().next.lease_segment_sequence = 1;
    });
    // The release: the typed layout deletes the lease, the mis-staged ref keeps naming one.
    ASSERT_TRUE(publish(s, next_pub(run.second, 40), &run.lease_second, nullptr));
    EXPECT_FALSE(s.found.empty()) << "the check did not find the lease columns that were left set";
}

// A v3 refusal after the validator said Proceed is a typed error that changes nothing; it is never swallowed.
TEST(MemoryStoreShadowRefusal, AStageThatTheLayoutRefusesIsATypedErrorAndChangesNothing) {
    Shadowed s;
    const auto first = first_pub("run-1", solo_budget(), 10);
    ASSERT_TRUE(publish(s, first));
    const auto second = next_pub(first, 20);
    const auto subjects = subjects_of_runs({"run-1"});
    const std::string typed_before  = test_support::fingerprint(s.store, subjects);
    const std::string layout_before = s.layout();
    InMemoryStoreShadowAccess::set_plan_hook(s.store, [](WritePlan& plan) { plan.run_moves.clear(); });
    try {
        (void)publish(s, second);
        ADD_FAILURE() << "the layout's refusal was swallowed";
    } catch (const ShadowDisagreement& error) {
        EXPECT_EQ(static_cast<int>(error.failure()), static_cast<int>(ShadowFailure::StageVerdict));
        ASSERT_TRUE(error.verdict().has_value());
        EXPECT_EQ(static_cast<int>(*error.verdict()), static_cast<int>(VerdictKind::AppendRefMismatch));
    }
    EXPECT_TRUE(test_support::fingerprint(s.store, subjects) == typed_before) << "the typed layout changed";
    EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
    ASSERT_FALSE(s.writes.empty());
    EXPECT_TRUE(s.writes.back().threw) << "the check is told that the write threw";
    InMemoryStoreShadowAccess::set_plan_hook(s.store, {});
    EXPECT_TRUE(publish(s, second));
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}
TEST(MemoryStoreShadowRefusal, ACallThatTheStageRejectsIsATypedErrorAndChangesNothing) {
    Shadowed s;
    const auto first = first_pub("run-1", solo_budget(), 10);
    ASSERT_TRUE(publish(s, first));
    const auto second = next_pub(first, 20);
    const std::string layout_before = s.layout();
    InMemoryStoreShadowAccess::set_plan_hook(s.store, [](WritePlan& plan) { plan.segments.push_back(plan.segments.front()); });
    try {
        (void)publish(s, second);
        ADD_FAILURE() << "the stage's rejection was swallowed";
    } catch (const ShadowDisagreement& error) {
        EXPECT_EQ(static_cast<int>(error.failure()), static_cast<int>(ShadowFailure::StageRejected));
    }
    EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
    EXPECT_EQ(head_id_of(s, "run-1"), first.journal_record.id) << "the typed layout moved";
}
TEST(MemoryStoreShadowRefusal, ALayoutThatDisagreesWithTheTypedStateIsAPlanRefusalAndChangesNothing) {
    Shadowed s;
    const auto first = first_pub("run-1", solo_budget(), 10);
    ASSERT_TRUE(publish(s, first));
    {
        // The layout moves on without the typed state: a takeover is written to it alone.
        const auto run     = *s.store.load_sync(kOwner, "run-1");
        const auto journal = *s.store.latest_sync(kOwner, "run-1");
        auto       taken   = transition::prepare_takeover(kOwner, "run-1", journal.id, run.continuation().fence, run, journal);
        ASSERT_TRUE(taken.has_value());
        MemoryV3Storage& storage = InMemoryStoreShadowAccess::mutable_storage(s.store);
        const TakeoverWrite write{kOwner, journal.id, run.continuation().fence, *taken, nullptr};
        Stage              stage = storage.codec().write_takeover(storage.layout(), write);
        commit_stage(stage);
    }
    const auto        subjects = subjects_of_runs({"run-1"});
    const std::string typed_before  = test_support::fingerprint(s.store, subjects);
    const std::string layout_before = s.layout();
    try {
        (void)publish(s, next_pub(first, 20));
        ADD_FAILURE() << "the disagreement was swallowed";
    } catch (const ShadowDisagreement& error) {
        EXPECT_EQ(static_cast<int>(error.failure()), static_cast<int>(ShadowFailure::PlanRefused));
        EXPECT_TRUE(error.refusal().has_value());
    }
    EXPECT_TRUE(test_support::fingerprint(s.store, subjects) == typed_before) << "the typed layout changed";
    EXPECT_TRUE(s.layout() == layout_before) << "the v3 layout changed";
}

// The lease columns of the ref equal the typed lease after every step: acquired, kept, replaced, released, and ended by a
// takeover. A kept lease is not written again, so its columns keep naming the segment that took it.
void expect_lease_columns(Shadowed& s, const std::string& run_id, const std::optional<ProgramExecutionLease>& lease,
                          std::optional<std::uint64_t> segment) {
    const auto& layout  = s.storage().layout();
    const auto  owner   = layout.find_owner(kOwner);
    ASSERT_TRUE(owner.has_value()) << "the layout has no owner row";
    const auto  run     = layout.find_run(*owner, run_id);
    ASSERT_TRUE(run.has_value()) << "the layout has no run row";
    const auto  ref     = layout.run_ref(*run);
    ASSERT_TRUE(ref.has_value());
    const auto typed = s.store.load_execution_lease_sync(kOwner, run_id);
    EXPECT_EQ(typed.has_value(), lease.has_value()) << "the typed lease";
    EXPECT_EQ(ref->lease_id, lease ? std::optional<std::string>(lease->id()) : std::nullopt) << "the ref's lease id";
    EXPECT_EQ(ref->lease_id, typed ? std::optional<std::string>(typed->id()) : std::nullopt) << "the ref's lease id against the typed lease";
    EXPECT_EQ(ref->lease_segment_sequence, segment) << "the segment the lease columns name";
}

TEST(MemoryStoreShadowLease, ALeaseTakenByTheFirstPublicationIsKeptReplacedAndEndedByATakeover) {
    ScopedSimulatedClock clock;
    Shadowed             s;
    auto start = with_run_data(first_pub("run-k", solo_budget(), 10), [](ProgramRunRecordData& data) {
        data.recorded_binding_set_fingerprint = digest('4');
    });
    const auto lease1 = lease_for(start, digest('6'));
    ASSERT_TRUE(publish(s, start, nullptr, &lease1));
    expect_lease_columns(s, "run-k", lease1, 1);
    ProgramTransitionPublication previous = start;
    for (std::uint64_t n = 1; n <= 10; ++n) {
        const auto keep = keep_pub(previous, 20 + static_cast<std::int64_t>(n), n);
        ASSERT_TRUE(publish(s, keep, &lease1, &lease1)) << "command increment " << n;
        expect_lease_columns(s, "run-k", lease1, 1);
        previous = keep;
    }
    auto replaced = with_run_data(next_pub(previous, 200), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
    replaced.events = {make_event("run-k", 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 200, 1)};
    const auto lease2 = lease_for(replaced, digest('7'));
    ASSERT_TRUE(publish(s, replaced, &lease1, &lease2));
    expect_lease_columns(s, "run-k", lease2, 12);
    const auto keep_again = keep_pub(replaced, 210, 11);
    ASSERT_TRUE(publish(s, keep_again, &lease2, &lease2));
    expect_lease_columns(s, "run-k", lease2, 12);
    ASSERT_TRUE(take_over(s, "run-k", &lease2));
    expect_lease_columns(s, "run-k", std::nullopt, std::nullopt);
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}
TEST(MemoryStoreShadowLease, ALeaseTakenLaterIsKeptThroughAFrameBoundaryAndReleased) {
    ScopedSimulatedClock clock;
    Shadowed             s;
    const auto           run = kept_lease_run("run-k");
    ASSERT_TRUE(publish(s, run.start));
    expect_lease_columns(s, "run-k", std::nullopt, std::nullopt);
    ASSERT_TRUE(publish(s, run.second, nullptr, &run.lease_second));
    expect_lease_columns(s, "run-k", run.lease_second, 2);
    ProgramTransitionPublication previous = run.second;
    for (std::uint64_t n = 1; n <= 10; ++n) {
        const auto keep = keep_pub(previous, 30 + static_cast<std::int64_t>(n), n);
        ASSERT_TRUE(publish(s, keep, &run.lease_second, &run.lease_second)) << "command increment " << n;
        expect_lease_columns(s, "run-k", run.lease_second, 2);
        previous = keep;
    }
    ASSERT_TRUE(publish(s, next_pub(previous, 300), &run.lease_second, nullptr));
    expect_lease_columns(s, "run-k", std::nullopt, std::nullopt);
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}

// What the shadow adds to a publication, as bytes the v3 layout holds against the canonical bytes of the publication the
// typed layout keeps: the bytes are the cost the later slices remove with the typed layout. Printed, not bounded.
TEST(MemoryStoreShadowCost, WhatTheShadowAddsToAPublication) {
    Shadowed s;
    auto     previous = first_pub("run-c", solo_budget(), 10);
    ASSERT_TRUE(publish(s, previous));
    std::size_t publications    = 1;
    std::size_t canonical_bytes = previous.serialize_canonical().size();
    for (std::int64_t n = 1; n <= 9; ++n) {
        const auto next = next_pub(previous, 10 + 10 * n);
        ASSERT_TRUE(publish(s, next));
        canonical_bytes += next.serialize_canonical().size();
        ++publications;
        previous = next;
    }
    const auto& layout = s.storage().layout();
    const auto  owner  = layout.find_owner(kOwner);
    ASSERT_TRUE(owner.has_value()) << "the layout has no owner row";
    const auto  run    = layout.find_run(*owner, "run-c");
    ASSERT_TRUE(run.has_value()) << "the layout has no run row";
    const auto  stream = layout.stream(StreamKind::Run, *run);
    std::size_t segments = 0;
    std::size_t v3_bytes = 0;
    for (std::uint64_t sequence = 1; sequence <= stream.length(); ++sequence) {
        const auto record = stream.at(sequence);
        ASSERT_TRUE(record != nullptr);
        v3_bytes += record->segment.header.size() + record->segment.body.size() + (record->peers_column ? record->peers_column->size() : 0);
        ++segments;
    }
    EXPECT_EQ(segments, publications);
    EXPECT_GT(v3_bytes, 0u);
    std::cout << "SHADOW_COST publications=" << publications << " canonical_publication_bytes=" << canonical_bytes
              << " v3_segment_bytes=" << v3_bytes << " v3_bytes_per_publication=" << v3_bytes / publications << '\n';
    RecordProperty("v3_segment_bytes", static_cast<int>(v3_bytes));
    RecordProperty("canonical_publication_bytes", static_cast<int>(canonical_bytes));
}

TEST(MemoryV3ReadsLayoutOptions, StoreUsesDeclaredHistoryChunkEntries) {
    const std::size_t declared = static_cast<std::size_t>(record_v3::schema_data().configuration.history_chunk_entries);
    EXPECT_EQ(declared, 32u);

    Shadowed s;
    EXPECT_EQ(s.storage().layout().options().chunk_segments, declared);
    EXPECT_EQ(InMemoryStoreShadowAccess::layout_options(s.store).chunk_segments, declared);

    struct ClearHookOnExit {
        ~ClearHookOnExit() { InMemoryStoreShadowAccess::clear_next_configuration_hook(); }
    } clear_hook;
    InMemoryStoreShadowAccess::set_next_configuration_hook(
        [](record_v3::Configuration& cfg) { cfg.history_chunk_entries = 3; });
    Shadowed custom;
    EXPECT_EQ(custom.storage().layout().options().chunk_segments, 3u);
    EXPECT_EQ(InMemoryStoreShadowAccess::layout_options(custom.store).chunk_segments, 3u);

    auto previous = first_pub("run-chunk", solo_budget(), 10);
    ASSERT_TRUE(publish(custom, previous));
    EXPECT_EQ(InMemoryStoreShadowAccess::history_chunk_count(custom.store, kOwner, "run-chunk"), 0u);

    const std::size_t expected_chunks[] = {0u, 1u, 1u, 2u, 2u, 2u, 3u};
    for (std::uint64_t seq = 2; seq <= 7; ++seq) {
        auto next = with_run_data(next_pub(previous, 10 * static_cast<std::int64_t>(seq)),
                                  [seq](ProgramRunRecordData& data) { data.event_sequence = seq; });
        next.events = {make_event("run-chunk", seq, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()},
                                  10 * static_cast<std::int64_t>(seq), 1)};
        ASSERT_TRUE(publish(custom, next)) << "event sequence " << seq;
        EXPECT_EQ(InMemoryStoreShadowAccess::history_chunk_count(custom.store, kOwner, "run-chunk"),
                  expected_chunks[seq - 1])
            << "event sequence " << seq;
        previous = std::move(next);
    }
    EXPECT_EQ(custom.store.load_events_sync(kOwner, "run-chunk").size(), 7u);
    EXPECT_TRUE(custom.found.empty()) << (custom.found.empty() ? std::string() : custom.found.front());
}

// ---------------------------------------------------------------------------------------------------------------------
// Bounded lineage updates, head lookup across chunks/paths, and snapshot isolation
// ---------------------------------------------------------------------------------------------------------------------

struct ScopedChunkEntriesHook {
    explicit ScopedChunkEntriesHook(std::size_t chunk_entries) {
        InMemoryStoreShadowAccess::set_next_configuration_hook(
            [chunk_entries](record_v3::Configuration& config) { config.history_chunk_entries = chunk_entries; });
    }
    ~ScopedChunkEntriesHook() { InMemoryStoreShadowAccess::clear_next_configuration_hook(); }
};

RunBudget debit_fork_budget(RunBudget source, const RunBudget& grant) {
    source.wall_time_ms -= grant.wall_time_ms;
    source.model_tokens -= grant.model_tokens;
    source.monetary_microunits -= grant.monetary_microunits;
    source.max_program_operations -= grant.max_program_operations;
    source.max_core_steps -= grant.max_core_steps;
    source.max_dynamic_compiles -= grant.max_dynamic_compiles;
    source.max_child_depth -= grant.max_child_depth;
    source.max_total_children -= grant.max_total_children;
    return source;
}

ProgramTransitionPublication make_fork_target(const ProgramRunRecord&  source_run,
                                              const ProgramRunLineage& source_lineage,
                                              const std::string&       fork_run_id,
                                              std::int64_t             fork_ms) {
    const json resume{{"result", "recorded"}};
    const auto grant   = leaf_grant();
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                                      kOwner, source_run.run_id(), source_run.program_version_id(),
                                                      "checkpoint-1", source_run.program_version_id(),
                                                      ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::string("effect-call"), resume);
    auto fork = with_run_data(first_pub(fork_run_id, grant, fork_ms), [&](ProgramRunRecordData& data) {
        data.fork_receipt                    = receipt;
        data.fork_source_run_id              = source_run.run_id();
        data.fork_source_program_version_id  = source_run.program_version_id();
        data.fork_source_checkpoint_id       = "checkpoint-1";
        data.pending_effect = pending_effect().submit("effect-call", "effect-one", resume, fork_ms).value;
    });
    fork.migration_plan = MigrationPlan::create(MigrationPlanData{
        source_run.program_version_id(), fork.run_record.program_version_id(), kOwner,
        MigrationCompatibility::ForkCompatible, {}, {}, {}});
    attach_initial_lineage(fork);
    fork.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        kOwner,
        source_lineage.lineage_id(),
        source_lineage.root_run_id(),
        source_lineage.active_generation(),
        source_lineage.active_generation_id(),
        source_lineage.active_run_record_id(),
        source_lineage.active_journal_head(),
        debit_fork_budget(source_lineage.remaining_budget(), fork.journal_record.remaining_budget),
        source_lineage.inflight_reservation(),
        source_lineage.id(),
        source_lineage.created_at_ms(),
        fork_ms,
        source_lineage.committed_descendant_budget(),
    });
    return fork;
}

ProgramTransitionPublication make_replay_terminal(const ProgramTransitionPublication& prev, std::int64_t at_ms) {
    auto       done = terminal_pub(prev, at_ms);
    const auto old  = *done.run_record.terminal_result();
    ProgramResultData rdata;
    rdata.status                    = old.status();
    rdata.run_id                    = old.run_id();
    rdata.program_version_id        = old.program_version_id();
    rdata.bundle_id                 = old.bundle_id();
    rdata.operation_id              = old.operation_id();
    rdata.attempt                   = old.attempt();
    rdata.output                    = old.output();
    rdata.usage                     = old.usage();
    rdata.remaining_budget          = old.remaining_budget();
    rdata.checkpoint                = old.checkpoint();
    rdata.provider_budget_authority = neograph::UsageAccumulator::AuthoritySnapshot{};
    done = with_run_data(std::move(done), [&](ProgramRunRecordData& data) {
        data.terminal_result = ProgramResult::create(rdata);
    });
    attach_same_generation_lineage(done, *prev.run_lineage);
    return done;
}

ProgramTransitionPublication make_replay_target(const ProgramTransitionPublication& source_terminal,
                                                const std::string&                  replay_run_id,
                                                std::int64_t                        replay_ms) {
    auto replay = with_run_data(first_pub(replay_run_id, source_terminal.run_record.invocation().budget, replay_ms),
                                [&](ProgramRunRecordData& data) {
                                    data.invocation.input                = source_terminal.run_record.invocation().input;
                                    data.recorded_binding_set_fingerprint = digest('9');
                                });
    attach_initial_lineage(replay);
    replay.recorded_replay_source = ProgramRecordedReplaySource{
        source_terminal.run_record.run_id(), source_terminal.run_record.id(),
        source_terminal.run_record.journal_head(), source_terminal.run_lineage->id()};
    RunBudget remainder{};
    remainder.max_node_retries = source_terminal.run_lineage->remaining_budget().max_node_retries;
    replay.recorded_replay_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        kOwner,
        source_terminal.run_lineage->lineage_id(),
        source_terminal.run_lineage->root_run_id(),
        source_terminal.run_lineage->active_generation(),
        source_terminal.run_lineage->active_generation_id(),
        source_terminal.run_lineage->active_run_record_id(),
        source_terminal.run_lineage->active_journal_head(),
        remainder,
        RunBudget{},
        source_terminal.run_lineage->id(),
        source_terminal.run_lineage->created_at_ms(),
        replay_ms,
        source_terminal.run_lineage->committed_descendant_budget(),
    });
    return replay;
}

struct ReplacementPair {
    ProgramTransitionPublication pending_pub;
    ProgramTransitionPublication checkpoint_pub;
    ProgramTransitionPublication successor_pub;
};

ReplacementPair make_replacement_pair(const ProgramTransitionPublication& prev,
                                      const ProgramRunGeneration&         predecessor_gen,
                                      const std::string&                  next_run_id,
                                      std::int64_t                        checkpoint_ms,
                                      std::int64_t                        next_ms) {
    const json handoff{{"cursor", "checkpoint-1"}, {"from_run", prev.run_record.run_id()}};
    const json cmd_result{
        {"status", "completed"},
        {"output", handoff},
        {"failure", nullptr},
        {"execution_trace", json::array()},
        {"usage",
         json{{"wall_time_ms", 0},
              {"model_tokens", 0},
              {"monetary_microunits", 0},
              {"program_operations", 0},
              {"core_steps", 0},
              {"peak_concurrency", 0}}},
    };
    const auto command = JavaScriptCommand::checkpoint("replacement:checkpoint", handoff);
    const ProgramJavaScriptCommandJournalEntry pending_checkpoint(ProgramJavaScriptCommandJournalEntryData{
        1, prev.run_record.bundle_id(), 1, command, digest('8'), std::nullopt});
    auto pending_pub     = next_pub(prev, checkpoint_ms - 1);
    pending_pub.commands = {pending_checkpoint};
    attach_same_generation_lineage(pending_pub, *prev.run_lineage);

    const ProgramJavaScriptCommandJournalEntry checkpoint(ProgramJavaScriptCommandJournalEntryData{
        2, prev.run_record.bundle_id(), 1, command, digest('8'), cmd_result});
    auto checkpoint_pub     = next_pub(pending_pub, checkpoint_ms);
    checkpoint_pub.commands = {checkpoint};
    attach_same_generation_lineage(checkpoint_pub, *pending_pub.run_lineage);

    const RunBudget rem =
        program_replacement_remaining_budget(checkpoint_pub.run_record, *checkpoint_pub.run_lineage, next_ms);
    auto successor = with_run_data(first_pub(next_run_id, rem, next_ms), [&](ProgramRunRecordData& data) {
        data.invocation.input = json{{"handoff", handoff}, {"previous_run_id", checkpoint_pub.run_record.run_id()}};
    });
    const ProgramReplacementReceipt receipt(ProgramReplacementReceiptData{
        kOwner,
        predecessor_gen.lineage_id(),
        predecessor_gen.generation(),
        predecessor_gen.id(),
        checkpoint_pub.run_lineage->id(),
        checkpoint_pub.run_record.run_id(),
        checkpoint_pub.run_record.id(),
        checkpoint_pub.run_record.journal_head(),
        checkpoint_pub.run_record.program_version_id(),
        checkpoint_pub.run_record.bundle_id(),
        checkpoint.coordinate_id(),
        checkpoint.id(),
        program_replacement_handoff_identity(handoff),
        predecessor_gen.generation() + 1,
        successor.run_record.run_id(),
        successor.run_record.program_version_id(),
        successor.run_record.bundle_id(),
        program_replacement_input_identity(successor.run_record.invocation().input),
        successor.run_record.invocation().canonical_identity(),
        successor.run_record.binding_fingerprint(),
        successor.run_record.id(),
        successor.run_record.journal_head(),
    });
    const auto next_gen = ProgramRunGeneration::create(ProgramRunGenerationData{
        kOwner,
        predecessor_gen.lineage_id(),
        predecessor_gen.generation() + 1,
        successor.run_record.run_id(),
        successor.run_record.program_version_id(),
        successor.run_record.bundle_id(),
        successor.run_record.id(),
        successor.run_record.journal_head(),
        predecessor_gen.id(),
        successor.run_record.created_at_ms(),
        successor.run_record.child_depth(),
        receipt,
    });
    successor.run_generation = next_gen;
    successor.run_lineage    = ProgramRunLineage::create(ProgramRunLineageData{
        kOwner,
        predecessor_gen.lineage_id(),
        checkpoint_pub.run_lineage->root_run_id(),
        next_gen.generation(),
        next_gen.id(),
        successor.run_record.id(),
        successor.run_record.journal_head(),
        rem,
        checkpoint_pub.run_lineage->inflight_reservation(),
        checkpoint_pub.run_lineage->id(),
        checkpoint_pub.run_lineage->created_at_ms(),
        next_ms,
        checkpoint_pub.run_lineage->committed_descendant_budget(),
    });
    return {std::move(pending_pub), std::move(checkpoint_pub), std::move(successor)};
}

ProgramTransitionPublication refreshed_after_takeover(const InMemoryProgramTransitionStore& store,
                                                      std::string_view                      run_id) {
    ProgramTransitionPublication pub{*store.load_sync(kOwner, run_id), *store.latest_sync(kOwner, run_id), {}, {}};
    pub.run_lineage = store.load_run_lineage_sync(kOwner, run_id);
    return pub;
}

ProgramTransitionPublication refreshed_after_takeover(const Shadowed& s, std::string_view run_id) {
    return refreshed_after_takeover(s.store, run_id);
}

bool publish_direct(InMemoryProgramTransitionStore& store, const ProgramTransitionPublication& pub) {
    const auto latest = store.latest_sync(kOwner, pub.run_record.run_id());
    return store.compare_publish_sync(kOwner, latest ? latest->id : std::string(),
                                      pub.run_record.continuation().fence, pub) ==
           ProgramTransitionPublishResult::Published;
}

bool take_over_direct(InMemoryProgramTransitionStore& store, const std::string& run_id) {
    const auto run    = store.load_sync(kOwner, run_id);
    const auto latest = store.latest_sync(kOwner, run_id);
    if (!run || !latest) return false;
    return store.compare_publish_takeover_sync(kOwner, run_id, latest->id, run->continuation().fence) ==
           ProgramTransitionPublishResult::Published;
}

TEST(MemoryV3LineageHeads, PublicationCopiesStayBoundedByChunkSizeAndConstantAcrossRunPositions) {
    {
        auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        const std::size_t              chunk_entries = InMemoryStoreShadowAccess::layout_options(store).chunk_segments;
        ASSERT_EQ(chunk_entries, 32u);

        auto prev = first_pub("run-pos", parent_budget(), 10);
        attach_initial_lineage(prev);
        const ProgramRunGeneration gen1       = *prev.run_generation;
        const std::string          lineage_id = prev.run_lineage->lineage_id();

        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(publish_direct(store, prev));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_EQ(c.copied_head_handles, 0u);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 0u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 0u);
            EXPECT_EQ(InMemoryStoreShadowAccess::lineage_head_chunk_count(store, kOwner, lineage_id), 1u);
        }

        // Advance through 160 heads (5 chunks of 32) and check per-write counts never grow with run position.
        for (std::size_t head_ordinal = 2; head_ordinal <= 160; ++head_ordinal) {
            auto next = next_pub(prev, 10 + static_cast<std::int64_t>(head_ordinal));
            attach_same_generation_lineage(next, *prev.run_lineage);
            InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
            ASSERT_TRUE(publish_direct(store, next)) << "head_ordinal=" << head_ordinal;

            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u) << "head_ordinal=" << head_ordinal;
            EXPECT_EQ(c.copied_generations, 0u) << "head_ordinal=" << head_ordinal;
            EXPECT_EQ(c.copied_generation_handles, 0u) << "head_ordinal=" << head_ordinal;
            EXPECT_EQ(c.copied_initial_publications, 0u) << "head_ordinal=" << head_ordinal;
            EXPECT_EQ(c.copied_initial_publication_handles, 0u) << "head_ordinal=" << head_ordinal;
            EXPECT_LT(c.copied_head_handles, chunk_entries) << "head_ordinal=" << head_ordinal;
            EXPECT_EQ(c.copied_head_handles, (head_ordinal - 1) % chunk_entries) << "head_ordinal=" << head_ordinal;

            const std::size_t expected_chunks = (head_ordinal + chunk_entries - 1) / chunk_entries;
            EXPECT_EQ(InMemoryStoreShadowAccess::lineage_head_chunk_count(store, kOwner, lineage_id), expected_chunks)
                << "head_ordinal=" << head_ordinal;
            prev = std::move(next);
        }

        // Takeover on an established lineage shares generation/initial-publication maps and stays chunk-bounded.
        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(take_over_direct(store, "run-pos"));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_EQ(c.copied_head_handles, 160u % chunk_entries);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 0u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 0u);
        }
        prev = refreshed_after_takeover(store, "run-pos");

        // Successor generation copies no prior generation or initial-publication text.
        const auto repl2 = make_replacement_pair(prev, gen1, "run-pos-g2", 500, 600);
        ASSERT_TRUE(publish_direct(store, repl2.pending_pub));
        ASSERT_TRUE(publish_direct(store, repl2.checkpoint_pub));
        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(publish_direct(store, repl2.successor_pub));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_LT(c.copied_head_handles, chunk_entries);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 1u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 1u);
        }

        // Same-generation write after generation 2 again copies zero generation or publication entries/handles.
        auto after_repl = next_pub(repl2.successor_pub, 610);
        attach_same_generation_lineage(after_repl, *repl2.successor_pub.run_lineage);
        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(publish_direct(store, after_repl));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_LT(c.copied_head_handles, chunk_entries);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 0u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 0u);
        }

        // Fork source and replay source lineage updates copy zero prior entries and zero prior handles for maps.
        auto interrupted = interrupted_effect_pub(after_repl, 700);
        attach_same_generation_lineage(interrupted, *after_repl.run_lineage);
        ASSERT_TRUE(publish_direct(store, interrupted));

        const auto fork_tgt =
            make_fork_target(interrupted.run_record, *interrupted.run_lineage, "run-pos-fork", 710);
        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(publish_direct(store, fork_tgt));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_LT(c.copied_head_handles, chunk_entries);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 0u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 0u);
        }

        auto replay_src = first_pub("replay-src", parent_budget(), 10);
        attach_initial_lineage(replay_src);
        ASSERT_TRUE(publish_direct(store, replay_src));
        for (int i = 0; i < 40; ++i) {
            auto step = next_pub(replay_src, 20 + i);
            attach_same_generation_lineage(step, *replay_src.run_lineage);
            ASSERT_TRUE(publish_direct(store, step));
            replay_src = std::move(step);
        }
        const auto replay_done = make_replay_terminal(replay_src, 100);
        ASSERT_TRUE(publish_direct(store, replay_done));

        const auto replay_tgt = make_replay_target(replay_done, "replay-tgt", 200);
        InMemoryStoreShadowAccess::reset_lineage_copy_counts(store);
        ASSERT_TRUE(publish_direct(store, replay_tgt));
        {
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_LT(c.copied_head_handles, chunk_entries);
            EXPECT_EQ(c.copied_generations, 0u);
            EXPECT_EQ(c.copied_generation_handles, 0u);
            EXPECT_EQ(c.copied_initial_publications, 0u);
            EXPECT_EQ(c.copied_initial_publication_handles, 0u);
        }
    }

    // Custom history_chunk_entries governs the lineage chunk bound too.
    {
        constexpr std::size_t custom_chunk = 4;
        ScopedChunkEntriesHook hook(custom_chunk);
        Shadowed               custom;
        ASSERT_EQ(InMemoryStoreShadowAccess::layout_options(custom.store).chunk_segments, custom_chunk);

        auto prev = first_pub("run-small-chunk", parent_budget(), 10);
        attach_initial_lineage(prev);
        const std::string lineage_id = prev.run_lineage->lineage_id();
        ASSERT_TRUE(publish(custom, prev));
        for (std::size_t head_ordinal = 2; head_ordinal <= 10; ++head_ordinal) {
            auto next = next_pub(prev, 10 + static_cast<std::int64_t>(head_ordinal));
            attach_same_generation_lineage(next, *prev.run_lineage);
            InMemoryStoreShadowAccess::reset_lineage_copy_counts(custom.store);
            ASSERT_TRUE(publish(custom, next));
            const auto c = InMemoryStoreShadowAccess::lineage_copy_counts(custom.store);
            EXPECT_EQ(c.copied_heads, 0u);
            EXPECT_EQ(c.copied_head_handles, (head_ordinal - 1) % custom_chunk);
            EXPECT_EQ(InMemoryStoreShadowAccess::lineage_head_chunk_count(custom.store, kOwner, lineage_id),
                      (head_ordinal + custom_chunk - 1) / custom_chunk);
            prev = std::move(next);
        }
        EXPECT_TRUE(custom.found.empty()) << (custom.found.empty() ? std::string() : custom.found.front());
    }
}

TEST(MemoryV3LineageHeads, EveryPublishedHeadIsFoundAcrossChunksTakeoverForkSourceAndReplaySource) {
    constexpr std::size_t custom_chunk = 4;
    ScopedChunkEntriesHook hook(custom_chunk);
    Shadowed               s;

    auto start = first_pub("src-run", parent_budget(), 10);
    attach_initial_lineage(start);
    const ProgramRunGeneration gen1       = *start.run_generation;
    const std::string          lineage_id = start.run_lineage->lineage_id();
    ASSERT_TRUE(publish(s, start));

    std::vector<ProgramRunLineage> expected_heads{*start.run_lineage};
    auto                           prev = start;

    // Cross chunk 1 -> chunk 2 cleanly (heads 2..5, with head 5 starting chunk 2), then takeover.
    for (int step = 2; step <= 5; ++step) {
        auto next = next_pub(prev, 10 + step);
        attach_same_generation_lineage(next, *prev.run_lineage);
        ASSERT_TRUE(publish(s, next));
        expected_heads.push_back(*next.run_lineage);
        prev = std::move(next);
    }
    EXPECT_EQ(InMemoryStoreShadowAccess::lineage_head_chunk_count(s.store, kOwner, lineage_id), 2u);

    // Takeover after partial chunk 2, then fill chunk 2 and cross into chunk 3, then takeover at exact chunk boundary.
    ASSERT_TRUE(take_over(s, "src-run"));
    prev = refreshed_after_takeover(s, "src-run");
    ASSERT_TRUE(prev.run_lineage.has_value());
    expected_heads.push_back(*prev.run_lineage);

    for (int step = 7; step <= 8; ++step) {
        auto next = next_pub(prev, 20 + step);
        attach_same_generation_lineage(next, *prev.run_lineage);
        ASSERT_TRUE(publish(s, next));
        expected_heads.push_back(*next.run_lineage);
        prev = std::move(next);
    }
    ASSERT_TRUE(take_over(s, "src-run"));
    prev = refreshed_after_takeover(s, "src-run");
    expected_heads.push_back(*prev.run_lineage);
    EXPECT_EQ(InMemoryStoreShadowAccess::lineage_head_chunk_count(s.store, kOwner, lineage_id), 3u);

    // Replacement successor generation on the same lineage.
    const auto repl2 = make_replacement_pair(prev, gen1, "src-run-g2", 100, 150);
    ASSERT_TRUE(publish(s, repl2.pending_pub));
    expected_heads.push_back(*repl2.pending_pub.run_lineage);
    ASSERT_TRUE(publish(s, repl2.checkpoint_pub));
    expected_heads.push_back(*repl2.checkpoint_pub.run_lineage);
    ASSERT_TRUE(publish(s, repl2.successor_pub));
    expected_heads.push_back(*repl2.successor_pub.run_lineage);
    const ProgramRunGeneration gen2 = *repl2.successor_pub.run_generation;

    // Fork source head update on the same lineage.
    auto interrupted = interrupted_effect_pub(repl2.successor_pub, 200);
    attach_same_generation_lineage(interrupted, *repl2.successor_pub.run_lineage);
    ASSERT_TRUE(publish(s, interrupted));
    expected_heads.push_back(*interrupted.run_lineage);

    const auto fork_tgt =
        make_fork_target(interrupted.run_record, *interrupted.run_lineage, "fork-tgt", 250);
    ASSERT_TRUE(publish(s, fork_tgt));
    expected_heads.push_back(*fork_tgt.fork_source_lineage);

    // Replay source head update on a completed run whose own lineage also spans multiple chunks.
    auto replay_src = first_pub("replay-src-2", parent_budget(), 10);
    attach_initial_lineage(replay_src);
    const std::string              replay_lineage_id = replay_src.run_lineage->lineage_id();
    ASSERT_TRUE(publish(s, replay_src));
    std::vector<ProgramRunLineage> replay_heads{*replay_src.run_lineage};
    for (int step = 2; step <= 6; ++step) {
        auto next = next_pub(replay_src, 10 + step);
        attach_same_generation_lineage(next, *replay_src.run_lineage);
        ASSERT_TRUE(publish(s, next));
        replay_heads.push_back(*next.run_lineage);
        replay_src = std::move(next);
    }
    const auto replay_done = make_replay_terminal(replay_src, 90);
    ASSERT_TRUE(publish(s, replay_done));
    replay_heads.push_back(*replay_done.run_lineage);

    const auto replay_tgt = make_replay_target(replay_done, "replay-tgt-2", 300);
    ASSERT_TRUE(publish(s, replay_tgt));
    replay_heads.push_back(*replay_tgt.recorded_replay_source_lineage);

    // Every single head in both lineages is returned identically by load_lineage_head_sync, across all chunks.
    for (const auto& expected : expected_heads) {
        const auto loaded = s.store.load_lineage_head_sync(kOwner, lineage_id, expected.id());
        ASSERT_TRUE(loaded.has_value()) << "missing head " << expected.id();
        EXPECT_EQ(loaded->serialize_canonical(), expected.serialize_canonical());
    }
    for (const auto& expected : replay_heads) {
        const auto loaded = s.store.load_lineage_head_sync(kOwner, replay_lineage_id, expected.id());
        ASSERT_TRUE(loaded.has_value()) << "missing replay source head " << expected.id();
        EXPECT_EQ(loaded->serialize_canonical(), expected.serialize_canonical());
    }
    EXPECT_EQ(s.store.load_lineage_sync(kOwner, lineage_id)->serialize_canonical(),
              expected_heads.back().serialize_canonical());
    EXPECT_EQ(s.store.load_lineage_sync(kOwner, replay_lineage_id)->serialize_canonical(),
              replay_heads.back().serialize_canonical());
    EXPECT_FALSE(s.store.load_lineage_head_sync(kOwner, lineage_id, digest('f')).has_value());
    EXPECT_FALSE(s.store.load_lineage_head_sync("tenant:other", lineage_id, expected_heads.front().id()).has_value());

    const auto loaded_gen1 = s.store.load_generation_sync(kOwner, lineage_id, 1);
    const auto loaded_gen2 = s.store.load_generation_sync(kOwner, lineage_id, 2);
    ASSERT_TRUE(loaded_gen1.has_value());
    ASSERT_TRUE(loaded_gen2.has_value());
    EXPECT_EQ(loaded_gen1->serialize_canonical(), gen1.serialize_canonical());
    EXPECT_EQ(loaded_gen2->serialize_canonical(), gen2.serialize_canonical());
    EXPECT_EQ(s.store.load_generation_initial_publication_sync(kOwner, lineage_id, 1)->serialize_canonical(),
              start.serialize_canonical());
    EXPECT_EQ(s.store.load_generation_initial_publication_sync(kOwner, lineage_id, 2)->serialize_canonical(),
              repl2.successor_pub.serialize_canonical());
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}

TEST(MemoryV3LineageHeads, HeldLineageSnapshotReadsEarlierStateAfterSameAndSuccessorGenerationWrites) {
    constexpr std::size_t custom_chunk = 4;
    ScopedChunkEntriesHook hook(custom_chunk);
    Shadowed               s;

    auto start = first_pub("snap-run", parent_budget(), 10);
    attach_initial_lineage(start);
    const ProgramRunGeneration gen1       = *start.run_generation;
    const ProgramRunLineage    head1      = *start.run_lineage;
    const std::string          lineage_id = head1.lineage_id();
    ASSERT_TRUE(publish(s, start));

    const auto snap_initial = InMemoryStoreShadowAccess::lineage_snapshot(s.store, kOwner, lineage_id);
    ASSERT_TRUE(snap_initial);

    auto prev = start;
    for (int step = 2; step <= 5; ++step) {
        auto next = next_pub(prev, 10 + step);
        attach_same_generation_lineage(next, *prev.run_lineage);
        ASSERT_TRUE(publish(s, next));
        prev = std::move(next);
    }
    const ProgramRunLineage head5 = *prev.run_lineage;

    const auto snap_before_gen2 = InMemoryStoreShadowAccess::lineage_snapshot(s.store, kOwner, lineage_id);
    ASSERT_TRUE(snap_before_gen2);

    const auto repl2 = make_replacement_pair(prev, gen1, "snap-run-g2", 100, 150);
    ASSERT_TRUE(publish(s, repl2.pending_pub));
    ASSERT_TRUE(publish(s, repl2.checkpoint_pub));
    ASSERT_TRUE(publish(s, repl2.successor_pub));
    const ProgramRunLineage head_gen2 = *repl2.successor_pub.run_lineage;

    auto gen2_next = next_pub(repl2.successor_pub, 160);
    attach_same_generation_lineage(gen2_next, head_gen2);
    ASSERT_TRUE(publish(s, gen2_next));

    // Initial snapshot saw only head 1 and generation 1.
    ASSERT_TRUE(snap_initial.head().has_value());
    EXPECT_EQ(snap_initial.head()->id(), head1.id());
    EXPECT_TRUE(snap_initial.find_head(head1.id()).has_value());
    EXPECT_FALSE(snap_initial.find_head(head5.id()).has_value());
    EXPECT_FALSE(snap_initial.find_head(head_gen2.id()).has_value());
    EXPECT_FALSE(snap_initial.find_head(gen2_next.run_lineage->id()).has_value());
    ASSERT_TRUE(snap_initial.generation(1).has_value());
    EXPECT_EQ(snap_initial.generation(1)->id(), gen1.id());
    EXPECT_FALSE(snap_initial.generation(2).has_value());
    ASSERT_TRUE(snap_initial.initial_publication(1).has_value());
    EXPECT_EQ(snap_initial.initial_publication(1)->serialize_canonical(), start.serialize_canonical());
    EXPECT_FALSE(snap_initial.initial_publication(2).has_value());

    // Pre-replacement snapshot saw heads 1..5 across 2 chunks, still only generation 1.
    ASSERT_TRUE(snap_before_gen2.head().has_value());
    EXPECT_EQ(snap_before_gen2.head()->id(), head5.id());
    EXPECT_TRUE(snap_before_gen2.find_head(head1.id()).has_value());
    EXPECT_TRUE(snap_before_gen2.find_head(head5.id()).has_value());
    EXPECT_FALSE(snap_before_gen2.find_head(head_gen2.id()).has_value());
    EXPECT_FALSE(snap_before_gen2.find_head(gen2_next.run_lineage->id()).has_value());
    EXPECT_EQ(snap_before_gen2.generation(1)->id(), gen1.id());
    EXPECT_FALSE(snap_before_gen2.generation(2).has_value());
    EXPECT_FALSE(snap_before_gen2.initial_publication(2).has_value());

    // Live store reflects generation 2 and its latest head.
    EXPECT_EQ(s.store.load_lineage_sync(kOwner, lineage_id)->id(), gen2_next.run_lineage->id());
    EXPECT_EQ(s.store.load_generation_sync(kOwner, lineage_id, 2)->id(), repl2.successor_pub.run_generation->id());
    EXPECT_TRUE(s.found.empty()) << (s.found.empty() ? std::string() : s.found.front());
}

class CountingV3LayoutSource final : public V3LayoutSource {
public:
    explicit CountingV3LayoutSource(const V3LayoutSource& inner) noexcept : inner_(&inner) {}

    mutable std::size_t find_run_calls               = 0;
    mutable std::size_t find_lineage_calls           = 0;
    mutable std::size_t run_lineage_calls            = 0;
    mutable std::size_t generation_calls             = 0;
    mutable std::size_t child_segment_calls          = 0;
    mutable std::size_t relation_ref_calls           = 0;
    mutable std::size_t segment_columns_calls        = 0;
    mutable std::size_t open_point_read_source_calls = 0;
    mutable std::size_t open_replay_source_calls     = 0;

    bool                         suppress_find_lineage            = false;
    std::optional<std::uint64_t> forced_find_lineage;
    std::size_t                  corrupt_find_lineage_after_calls = 0;
    bool                         throw_on_point_read              = false;

    void reset_counts() const noexcept {
        find_run_calls               = 0;
        find_lineage_calls           = 0;
        run_lineage_calls            = 0;
        generation_calls             = 0;
        child_segment_calls          = 0;
        relation_ref_calls           = 0;
        segment_columns_calls        = 0;
        open_point_read_source_calls = 0;
        open_replay_source_calls     = 0;
    }

    [[nodiscard]] std::size_t point_or_segment_reads() const noexcept {
        return open_point_read_source_calls + segment_columns_calls;
    }

    [[nodiscard]] std::size_t total_counted_calls() const noexcept {
        return find_run_calls + find_lineage_calls + run_lineage_calls + generation_calls + child_segment_calls +
               relation_ref_calls + segment_columns_calls + open_point_read_source_calls + open_replay_source_calls;
    }

    [[nodiscard]] std::uint64_t serial() const noexcept override { return inner_->serial(); }
    [[nodiscard]] bool          has_external_writers() const noexcept override {
        return inner_->has_external_writers();
    }
    [[nodiscard]] bool has_data_version() const noexcept override { return inner_->has_data_version(); }
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return inner_->data_version(); }
    [[nodiscard]] std::unique_ptr<V3ReadScope> open_read_scope() const override { return inner_->open_read_scope(); }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        return inner_->find_owner(owner_scope);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        ++find_run_calls;
        return inner_->find_run(owner, run_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        ++find_lineage_calls;
        if (find_lineage_calls > corrupt_find_lineage_after_calls) {
            if (suppress_find_lineage) return std::nullopt;
            if (forced_find_lineage) return forced_find_lineage;
        }
        return inner_->find_lineage(owner, lineage_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        return inner_->run_owner(run_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        return inner_->lineage_owner(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        ++run_lineage_calls;
        return inner_->run_lineage(run_ordinal);
    }
    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override { return inner_->has_owner(owner_ordinal); }
    [[nodiscard]] std::uint64_t next_ordinal(OrdinalSpace space) const override { return inner_->next_ordinal(space); }

    [[nodiscard]] std::optional<RunRef> run_ref(std::uint64_t run_ordinal) const override {
        return inner_->run_ref(run_ordinal);
    }
    [[nodiscard]] std::optional<RelationRef> relation_ref(RelationSubject subject) const override {
        ++relation_ref_calls;
        return inner_->relation_ref(subject);
    }
    [[nodiscard]] std::optional<LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        return inner_->lineage_ref(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override {
        return inner_->effect_id_segment(owner, run, effect_id_digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const override {
        return inner_->capsule_segment(owner, source_run, lineage_head_digest);
    }
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                      std::string_view head_id_digest) const override {
        return inner_->synthesis_head_segment(owner, run, head_id_digest);
    }
    [[nodiscard]] std::optional<GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                              std::uint64_t generation_ordinal) const override {
        ++generation_calls;
        return inner_->generation(owner, lineage, generation_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        ++child_segment_calls;
        return inner_->child_segment(owner, parent, child_run);
    }
    [[nodiscard]] bool has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        return inner_->has_child_row(owner, parent, child_run, relation_segment_sequence);
    }
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, RelationSubject parent) const override {
        return inner_->children_of(owner, parent);
    }

    [[nodiscard]] std::optional<StoredSegmentColumns> segment_columns(const SegmentKey& key) const override {
        ++segment_columns_calls;
        if (throw_on_point_read) throw std::runtime_error("injected segment_columns failure");
        return inner_->segment_columns(key);
    }
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(StreamKind kind, std::uint64_t subject) const override {
        return inner_->head_sequence(kind, subject);
    }
    [[nodiscard]] std::optional<StreamHead> head(StreamKind kind, std::uint64_t subject) const override {
        return inner_->head(kind, subject);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const StreamId> streams) const override {
        return inner_->open_write_source(streams);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const SegmentKey& target) const override {
        ++open_point_read_source_calls;
        if (throw_on_point_read) throw std::runtime_error("injected point read failure");
        return inner_->open_point_read_source(target);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_replay_source(StreamId stream) const override {
        ++open_replay_source_calls;
        return inner_->open_replay_source(stream);
    }
    [[nodiscard]] std::optional<SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                std::string_view digest) const override {
        return inner_->find_shared_blob(owner_ordinal, digest);
    }
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t owner_ordinal, StreamKind src_stream_kind,
                                             std::uint64_t src_subject_ordinal, std::uint64_t src_sequence,
                                             std::string_view blob_digest) const override {
        return inner_->has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                             blob_digest);
    }

private:
    const V3LayoutSource* inner_;
};

TEST(MemoryV3ReadsMemo, RepeatedHeadAndRowReadsDecodeOnceAndDoNotMaskMismatchesOrThrows) {
    Shadowed s;
    auto     parent = first_pub("memo-parent", parent_budget(), 10);
    attach_initial_lineage(parent);
    const std::string lineage_id = parent.run_lineage->lineage_id();
    ASSERT_TRUE(publish(s, parent));
    ASSERT_TRUE(relation_insert(
        s, "memo-parent", child_record("memo-child", leaf_grant(), "memo-parent", 1, ProgramChildState::Publishing)));
    ASSERT_TRUE(s.found.empty());

    const MemoryV3LayoutAdapter adapter(s.storage().layout());
    const V3CodecEnv            env = make_v3_codec_env(s.storage().codec());
    using Lock                      = transition::TransitionReads::Lock;

    {
        CountingV3LayoutSource counting(adapter);
        V3Reads                reads(env, counting, kOwner);

        const auto r1 = reads.run_record("memo-parent", Lock::None);
        ASSERT_TRUE(r1.has_value());
        EXPECT_GT(counting.point_or_segment_reads(), 0U);
        counting.reset_counts();
        const auto r2 = reads.run_record("memo-parent", Lock::None);
        ASSERT_TRUE(r2.has_value());
        EXPECT_EQ(r2->serialize_canonical(), r1->serialize_canonical());
        // run_record already cross-seeded journal_record from the single head_content decode.
        const auto j1 = reads.journal_record("memo-parent", Lock::None);
        ASSERT_TRUE(j1.has_value());
        const auto j2 = reads.journal_record("memo-parent", Lock::None);
        ASSERT_TRUE(j2.has_value());
        EXPECT_EQ(j2->id, j1->id);
        EXPECT_EQ(counting.total_counted_calls(), 0U);

        {
            CountingV3LayoutSource reverse_counting(adapter);
            V3Reads                reverse_reads(env, reverse_counting, kOwner);
            const auto             jr = reverse_reads.journal_record("memo-parent", Lock::None);
            ASSERT_TRUE(jr.has_value());
            EXPECT_GT(reverse_counting.point_or_segment_reads(), 0U);
            reverse_counting.reset_counts();
            const auto rr = reverse_reads.run_record("memo-parent", Lock::None);
            ASSERT_TRUE(rr.has_value());
            EXPECT_EQ(rr->serialize_canonical(), r1->serialize_canonical());
            EXPECT_EQ(reverse_counting.total_counted_calls(), 0U);
        }

        const auto lid1 = reads.run_lineage_id("memo-parent");
        ASSERT_TRUE(lid1.has_value());
        EXPECT_EQ(*lid1, lineage_id);
        counting.reset_counts();
        const auto lid2 = reads.run_lineage_id("memo-parent");
        EXPECT_EQ(lid2, lid1);
        const auto lh = reads.lineage_head(lineage_id, Lock::None);
        ASSERT_TRUE(lh.has_value());
        EXPECT_EQ(lh->id(), parent.run_lineage->id());
        EXPECT_EQ(counting.total_counted_calls(), 0U);

        const auto g1 = reads.generation(lineage_id, 1);
        ASSERT_TRUE(g1.has_value());
        counting.reset_counts();
        const auto g2 = reads.generation(lineage_id, 1);
        ASSERT_TRUE(g2.has_value());
        EXPECT_EQ(g2->id(), g1->id());
        EXPECT_EQ(counting.total_counted_calls(), 0U);

        const auto rh1 = reads.relation_head("memo-parent", Lock::None);
        ASSERT_TRUE(rh1.has_value());
        counting.reset_counts();
        const auto rh2 = reads.relation_head("memo-parent", Lock::None);
        ASSERT_TRUE(rh2.has_value());
        EXPECT_EQ(rh2->id(), rh1->id());
        EXPECT_EQ(counting.total_counted_calls(), 0U);

        const auto rr1 = reads.relation_row("memo-parent", "memo-child", Lock::None);
        ASSERT_TRUE(rr1.has_value());
        counting.reset_counts();
        const auto rr2 = reads.relation_row("memo-parent", "memo-child", Lock::None);
        ASSERT_TRUE(rr2.has_value());
        EXPECT_EQ(rr2->id(), rr1->id());
        EXPECT_EQ(counting.total_counted_calls(), 0U);

        // Missing entries are cached as nullopt across all memoized methods.
        EXPECT_FALSE(reads.run_record("missing-run", Lock::None).has_value());
        EXPECT_FALSE(reads.journal_record("missing-run", Lock::None).has_value());
        EXPECT_FALSE(reads.run_lineage_id("missing-run").has_value());
        EXPECT_FALSE(reads.lineage_head("missing-lineage", Lock::None).has_value());
        EXPECT_FALSE(reads.generation("missing-lineage", 1).has_value());
        EXPECT_FALSE(reads.relation_head("missing-parent", Lock::None).has_value());
        EXPECT_FALSE(reads.relation_row("missing-parent", "missing-child", Lock::None).has_value());
        counting.reset_counts();
        EXPECT_FALSE(reads.run_record("missing-run", Lock::None).has_value());
        EXPECT_FALSE(reads.journal_record("missing-run", Lock::None).has_value());
        EXPECT_FALSE(reads.run_lineage_id("missing-run").has_value());
        EXPECT_FALSE(reads.lineage_head("missing-lineage", Lock::None).has_value());
        EXPECT_FALSE(reads.generation("missing-lineage", 1).has_value());
        EXPECT_FALSE(reads.relation_head("missing-parent", Lock::None).has_value());
        EXPECT_FALSE(reads.relation_row("missing-parent", "missing-child", Lock::None).has_value());
        EXPECT_EQ(counting.total_counted_calls(), 0U);
    }

    // Index/body mismatch on find_lineage must never be masked by run_lineage_id cross-seeding
    // and must fail closed without poisoning the memo.
    {
        CountingV3LayoutSource mismatch(adapter);
        mismatch.corrupt_find_lineage_after_calls = 0;
        mismatch.suppress_find_lineage            = true;
        V3Reads reads(env, mismatch, kOwner);
        EXPECT_THROW((void)reads.run_lineage_id("memo-parent"), StoredSegmentCorrupt);
        mismatch.suppress_find_lineage = false;
        const auto lid                 = reads.run_lineage_id("memo-parent");
        ASSERT_TRUE(lid.has_value());
        EXPECT_EQ(*lid, lineage_id);
        const auto head = reads.lineage_head(lineage_id, Lock::None);
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->id(), parent.run_lineage->id());
    }
    {
        CountingV3LayoutSource wrong_ordinal(adapter);
        wrong_ordinal.corrupt_find_lineage_after_calls = 0;
        wrong_ordinal.forced_find_lineage              = 999999ULL;
        V3Reads reads(env, wrong_ordinal, kOwner);
        EXPECT_THROW((void)reads.run_lineage_id("memo-parent"), StoredSegmentCorrupt);
        wrong_ordinal.forced_find_lineage.reset();
        const auto lid = reads.run_lineage_id("memo-parent");
        ASSERT_TRUE(lid.has_value());
        EXPECT_EQ(*lid, lineage_id);
        const auto head = reads.lineage_head(lineage_id, Lock::None);
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->id(), parent.run_lineage->id());
    }
    {
        CountingV3LayoutSource delayed_mismatch(adapter);
        delayed_mismatch.corrupt_find_lineage_after_calls = 1;
        delayed_mismatch.suppress_find_lineage            = true;
        V3Reads reads(env, delayed_mismatch, kOwner);
        const auto lid = reads.run_lineage_id("memo-parent");
        ASSERT_TRUE(lid.has_value());
        EXPECT_EQ(*lid, lineage_id);
        EXPECT_FALSE(reads.lineage_head(lineage_id, Lock::None).has_value());
    }
    {
        CountingV3LayoutSource delayed_wrong_ordinal(adapter);
        delayed_wrong_ordinal.corrupt_find_lineage_after_calls = 1;
        delayed_wrong_ordinal.forced_find_lineage              = 999999ULL;
        V3Reads reads(env, delayed_wrong_ordinal, kOwner);
        const auto lid = reads.run_lineage_id("memo-parent");
        ASSERT_TRUE(lid.has_value());
        EXPECT_EQ(*lid, lineage_id);
        EXPECT_FALSE(reads.lineage_head(lineage_id, Lock::None).has_value());
    }

    // An exception from an underlying read must never poison the memo.
    {
        CountingV3LayoutSource faulty(adapter);
        faulty.throw_on_point_read = true;
        V3Reads reads(env, faulty, kOwner);
        EXPECT_THROW((void)reads.run_record("memo-parent", Lock::None), std::runtime_error);
        faulty.throw_on_point_read = false;
        const auto recovered = reads.run_record("memo-parent", Lock::None);
        ASSERT_TRUE(recovered.has_value());
        EXPECT_EQ(recovered->run_id(), "memo-parent");
    }
}

TEST(MemoryV3ReadsTargetedTail, LatestContextAndHookHeadParityAndMemoReuse) {
    Shadowed s;
    const auto make_ctx = [](std::uint64_t seq, std::optional<std::string> pred) {
        ContextEpochData epoch_data{
            "tail-run", seq, std::move(pred), {}, 0, 0, digest('9'), {}, RuntimeGuaranteeProfile::Recorded};
        auto epoch = ContextEpoch::create(std::move(epoch_data));
        ContextAssemblyReceiptData receipt_data{
            epoch.id(), digest('a'), digest('b'), {}, {}, 0, 0, 1, 0};
        auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, {});
        return ProgramContextPublication{std::move(epoch), {}, std::move(receipt)};
    };
    const auto make_hook = [](char def, HookExecutionState state, std::uint32_t attempt,
                              std::uint32_t max_attempts) {
        const auto runtime = RuntimeEvent::create(
            {{}, 1, HookPhase::BeforeTerminalPublication, "program_terminal", kOwner, "tail-run",
             json::object()});
        const auto invocation = HookInvocation::create(
            {{}, digest(def), runtime.id(), "audit", HookPhase::BeforeTerminalPublication,
             HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
             HookIdempotency::NonIdempotent, ToolEffectClass::ExternalWrite, {}, {}, json::object()});
        std::optional<HookExecutionReceipt> receipt;
        if (state == HookExecutionState::Succeeded) {
            receipt = HookExecutionReceipt::create(
                {invocation.id(), attempt, state, {"eff", true, true, {}}, {}});
        }
        return HookOutboxEntry::create(
            {invocation, runtime, state, attempt, max_attempts,
             std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)),
             0, {}, std::move(receipt)});
    };

    const auto hook_a_pending    = make_hook('a', HookExecutionState::Pending, 0, 2);
    auto       hook_a_dispatched = hook_a_pending.data();
    hook_a_dispatched.state            = HookExecutionState::Dispatched;
    hook_a_dispatched.attempt_count    = 1;
    hook_a_dispatched.fencing_token    = 1;
    hook_a_dispatched.lease_expires_at = hook_a_dispatched.deadline;
    const auto hook_a_disp             = HookOutboxEntry::create(std::move(hook_a_dispatched));
    auto       hook_a_done_data        = hook_a_disp.data();
    hook_a_done_data.state             = HookExecutionState::Succeeded;
    hook_a_done_data.lease_expires_at  = {};
    hook_a_done_data.receipt           = HookExecutionReceipt::create(
        {hook_a_done_data.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
    const auto hook_a_done    = HookOutboxEntry::create(std::move(hook_a_done_data));
    const auto hook_b_pending = make_hook('b', HookExecutionState::Pending, 0, 2);

    auto p1 = first_pub("tail-run", parent_budget(), 10);
    auto c1 = make_ctx(1, std::nullopt);
    p1.context_publication = c1;
    p1.hook_outbox_entries = {hook_a_pending};
    ASSERT_TRUE(publish(s, p1));

    auto c2 = make_ctx(2, c1.epoch.id());
    auto p2 = next_pub(p1, 20);
    p2.context_publication = c2;
    p2.hook_outbox_entries = {hook_b_pending, hook_a_disp};
    ASSERT_TRUE(publish(s, p2));

    auto p3 = next_pub(p2, 30);
    p3.hook_outbox_entries = {hook_a_done};
    ASSERT_TRUE(publish(s, p3));

    auto p4 = next_pub(p3, 40);
    ASSERT_TRUE(publish(s, p4));
    ASSERT_TRUE(s.found.empty());

    const MemoryV3LayoutAdapter adapter(s.storage().layout());
    const V3CodecEnv            env = make_v3_codec_env(s.storage().codec());
    const ProgramRunRecord      run = p4.run_record;

    CountingV3LayoutSource cold_counting(adapter);
    V3Reads                cold_reads(env, cold_counting, kOwner);
    MemoryV3Reads          mem_reads(s.storage(), kOwner);

    const auto missing_ctx = cold_reads.latest_context_publication("missing-run");
    EXPECT_TRUE(missing_ctx.intact);
    EXPECT_FALSE(missing_ctx.latest.has_value());
    EXPECT_FALSE(
        cold_reads.hook_head_for_invocation("missing-run", hook_a_done.data().invocation.id(), run)
            .has_value());

    // First targeted call populates `impl_->memo` in one full stream replay; all subsequent queries reuse memo with zero layout reads.
    const auto latest_ctx = cold_reads.latest_context_publication("tail-run");
    EXPECT_TRUE(latest_ctx.intact);
    ASSERT_TRUE(latest_ctx.latest.has_value());
    EXPECT_EQ(latest_ctx.latest->epoch.id(), c2.epoch.id());
    EXPECT_EQ(cold_counting.open_replay_source_calls, 1U);

    cold_counting.reset_counts();
    const auto head_a = cold_reads.hook_head_for_invocation("tail-run", hook_a_done.data().invocation.id(), run);
    ASSERT_TRUE(head_a.has_value());
    EXPECT_EQ(head_a->id(), hook_a_done.id());
    const auto head_b = cold_reads.hook_head_for_invocation("tail-run", hook_b_pending.data().invocation.id(), run);
    ASSERT_TRUE(head_b.has_value());
    EXPECT_EQ(head_b->id(), hook_b_pending.id());
    EXPECT_FALSE(cold_reads.hook_head_for_invocation("tail-run", "no-such-invocation", run).has_value());
    EXPECT_EQ(cold_reads.context_history("tail-run").get().size(), 2U);
    EXPECT_EQ(cold_counting.open_replay_source_calls, 0U);
    EXPECT_EQ(cold_counting.open_point_read_source_calls, 0U);

    // Calling `hook_head_for_invocation` cold also warms `impl_->memo` once for all later queries.
    CountingV3LayoutSource hook_first_counting(adapter);
    V3Reads                hook_first_reads(env, hook_first_counting, kOwner);
    const auto first_head = hook_first_reads.hook_head_for_invocation("tail-run", hook_a_done.data().invocation.id(), run);
    ASSERT_TRUE(first_head.has_value());
    EXPECT_EQ(first_head->id(), hook_a_done.id());
    EXPECT_EQ(hook_first_counting.open_replay_source_calls, 1U);
    hook_first_counting.reset_counts();
    const auto warmed_ctx = hook_first_reads.latest_context_publication("tail-run");
    EXPECT_TRUE(warmed_ctx.intact);
    ASSERT_TRUE(warmed_ctx.latest.has_value());
    EXPECT_EQ(warmed_ctx.latest->epoch.id(), c2.epoch.id());
    EXPECT_EQ(hook_first_counting.open_replay_source_calls, 0U);
    EXPECT_EQ(hook_first_counting.open_point_read_source_calls, 0U);

    // MemoryV3Reads forwarding parity.
    const auto mem_ctx = mem_reads.latest_context_publication("tail-run");
    EXPECT_TRUE(mem_ctx.intact);
    ASSERT_TRUE(mem_ctx.latest.has_value());
    EXPECT_EQ(mem_ctx.latest->epoch.id(), c2.epoch.id());
    const auto mem_a = mem_reads.hook_head_for_invocation("tail-run", hook_a_done.data().invocation.id(), run);
    ASSERT_TRUE(mem_a.has_value());
    EXPECT_EQ(mem_a->id(), hook_a_done.id());
    EXPECT_FALSE(mem_reads.hook_head_for_invocation("tail-run", "no-such-invocation", run).has_value());
}

TEST(MemoryV3ReadsTargetedTail, ColdAndWarmRejectHeadTruncatedContextAndCorruptHookHistory) {
    MemoryV3Storage storage(config_with_k(2), LayoutOptions{3});
    const auto      write_unchecked = [&](const std::string& expected_head, const ProgramTransitionPublication& pub) {
        const auto vouched = transition::prepare_vouched_transition(
            kOwner, expected_head, pub.run_record.continuation().fence, pub, nullptr, nullptr, nullptr, nullptr);
        ASSERT_TRUE(vouched.has_value());
        transition::TransitionRequest request{
            kOwner, expected_head, pub.run_record.continuation().fence, pub, vouched->text(),
            nullptr, nullptr, nullptr, nullptr, true, &*vouched};
        transition::TransitionPlan plan;
        Stage stage = storage.codec().write_publication(
            storage.layout(), PublicationWrite{request, plan, std::nullopt, std::nullopt});
        commit_stage(stage);
    };
    const auto make_ctx = [](const std::string& run_id, std::uint64_t seq, std::optional<std::string> pred) {
        ContextEpochData epoch_data{
            run_id, seq, std::move(pred), {}, 0, 0, digest('9'), {}, RuntimeGuaranteeProfile::Recorded};
        auto epoch = ContextEpoch::create(std::move(epoch_data));
        ContextAssemblyReceiptData receipt_data{
            epoch.id(), digest('a'), digest('b'), {}, {}, 0, 0, 1, 0};
        auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, {});
        return ProgramContextPublication{std::move(epoch), {}, std::move(receipt)};
    };
    const auto make_hook = [](const std::string& run_id, char def, HookExecutionState state, std::uint32_t attempt,
                              std::uint32_t max_attempts) {
        const auto runtime = RuntimeEvent::create(
            {{}, 1, HookPhase::BeforeTerminalPublication, "program_terminal", kOwner, run_id, json::object()});
        const auto invocation = HookInvocation::create(
            {{}, digest(def), runtime.id(), "audit", HookPhase::BeforeTerminalPublication,
             HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
             HookIdempotency::NonIdempotent, ToolEffectClass::ExternalWrite, {}, {}, json::object()});
        std::optional<HookExecutionReceipt> receipt;
        if (state == HookExecutionState::Succeeded) {
            receipt = HookExecutionReceipt::create(
                {invocation.id(), attempt, state, {"eff", true, true, {}}, {}});
        }
        return HookOutboxEntry::create(
            {invocation, runtime, state, attempt, max_attempts,
             std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)),
             0, {}, std::move(receipt)});
    };

    // Case A: Head-truncated context chain (segment 1 has no context epoch, segment 2 starts at sequence 2).
    {
        const auto p1 = first_pub("trunc-ctx", parent_budget(), 10);
        write_unchecked("", p1);
        auto p2 = next_pub(p1, 20);
        p2.context_publication = make_ctx("trunc-ctx", 2, digest('1'));
        write_unchecked(p1.journal_record.id, p2);

        const MemoryV3LayoutAdapter adapter(storage.layout());
        const V3CodecEnv            env = make_v3_codec_env(storage.codec());
        V3Reads                     reads(env, adapter, kOwner);
        const auto                  cold = reads.latest_context_publication("trunc-ctx");
        EXPECT_FALSE(cold.intact);
        EXPECT_FALSE(cold.latest.has_value());
        EXPECT_FALSE(reads.context_history_is_intact(reads.context_history("trunc-ctx").get()));
        const auto warm = reads.latest_context_publication("trunc-ctx");
        EXPECT_FALSE(warm.intact);
        EXPECT_FALSE(warm.latest.has_value());

        MemoryV3Reads mem_reads(storage, kOwner);
        const auto    mem = mem_reads.latest_context_publication("trunc-ctx");
        EXPECT_FALSE(mem.intact);
        EXPECT_FALSE(mem.latest.has_value());
    }

    // Case B: Cross-segment illegal hook transition (Succeeded -> Dispatched) + run-binding mismatch.
    {
        const auto hook_a_pending = make_hook("bad-hook-seq", 'a', HookExecutionState::Pending, 0, 2);
        auto       hook_a_disp_d  = hook_a_pending.data();
        hook_a_disp_d.state            = HookExecutionState::Dispatched;
        hook_a_disp_d.attempt_count    = 1;
        hook_a_disp_d.fencing_token    = 1;
        hook_a_disp_d.lease_expires_at = hook_a_disp_d.deadline;
        const auto hook_a_disp         = HookOutboxEntry::create(std::move(hook_a_disp_d));
        auto       hook_a_done_d       = hook_a_disp.data();
        hook_a_done_d.state            = HookExecutionState::Succeeded;
        hook_a_done_d.lease_expires_at = {};
        hook_a_done_d.receipt          = HookExecutionReceipt::create(
            {hook_a_done_d.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
        const auto hook_a_done    = HookOutboxEntry::create(std::move(hook_a_done_d));
        const auto hook_b_pending = make_hook("bad-hook-seq", 'b', HookExecutionState::Pending, 0, 2);

        auto hp1 = first_pub("bad-hook-seq", parent_budget(), 10);
        hp1.hook_outbox_entries = {hook_a_done, hook_b_pending};
        write_unchecked("", hp1);
        auto hp2 = next_pub(hp1, 20);
        hp2.hook_outbox_entries = {hook_a_disp};
        write_unchecked(hp1.journal_record.id, hp2);

        const std::string      inv_a         = hook_a_done.data().invocation.id();
        const std::string      inv_b         = hook_b_pending.data().invocation.id();
        const ProgramRunRecord good_run      = hp2.run_record;
        const ProgramRunRecord wrong_run     = first_pub("other-run", parent_budget(), 10).run_record;
        const ProgramRunRecord wrong_owner   =
            with_run_data(hp2, [](ProgramRunRecordData& d) {
                d.owner_scope            = "other-owner";
                d.invocation.owner_scope = "other-owner";
            }).run_record;

        const MemoryV3LayoutAdapter adapter(storage.layout());
        const V3CodecEnv            env = make_v3_codec_env(storage.codec());

        // Cold first on `hook_head_for_invocation`, then warm checks.
        V3Reads reads(env, adapter, kOwner);
        EXPECT_THROW((void)reads.hook_head_for_invocation("bad-hook-seq", inv_a, good_run), std::invalid_argument);
        const auto ok_b = reads.hook_head_for_invocation("bad-hook-seq", inv_b, good_run);
        ASSERT_TRUE(ok_b.has_value());
        EXPECT_EQ(ok_b->id(), hook_b_pending.id());
        EXPECT_THROW((void)reads.hook_head_for_invocation("bad-hook-seq", inv_b, wrong_run), std::invalid_argument);
        EXPECT_THROW((void)reads.hook_head_for_invocation("bad-hook-seq", inv_b, wrong_owner), std::invalid_argument);
        EXPECT_THROW((void)reads.hook_heads("bad-hook-seq", good_run), std::invalid_argument);
        // Repeat warm after `hook_heads` throw.
        EXPECT_THROW((void)reads.hook_head_for_invocation("bad-hook-seq", inv_a, good_run), std::invalid_argument);

        MemoryV3Reads mem_reads(storage, kOwner);
        EXPECT_THROW((void)mem_reads.hook_head_for_invocation("bad-hook-seq", inv_a, good_run), std::invalid_argument);
        EXPECT_THROW((void)mem_reads.hook_head_for_invocation("bad-hook-seq", inv_b, wrong_run), std::invalid_argument);
        EXPECT_THROW((void)mem_reads.hook_heads("bad-hook-seq", good_run), std::invalid_argument);
    }

    // Case C: Cross-segment illegal skipped-state transition (Pending -> Succeeded) is rejected cold and warm.
    {
        const auto hook_c_pending = make_hook("skip-hook-state", 'c', HookExecutionState::Pending, 0, 2);
        auto       hook_c_done_d  = hook_c_pending.data();
        hook_c_done_d.state            = HookExecutionState::Succeeded;
        hook_c_done_d.attempt_count    = 1;
        hook_c_done_d.fencing_token    = 1;
        hook_c_done_d.lease_expires_at = {};
        hook_c_done_d.receipt          = HookExecutionReceipt::create(
            {hook_c_done_d.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
        const auto hook_c_done = HookOutboxEntry::create(std::move(hook_c_done_d));

        auto dp1 = first_pub("skip-hook-state", parent_budget(), 10);
        dp1.hook_outbox_entries = {hook_c_pending};
        write_unchecked("", dp1);
        auto dp2 = next_pub(dp1, 20);
        dp2.hook_outbox_entries = {hook_c_done};
        write_unchecked(dp1.journal_record.id, dp2);

        const std::string           inv_c = hook_c_pending.data().invocation.id();
        const MemoryV3LayoutAdapter adapter(storage.layout());
        const V3CodecEnv            env = make_v3_codec_env(storage.codec());
        V3Reads                     reads(env, adapter, kOwner);
        EXPECT_THROW((void)reads.hook_head_for_invocation("skip-hook-state", inv_c, dp2.run_record), std::invalid_argument);
        EXPECT_THROW((void)reads.hook_heads("skip-hook-state", dp2.run_record), std::invalid_argument);
        EXPECT_THROW((void)reads.hook_head_for_invocation("skip-hook-state", inv_c, dp2.run_record), std::invalid_argument);

        MemoryV3Reads mem_reads(storage, kOwner);
        EXPECT_THROW((void)mem_reads.hook_head_for_invocation("skip-hook-state", inv_c, dp2.run_record),
                     std::invalid_argument);
        EXPECT_THROW((void)mem_reads.hook_heads("skip-hook-state", dp2.run_record), std::invalid_argument);
    }
}

TEST(MemoryV3ReadsSeeded, WithBoundaryAndSpliceSeededHistoriesCoverV2SeamsAndCorruption) {
    MemoryV3Storage storage(config_with_k(2), LayoutOptions{3});
    const std::string run_id = "seed-reads";

    const auto make_ctx = [&](std::uint64_t seq, std::optional<std::string> pred) {
        ContextEpochData epoch_data{
            run_id, seq, std::move(pred), {}, 0, 0, digest('9'), {}, RuntimeGuaranteeProfile::Recorded};
        auto epoch = ContextEpoch::create(std::move(epoch_data));
        ContextAssemblyReceiptData receipt_data{epoch.id(), digest('a'), digest('b'), {}, {}, 0, 0, 1, 0};
        auto receipt = ContextAssemblyReceipt::create(std::move(receipt_data), epoch, {});
        return ProgramContextPublication{std::move(epoch), {}, std::move(receipt)};
    };
    const auto make_hook = [&](char def, HookExecutionState state, std::uint32_t attempt,
                               std::uint32_t max_attempts) {
        const auto runtime = RuntimeEvent::create(
            {{}, 1, HookPhase::BeforeTerminalPublication, "program_terminal", kOwner, run_id, json::object()});
        const auto invocation = HookInvocation::create(
            {{}, digest(def), runtime.id(), "audit", HookPhase::BeforeTerminalPublication,
             HookDelivery::BlockingMandatory, HookFailureMode::FailClosed, HookIdempotency::NonIdempotent,
             ToolEffectClass::ExternalWrite, {}, {}, json::object()});
        std::optional<HookExecutionReceipt> receipt;
        if (state == HookExecutionState::Succeeded) {
            receipt = HookExecutionReceipt::create(
                {invocation.id(), attempt, state, {"eff", true, true, {}}, {}});
        }
        return HookOutboxEntry::create(
            {invocation, runtime, state, attempt, max_attempts,
             std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)), 0, {}, std::move(receipt)});
    };
    const auto make_synthesis = [&](const ProgramRunRecord& run_rec, const ProgramJournalRecord& journal_rec) {
        (void)journal_rec;
        const RegistrySnapshot registry = RegistrySnapshotBuilder{}.build();
        AdmissionProfileBuilder admission_builder;
        admission_builder.id("adm-seed")
            .semantic_version("1.0.0")
            .registry(registry)
            .mode(AdmissionMode::MultiTenant)
            .max_program_schema_version(1)
            .allow_source_kind(SourceKind::JavaScript)
            .allow_effect_mode(EffectMode::Brokered);
        const AdmissionProfile admission = std::move(admission_builder).build();
        PolicySnapshotBuilder policy_builder;
        policy_builder.id("pol-seed")
            .semantic_version("1.0.0")
            .owner_scope(kOwner)
            .admission_profile(admission)
            .budget_ceiling(BudgetLimits{100000, 1000, 1000, 4, 100, 100, 4, 3, 8});
        const PolicySnapshot policy = std::move(policy_builder).build();
        const ProgramSource js_source = ProgramSource::from_javascript("child.js", "export function* main() {}");
        const ProgramVersion version(ProgramVersionData(
            digest('b'), admission, policy, {}, kOwner,
            CoreMaterializationReceipt{"compiler:test", registry.fingerprint(), {CorePlanIdentity{"main", digest('4')}}}));
        const auto synth_journal = ProgramJournalRecord::create(
            {{}, run_id, version.id(), version.bundle_id(), 1, {"root", ContinuationState::Running, 1},
             parent_budget(), {}, std::nullopt, 50});
        auto synth_data               = copy_run_record_data(run_rec);
        synth_data.program_version_id = version.id();
        synth_data.bundle_id          = version.bundle_id();
        synth_data.invocation.program_version_id = version.id();
        synth_data.journal_head       = synth_journal.id;
        synth_data.remaining_budget   = synth_journal.remaining_budget;
        synth_data.continuation       = synth_journal.continuation;
        synth_data.terminal_result.reset();
        const auto synth_run = ProgramRunRecord::create(std::move(synth_data));
        const auto lin_id    = program_run_lineage_id(kOwner, run_id);
        const auto gen       = ProgramRunGeneration::create(ProgramRunGenerationData{
            kOwner, lin_id, 1, run_id, version.id(), version.bundle_id(), synth_run.id(), synth_journal.id,
            std::nullopt, synth_run.created_at_ms()});
        const auto lin = ProgramRunLineage::create(ProgramRunLineageData{
            kOwner, lin_id, run_id, 1, gen.id(), synth_run.id(), synth_journal.id, synth_journal.remaining_budget,
            synth_journal.inflight_reservation, std::nullopt, synth_run.created_at_ms(), synth_run.updated_at_ms()});
        const auto proposal = ProgramSynthesisProposal::create(
            {kOwner, lin_id, run_id, std::nullopt, js_source, {}, {}, child_grant(), 50});
        const auto grant = ProgramChildSynthesisGrant::create(
            {kOwner, run_id, version.id(), version.policy_snapshot().fingerprint(), lin_id, lin.id(),
             digest('a'), program_synthesis_source_identity(js_source), digest('b'), digest('c'), {}, {},
             child_grant(), ExecutionGuarantee::Strict});
        RunBudget after_budget = parent_budget();
        after_budget.max_dynamic_compiles -= 1;
        const auto reservation = ProgramSynthesisReservation::create(
            {proposal.id(), lin_id, lin.id(), digest('d'), parent_budget(), after_budget});
        return ProgramChildSynthesisRecord::create(
            {proposal, grant, {version, synth_run, lin, gen, RunBudget{}}, reservation, "child_0", 1, "",
             ProgramChildSynthesisState::Reserved, json::object(), ""});
    };

    const auto write_pub = [&](const std::string& expected_head, const ProgramTransitionPublication& pub,
                               bool seed_from_v2) {
        const std::string bytes = pub.serialize_canonical();
        transition::TransitionRequest request{kOwner, expected_head, pub.run_record.continuation().fence, pub, bytes,
                                              nullptr, nullptr, nullptr, nullptr, true};
        transition::TransitionPlan plan;
        PublicationWrite pw{request, plan, std::nullopt, std::nullopt};
        pw.seed_run_from_v2 = seed_from_v2;
        Stage stage = storage.codec().write_publication(storage.layout(), pw);
        commit_stage(stage);
    };

    const auto c1 = make_ctx(1, std::nullopt);
    const auto c2 = make_ctx(2, c1.epoch.id());
    const auto c3 = make_ctx(3, c2.epoch.id());
    const auto hook_a_pending = make_hook('a', HookExecutionState::Pending, 0, 2);
    auto       hook_a_disp_d  = hook_a_pending.data();
    hook_a_disp_d.state            = HookExecutionState::Dispatched;
    hook_a_disp_d.attempt_count    = 1;
    hook_a_disp_d.fencing_token    = 1;
    hook_a_disp_d.lease_expires_at = hook_a_disp_d.deadline;
    const auto hook_a_disp         = HookOutboxEntry::create(std::move(hook_a_disp_d));
    auto       hook_a_done_d       = hook_a_disp.data();
    hook_a_done_d.state            = HookExecutionState::Succeeded;
    hook_a_done_d.lease_expires_at = {};
    hook_a_done_d.receipt          = HookExecutionReceipt::create(
        {hook_a_done_d.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
    const auto hook_a_done = HookOutboxEntry::create(std::move(hook_a_done_d));

    // In-memory v2 baseline covering journal sequences 1..4, events 1..4, effects 1..2, commands 1..2, contexts 1..2.
    const auto p1 = first_pub(run_id, parent_budget(), 10);
    auto       p2 = next_pub(p1, 20);
    p2.commands           = {command_for(run_id, 1)};
    p2.context_publication = c1;
    p2.hook_outbox_entries = {hook_a_pending};
    auto p3 = with_run_data(next_pub(p2, 30), [](ProgramRunRecordData& d) {
        d.event_sequence  = 3;
        d.effect_sequence = 2;
    });
    p3.events = {
        make_event(run_id, 2, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 30),
        make_event(run_id, 3, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 31),
    };
    p3.effects  = {{1, pending_effect("eff-v2-1")}, {2, pending_effect("eff-v2-2")}};
    p3.commands = {command_for(run_id, 2)};
    auto p4 = with_run_data(next_pub(p3, 40), [](ProgramRunRecordData& d) { d.event_sequence = 4; });
    p4.events              = {make_event(run_id, 4, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 40)};
    p4.context_publication = c2;

    // Seed v3 at sequence 5 (events 5..6, effect 3, command 3, context 3, hook_a Dispatched, synthesis), then seq 6 & 7.
    auto p5 = with_run_data(next_pub(p4, 50), [](ProgramRunRecordData& d) {
        d.event_sequence  = 6;
        d.effect_sequence = 3;
    });
    p5.events = {
        make_event(run_id, 5, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 50),
        make_event(run_id, 6, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 51),
    };
    p5.effects                 = {{3, pending_effect("eff-v3-3")}};
    p5.commands                = {command_for(run_id, 3)};
    p5.context_publication     = c3;
    p5.hook_outbox_entries     = {hook_a_disp};
    p5.child_synthesis_records = {make_synthesis(p5.run_record, p5.journal_record)};
    write_pub(p4.journal_record.id, p5, true);

    auto p6 = with_run_data(next_pub(p5, 60), [](ProgramRunRecordData& d) {
        d.event_sequence  = 7;
        d.effect_sequence = 4;
    });
    p6.events              = {make_event(run_id, 7, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 60)};
    p6.effects             = {{4, pending_effect("eff-v3-4")}};
    p6.commands            = {command_for(run_id, 4)};
    p6.hook_outbox_entries = {hook_a_done};
    write_pub(p5.journal_record.id, p6, false);

    auto p7 = with_run_data(next_pub(p6, 70), [](ProgramRunRecordData& d) {
        d.event_sequence  = 8;
        d.effect_sequence = 5;
    });
    p7.events  = {make_event(run_id, 8, ProgramEventKind::Started, ProgramStartedEvent{parent_budget()}, 70)};
    p7.effects = {{5, pending_effect("eff-v3-5")}};
    write_pub(p6.journal_record.id, p7, false);

    const MemoryV3LayoutAdapter adapter(storage.layout());
    const V3CodecEnv            env = make_v3_codec_env(storage.codec());
    const V3Reader              reader(env, adapter);

    // 1. *_with_boundary checks across after=0, mid-v2, seam, mid-v3, beyond-head.
    {
        const auto ev0 = reader.events_with_boundary(kOwner, run_id, 0);
        ASSERT_EQ(ev0.entries.size(), 4u);
        EXPECT_EQ(ev0.entries[0].sequence, 5u);
        EXPECT_EQ(ev0.entries[3].sequence, 8u);
        EXPECT_EQ(ev0.earliest_before, std::optional<std::uint64_t>(4u));
        EXPECT_TRUE(ev0.reached_first_v3);

        const auto ev_mid_v2 = reader.events_with_boundary(kOwner, run_id, 2);
        EXPECT_EQ(ev_mid_v2.entries.size(), 4u);
        EXPECT_EQ(ev_mid_v2.earliest_before, std::optional<std::uint64_t>(4u));
        EXPECT_TRUE(ev_mid_v2.reached_first_v3);

        const auto ev_seam = reader.events_with_boundary(kOwner, run_id, 4);
        EXPECT_EQ(ev_seam.entries.size(), 4u);
        EXPECT_EQ(ev_seam.earliest_before, std::optional<std::uint64_t>(4u));
        EXPECT_TRUE(ev_seam.reached_first_v3);

        const auto ev_mid_v3 = reader.events_with_boundary(kOwner, run_id, 7);
        ASSERT_EQ(ev_mid_v3.entries.size(), 1u);
        EXPECT_EQ(ev_mid_v3.entries[0].sequence, 8u);
        EXPECT_EQ(ev_mid_v3.earliest_before, std::optional<std::uint64_t>(6u));
        EXPECT_FALSE(ev_mid_v3.reached_first_v3);

        const auto ev_head = reader.events_with_boundary(kOwner, run_id, 8);
        EXPECT_TRUE(ev_head.entries.empty());
        EXPECT_FALSE(ev_head.reached_first_v3);
    }
    {
        const auto ef0 = reader.effects_with_boundary(kOwner, run_id, 0);
        ASSERT_EQ(ef0.entries.size(), 3u);
        EXPECT_EQ(ef0.entries[0].sequence(), 3u);
        EXPECT_EQ(ef0.entries[2].sequence(), 5u);
        EXPECT_EQ(ef0.earliest_before, std::optional<std::uint64_t>(2u));
        EXPECT_TRUE(ef0.reached_first_v3);

        const auto ef_seam = reader.effects_with_boundary(kOwner, run_id, 3);
        ASSERT_EQ(ef_seam.entries.size(), 2u);
        EXPECT_EQ(ef_seam.entries[0].sequence(), 4u);
        EXPECT_EQ(ef_seam.entries[1].sequence(), 5u);
        EXPECT_EQ(ef_seam.earliest_before, std::optional<std::uint64_t>(2u));
        EXPECT_TRUE(ef_seam.reached_first_v3);

        const auto ef_mid_v3 = reader.effects_with_boundary(kOwner, run_id, 4);
        ASSERT_EQ(ef_mid_v3.entries.size(), 1u);
        EXPECT_EQ(ef_mid_v3.entries[0].sequence(), 5u);
        EXPECT_EQ(ef_mid_v3.earliest_before, std::optional<std::uint64_t>(3u));
        EXPECT_FALSE(ef_mid_v3.reached_first_v3);

        const auto ef_beyond = reader.effects_with_boundary(kOwner, run_id, 5);
        EXPECT_TRUE(ef_beyond.entries.empty());
        EXPECT_FALSE(ef_beyond.reached_first_v3);
    }
    {
        const auto cmd0 = reader.javascript_commands_with_boundary(kOwner, run_id, 0);
        ASSERT_EQ(cmd0.commands.size(), 2u);
        EXPECT_EQ(cmd0.commands[0].sequence(), 3u);
        EXPECT_EQ(cmd0.commands[1].sequence(), 4u);
        EXPECT_EQ(cmd0.earliest_sequence, std::optional<std::uint64_t>(3u));
        EXPECT_TRUE(cmd0.reached_first_v3);

        const auto cmd3 = reader.javascript_commands_with_boundary(kOwner, run_id, 3);
        ASSERT_EQ(cmd3.commands.size(), 1u);
        EXPECT_EQ(cmd3.commands[0].sequence(), 4u);
        EXPECT_FALSE(cmd3.reached_first_v3);

        const auto cmd4 = reader.javascript_commands_with_boundary(kOwner, run_id, 4);
        EXPECT_TRUE(cmd4.commands.empty());
        EXPECT_FALSE(cmd4.reached_first_v3);
    }

    // 2. Clean splice_seeded_histories across the v2 -> v3 seam.
    {
        std::vector<ProgramContextPublication>            contexts  = {c1, c2};
        std::vector<ProgramChildSynthesisRecord>          syntheses;
        transition::HookHeadFold                          hooks({hook_a_pending});
        std::vector<ProgramJavaScriptCommandJournalEntry> commands = {command_for(run_id, 1), command_for(run_id, 2)};
        std::set<std::string, std::less<>>                invalid_hooks;

        const auto head_run = reader.splice_seeded_histories(kOwner, run_id, p4.journal_record, true, contexts,
                                                             syntheses, hooks, commands, invalid_hooks);
        ASSERT_TRUE(head_run.has_value());
        EXPECT_EQ(head_run->journal_head(), p7.journal_record.id);
        ASSERT_EQ(contexts.size(), 3u);
        EXPECT_EQ(contexts[2].epoch.id(), c3.epoch.id());
        ASSERT_EQ(syntheses.size(), 1u);
        EXPECT_EQ(syntheses[0].id(), p5.child_synthesis_records[0].id());
        const auto folded_hooks = std::move(hooks).heads();
        ASSERT_EQ(folded_hooks.size(), 1u);
        EXPECT_EQ(folded_hooks[0].id(), hook_a_done.id());
        ASSERT_EQ(commands.size(), 4u);
        EXPECT_EQ(commands[2].sequence(), 3u);
        EXPECT_EQ(commands[3].sequence(), 4u);
        EXPECT_TRUE(invalid_hooks.empty());
    }

    // 3. Seam corruption checks in splice_seeded_histories.
    {
        const auto run_splice = [&](const ProgramJournalRecord&                       v2_head,
                                    transition::HookHeadFold                          hooks,
                                    std::vector<ProgramJavaScriptCommandJournalEntry> commands,
                                    std::set<std::string, std::less<>>&               invalid) {
            std::vector<ProgramContextPublication>   contexts{c1, c2};
            std::vector<ProgramChildSynthesisRecord> syntheses;
            return reader.splice_seeded_histories(kOwner, run_id, v2_head, true, contexts, syntheses, hooks, commands,
                                                  invalid);
        };

        auto wrong_id = ProgramJournalRecord::create(
            {p3.journal_record.id, run_id, digest('1'), digest('2'), 4,
             {"root", ContinuationState::Running, 1}, parent_budget(), {}, std::nullopt, 41});
        try {
            std::set<std::string, std::less<>> invalid;
            (void)run_splice(wrong_id, transition::HookHeadFold({hook_a_pending}),
                             {command_for(run_id, 1), command_for(run_id, 2)}, invalid);
            ADD_FAILURE() << "expected JournalChain";
        } catch (const StoredSegmentCorrupt& e) {
            EXPECT_EQ(e.reason(), CorruptReason::JournalChain);
        }

        auto wrong_seq = p4.journal_record;
        wrong_seq.sequence = 3;
        try {
            std::set<std::string, std::less<>> invalid;
            (void)run_splice(wrong_seq, transition::HookHeadFold({hook_a_pending}),
                             {command_for(run_id, 1), command_for(run_id, 2)}, invalid);
            ADD_FAILURE() << "expected JournalSequence";
        } catch (const StoredSegmentCorrupt& e) {
            EXPECT_EQ(e.reason(), CorruptReason::JournalSequence);
        }

        auto higher_fence = p4.journal_record;
        higher_fence.continuation.fence = 2;
        try {
            std::set<std::string, std::less<>> invalid;
            (void)run_splice(higher_fence, transition::HookHeadFold({hook_a_pending}),
                             {command_for(run_id, 1), command_for(run_id, 2)}, invalid);
            ADD_FAILURE() << "expected FenceDecreased";
        } catch (const StoredSegmentCorrupt& e) {
            EXPECT_EQ(e.reason(), CorruptReason::FenceDecreased);
        }

        try {
            std::set<std::string, std::less<>> invalid;
            (void)run_splice(p4.journal_record, transition::HookHeadFold({hook_a_pending}),
                             {command_for(run_id, 1)}, invalid);
            ADD_FAILURE() << "expected CommandSequence";
        } catch (const HistoryCorrupt& e) {
            EXPECT_EQ(e.reason(), HistoryReason::CommandSequence);
        }

        // Pre-seeding hook fold with Succeeded before v3 replays Dispatched causes an invalid hook transition at the seam.
        std::set<std::string, std::less<>> invalid;
        ASSERT_TRUE(run_splice(p4.journal_record, transition::HookHeadFold({hook_a_done}),
                               {command_for(run_id, 1), command_for(run_id, 2)}, invalid)
                        .has_value());
        EXPECT_TRUE(invalid.contains(hook_a_pending.data().invocation.id()));
    }
}

}  // namespace

}  // namespace neograph::program::detail::memory_v3


// The kept scopes of the v3 in-memory store (memory_v3_codec.h, KEPT SCOPES): a live stream keeps the checked scope of its
// next segment, a committed write advances it, and a head read takes its scope from it.
//
// The graders are counters and comparisons, not the shape of the code: the number of visible-entry checks a write makes,
// the number of scopes taken from the kept state and built from the stored segments, the kept scope against the scope the
// stored segments give (entry by entry), and the stored bytes against those of a store that keeps nothing.

#include "fixtures/memory_v3_reads_fixtures.h"

#include "fixtures/memory_store_shadow.h"
#include "fixtures/record_v3_cases.h"
#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "runtime_clock.h"
#include "transition_validator.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

// ---------------------------------------------------------------------------------------------------------------------
// Counters, comparisons, and writes that are measured around the codec's own call.
// ---------------------------------------------------------------------------------------------------------------------

ScopeStats stats_of(Both& b) { return b.v3.codec().scope_stats(); }

struct Delta {
    std::uint64_t checks = 0;
    std::uint64_t kept = 0;
    std::uint64_t cold = 0;
};
Delta delta_of(const ScopeStats& before, const ScopeStats& after) {
    return Delta{after.checks - before.checks, after.kept - before.kept, after.cold - before.cold};
}

void expect_same_entries(const std::vector<record_v3::VisibleEntry>& got, const std::vector<record_v3::VisibleEntry>& want,
                         const std::string& what) {
    ASSERT_EQ(got.size(), want.size()) << what;
    for (std::size_t i = 0; i < got.size(); ++i) {
        EXPECT_EQ(got[i].sequence, want[i].sequence) << what << " entry " << i;
        EXPECT_EQ(got[i].format_code, want[i].format_code) << what << " entry " << i;
        EXPECT_EQ(got[i].storage_schema_version, want[i].storage_schema_version) << what << " entry " << i;
        EXPECT_EQ(got[i].own_id, want[i].own_id) << what << " entry " << i;
        EXPECT_EQ(got[i].text, want[i].text) << what << " entry " << i;
    }
}

void expect_same_scope(const record_v3::StreamScope& got, const record_v3::StreamScope& want, const std::string& what) {
    EXPECT_EQ(got.kind, want.kind) << what;
    EXPECT_EQ(got.sequence, want.sequence) << what;
    expect_same_entries(got.first_segment, want.first_segment, what + " first_segment");
    expect_same_entries(got.frame_prefix, want.frame_prefix, what + " frame_prefix");
}

// Every kept entry of the pair's codec that names the head its stream has now gives, as the scope of the stream's next
// segment, the entries that the scope built from the stored segments has. Returns how many entries it compared.
std::size_t expect_kept_equals_cold(Both& b, const std::string& label) {
    SCOPED_TRACE("kept against cold after: " + label);
    const MemoryV3Codec&  codec = b.v3.codec();
    const MemoryV3Layout& layout = b.v3.layout();
    std::size_t           compared = 0;
    for (const KeptStream& kept : codec.kept_streams()) {
        if (kept.layout_serial != layout.serial()) continue;
        const auto head = layout.head(kept.stream.kind, kept.stream.subject);
        if (!head.has_value() || head->sequence != kept.head_sequence) continue;
        const std::string what = "stream " + std::to_string(kept.stream.subject) + " head " + std::to_string(kept.head_sequence);
        const record_v3::StreamReadEnv env = codec.read_env();
        auto source = layout.capture(std::vector<StreamId>{kept.stream});
        const record_v3::WriteScope cold = record_v3::build_write_scope(
            env, source, kept.stream.kind, kept.stream.subject, head, codec.write_profile_id(), false);
        const std::optional<record_v3::StreamScope> got = codec.kept_scope(kept);
        EXPECT_TRUE(got.has_value()) << what;
        if (!got.has_value()) continue;
        EXPECT_EQ(cold.sequence, kept.head_sequence + 1) << what;
        expect_same_scope(*got, cold.scope, what);
        ++compared;
    }
    return compared;
}

// A publication written by the codec, and the request it is written for.
struct PubWrite {
    PubWrite(Both& b, const ProgramTransitionPublication& pub, std::string expected_head)
        : expected(std::move(expected_head)), bytes(pub.serialize_canonical()),
          request{b.owner, expected, pub.run_record.continuation().fence, pub, bytes, nullptr, nullptr, nullptr, nullptr, true} {}
    [[nodiscard]] PublicationWrite write() const { return PublicationWrite{request, plan, std::nullopt, std::nullopt}; }

    std::string                expected;
    std::string                bytes;
    transition::TransitionRequest request;
    transition::TransitionPlan plan;
};

// The head id of the run's ref, read from the layout's refs: no segment is decoded, so no scope is taken or kept.
std::string head_id_of(Both& b, const std::string& run_id) {
    const auto owner = b.v3.layout().find_owner(b.owner);
    const auto run = owner ? b.v3.layout().find_run(*owner, run_id) : std::nullopt;
    const auto ref = run ? b.v3.layout().run_ref(*run) : std::nullopt;
    return ref ? ref->head_id : std::string();
}

// The stage of a publication, not checked and not committed.
Stage stage_of(Both& b, const MemoryV3Codec& codec, const ProgramTransitionPublication& pub, const std::string& expected) {
    PubWrite write(b, pub, expected);
    return codec.write_publication(b.v3.layout(), write.write());
}

// Writes and commits `pub` through `codec`; the counters are read around the codec's own call.
Delta write_measured(Both& b, const ProgramTransitionPublication& pub, const MemoryV3Codec* through = nullptr) {
    const MemoryV3Codec& codec = through != nullptr ? *through : b.v3.codec();
    const std::string    expected = head_id_of(b, pub.run_record.run_id());
    PubWrite             write(b, pub, expected);
    const ScopeStats     before = codec.scope_stats();
    Stage                stage = codec.write_publication(b.v3.layout(), write.write());
    const ScopeStats     after = codec.scope_stats();
    commit_stage(stage);
    return delta_of(before, after);
}

// A run of `count` publications written through the codec; returns them in order.
std::vector<ProgramTransitionPublication> write_run(Both& b, const std::string& run_id, std::uint64_t count, bool lineage) {
    std::vector<ProgramTransitionPublication> pubs;
    auto first = first_pub(run_id, solo_budget(), 10);
    if (lineage) attach_initial_lineage(first);
    (void)write_measured(b, first);
    pubs.push_back(first);
    for (std::uint64_t n = 2; n <= count; ++n) {
        auto next = with_run_data(next_pub(pubs.back(), 10 * n), [&](ProgramRunRecordData& data) { data.event_sequence = n; });
        next.events = {make_event(run_id, n, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 10 * static_cast<std::int64_t>(n))};
        if (n == 2) next.commands = {command_for(run_id, 1)};
        if (lineage) attach_same_generation_lineage(next, *pubs.back().run_lineage);
        (void)write_measured(b, next);
        pubs.push_back(std::move(next));
    }
    return pubs;
}

std::optional<std::uint64_t> run_ordinal_of(Both& b, const std::string& run_id) {
    const auto owner = b.v3.layout().find_owner(b.owner);
    return owner ? b.v3.layout().find_run(*owner, run_id) : std::nullopt;
}

KeptStream kept_of_run(Both& b, const std::string& run_id) {
    const auto run = run_ordinal_of(b, run_id);
    EXPECT_TRUE(run.has_value());
    for (const KeptStream& kept : b.v3.codec().kept_streams()) {
        if (run && kept.stream.kind == StreamKind::Run && kept.stream.subject == *run) return kept;
    }
    ADD_FAILURE() << "no kept entry for the run stream of " << run_id;
    return {};
}

bool same_kept(const std::vector<KeptStream>& a, const std::vector<KeptStream>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].layout_serial != b[i].layout_serial || !(a[i].stream == b[i].stream) || a[i].head_sequence != b[i].head_sequence ||
            a[i].head_id != b[i].head_id || a[i].profile_id != b[i].profile_id || a[i].index_in_frame != b[i].index_in_frame ||
            a[i].frame != b[i].frame) {
            return false;
        }
    }
    return true;
}

class MemoryV3LiveScope : public ::testing::TestWithParam<std::uint64_t> {};
INSTANTIATE_TEST_SUITE_P(FrameSizes, MemoryV3LiveScope, ::testing::Values(1u, 2u, 8u),
                         [](const ::testing::TestParamInfo<std::uint64_t>& info) { return "K" + std::to_string(info.param); });

// ---------------------------------------------------------------------------------------------------------------------
// 2. Steady state: after the first write of a stream, a write checks nothing and takes its scope from the kept state.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, AfterTheFirstWriteEveryWriteChecksNothingAndTakesItsScopeFromTheKeptState) {
    const std::uint64_t k = GetParam();
    for (const bool lineage : {false, true}) {
        SCOPED_TRACE(std::string(lineage ? "with" : "without") + " a lineage head");
        Both                                      b(k);
        const std::string                         run_id = "run-steady";
        std::vector<ProgramTransitionPublication> chain;
        chain.push_back(first_pub(run_id, solo_budget(), 10));
        if (lineage) attach_initial_lineage(chain.back());
        const Delta first_write = write_measured(b, chain.back());
        EXPECT_EQ(first_write.checks, 0u) << "a stream without a segment has nothing to check";
        const std::uint64_t total = 3 * k + 3;
        std::size_t         later_writes = 0;
        for (std::uint64_t n = 2; n <= total; ++n) {
            auto next = with_run_data(next_pub(chain.back(), 10 * n), [&](ProgramRunRecordData& data) { data.event_sequence = n; });
            next.events = {make_event(run_id, n, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 10 * static_cast<std::int64_t>(n))};
            if (n == 2) next.commands = {command_for(run_id, 1)};
            if (lineage) attach_same_generation_lineage(next, *chain.back().run_lineage);
            const Delta d = write_measured(b, next);
            EXPECT_EQ(d.checks, 0u) << "write " << n << " checked a visible entry";
            EXPECT_EQ(d.cold, 0u) << "write " << n << " built a scope from the stored segments";
            EXPECT_EQ(d.kept, lineage ? 2u : 1u) << "write " << n << " took its scopes from the kept state";
            ++later_writes;

            // A head read takes its scope from the kept state too, and checks nothing.
            const ScopeStats before_read = stats_of(b);
            const auto head = MemoryV3Reader(b.v3).run(b.owner, run_id);
            ASSERT_TRUE(head.has_value());
            const Delta read = delta_of(before_read, stats_of(b));
            EXPECT_EQ(read.checks, 0u) << "the head read after write " << n << " checked a visible entry";
            EXPECT_EQ(read.cold, 0u) << "the head read after write " << n << " built a scope from the stored segments";
            EXPECT_GE(read.kept, 1u) << "the head read after write " << n << " did not use the kept state";
            chain.push_back(std::move(next));
        }
        EXPECT_GE(later_writes, 3 * k) << "the run is at least 3K increments long";
        EXPECT_GT(expect_kept_equals_cold(b, "the run"), 0u);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 3. Kept equals cold at every step, over the scripts of the differential test of the reads.
// ---------------------------------------------------------------------------------------------------------------------

struct ScriptLog {
    std::vector<std::string> labels;
    std::vector<std::string> layouts;     // the layout's deterministic text after each step: the stored bytes included
    std::size_t              compared = 0;  // kept entries held against the cold scope
    ScopeStats               stats;
};

ScriptLog run_script(const DifferentialScript& script, std::uint64_t k, KeptScopeOptions scopes, bool compare_kept) {
    std::optional<ScopedSimulatedClock> clock;
    if (script.needs_simulated_clock) clock.emplace();
    ScriptLog log;
    // Every pair the script builds keeps the bound it is given here and reports to the log after each step.
    struct Hooks {
        ~Hooks() { both_hooks() = BothHooks{}; }
    } hooks;
    both_hooks().scopes = scopes;
    both_hooks().on_step = [&](Both& both, const std::string& label) {
        log.labels.push_back(label);
        log.layouts.push_back(both.v3.layout().describe());
        log.stats = stats_of(both);
        if (compare_kept) log.compared += expect_kept_equals_cold(both, label);
    };
    script.run(k);
    return log;
}

TEST_P(MemoryV3LiveScope, KeptScopesGiveTheBytesAndTheReadsThatColdScopesGive) {
    const std::uint64_t k = GetParam();
    for (const DifferentialScript& script : differential_scripts()) {
        SCOPED_TRACE(std::string("script ") + script.name);
        // The storage that keeps nothing builds every scope from the stored segments, as a storage whose kept scopes are
        // dropped before every write and every read does.
        const ScriptLog kept = run_script(script, k, kFixtureKeptScopes, true);
        const ScriptLog cold = run_script(script, k, KeptScopeOptions{0}, false);
        ASSERT_EQ(kept.labels, cold.labels);
        for (std::size_t step = 0; step < kept.layouts.size(); ++step) {
            EXPECT_TRUE(kept.layouts[step] == cold.layouts[step]) << "the stored bytes differ after: " << kept.labels[step];
        }
        EXPECT_GT(kept.compared, 0u) << "no kept scope was compared with a cold one";
        EXPECT_GT(kept.stats.kept, 0u);
        EXPECT_EQ(cold.stats.kept, 0u) << "a storage that keeps nothing took a scope from the kept state";
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 4. Nothing is kept from a write that did not commit.
// ---------------------------------------------------------------------------------------------------------------------

struct FaultInjected : std::runtime_error {
    FaultInjected() : std::runtime_error("injected fault") {}
};

constexpr std::array<FaultStep, 8> kFaultSteps = {FaultStep::NewOrdinal,     FaultStep::SetRunLineage, FaultStep::AppendSegment,
                                                  FaultStep::IndexRow,       FaultStep::RefMove,       FaultStep::PrepareOrdinals,
                                                  FaultStep::PrepareStreams, FaultStep::PrepareRefs};

TEST_P(MemoryV3LiveScope, AWriteThatDidNotCommitLeavesTheKeptScopeAsItWasAndTheNextWriteGivesTheSameBytes) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    Both                control(k);
    const std::string   run_id = "run-refused";
    auto                pubs = write_run(b, run_id, 3, false);
    {
        const auto same = write_run(control, run_id, 3, false);
        ASSERT_EQ(pubs.size(), same.size());
    }
    const auto next_of = [&](std::uint64_t n) {
        auto next = with_run_data(next_pub(pubs.back(), 10 * n), [&](ProgramRunRecordData& data) { data.event_sequence = n; });
        next.events = {make_event(run_id, n, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 10 * static_cast<std::int64_t>(n))};
        return next;
    };
    const MemoryV3Codec& codec = b.v3.codec();

    // A refused plan: the layout's run ref is not the head the publication was validated against.
    {
        const std::vector<KeptStream> before = codec.kept_streams();
        ASSERT_FALSE(before.empty());
        const std::string layout_before = b.v3.layout().describe();
        EXPECT_THROW((void)stage_of(b, codec, next_of(4), digest('9')), WriteRefused);
        EXPECT_TRUE(same_kept(before, codec.kept_streams())) << "a refused plan changed the kept scope";
        EXPECT_TRUE(layout_before == b.v3.layout().describe());
    }
    // A commit that was not asked for after a check: the stage has not been checked, so the layout declines it.
    {
        const std::vector<KeptStream> before = codec.kept_streams();
        Stage                         unchecked = stage_of(b, codec, next_of(4), head_id_of(b, run_id));
        EXPECT_FALSE(unchecked.commit()) << "a stage that was not checked committed";
        EXPECT_TRUE(same_kept(before, codec.kept_streams())) << "a declined commit changed the kept scope";
    }
    // A failed check: another stage took the sequence first.
    {
        Stage stale = stage_of(b, codec, next_of(4), head_id_of(b, run_id));
        Stage winner = stage_of(b, codec, next_of(4), head_id_of(b, run_id));
        commit_stage(winner);
        const std::vector<KeptStream> after_winner = codec.kept_streams();
        EXPECT_FALSE(stale.check().ok()) << "a stage planned against a head that moved passed its check";
        EXPECT_FALSE(stale.commit());
        EXPECT_TRUE(same_kept(after_winner, codec.kept_streams())) << "a stage that failed its check changed the kept scope";
        auto fourth = next_of(4);
        (void)write_measured(control, fourth);
        pubs.push_back(fourth);
        EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());
        EXPECT_GT(expect_kept_equals_cold(b, "after the stage that won"), 0u);
    }
    // The next write after all of them gives the bytes a storage that never saw them gives.
    {
        auto fifth = next_of(5);
        const Delta d = write_measured(b, fifth);
        (void)write_measured(control, fifth);
        EXPECT_EQ(d.cold, 0u);
        EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());
    }
}

// A child row inserted under `parent_id` through the codec, committed.
void insert_child_row(Both& b, const std::string& parent_id, const std::string& child_id) {
    MemoryV3Reads reads(b.v3, b.owner);
    auto planned = transition::plan_relation_insert(reads, b.owner, parent_id, 1,
                                                    child_record(child_id, leaf_grant(), parent_id, 1, ProgramChildState::Publishing),
                                                    false);
    ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied);
    const auto before_head = reads.relation_head(parent_id, transition::TransitionReads::Lock::None);
    RelationWrite write{b.owner, *planned.row, *planned.head, before_head, planned.parent_read};
    Stage         stage = b.v3.codec().write_relation(b.v3.layout(), write);
    commit_stage(stage);
}

// A publication of "par-1" that was validated while the parent's relation set had no head.
struct ReadRefCase {
    explicit ReadRefCase(std::uint64_t k)
        : b(k), parent(first_pub("par-1", parent_budget(), 10)), publication(next_pub(parent, 20)) {
        (void)write_measured(b, parent);
    }
    // The write of the publication, its plan saying the relation set was read as empty.
    [[nodiscard]] Stage stage() {
        write = std::make_unique<PubWrite>(b, publication, head_id_of(b, "par-1"));
        write->plan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
        return b.v3.codec().write_publication(b.v3.layout(), write->write());
    }
    Both                         b;
    ProgramTransitionPublication parent;
    ProgramTransitionPublication publication;
    std::unique_ptr<PubWrite>    write;
};

TEST_P(MemoryV3LiveScope, APlanRefusedForAReadRefLeavesTheKeptScopeAsItWas) {
    ReadRefCase c(GetParam());
    insert_child_row(c.b, "par-1", "x1");
    const MemoryV3Codec&          codec = c.b.v3.codec();
    const std::vector<KeptStream> before = codec.kept_streams();
    ASSERT_FALSE(before.empty());
    const std::string layout_before = c.b.v3.layout().describe();
    try {
        (void)c.stage();
        ADD_FAILURE() << "the plan was not refused";
    } catch (const WriteRefused& refused) {
        EXPECT_EQ(refused.reason(), RefusalReason::OwnRelationRefDisagrees);
    }
    EXPECT_TRUE(same_kept(before, codec.kept_streams())) << "a plan refused for a read ref changed the kept scope";
    EXPECT_TRUE(layout_before == c.b.v3.layout().describe());
}

TEST_P(MemoryV3LiveScope, AStageWhoseCheckRefusesAReadRefLeavesTheKeptScopeAsItWas) {
    ReadRefCase c(GetParam());
    Stage       stale = c.stage();
    insert_child_row(c.b, "par-1", "x1");
    const MemoryV3Codec&          codec = c.b.v3.codec();
    const std::vector<KeptStream> before = codec.kept_streams();
    ASSERT_FALSE(before.empty());
    const StageVerdict verdict = stale.check();
    EXPECT_EQ(verdict.kind, VerdictKind::RefMismatch);
    EXPECT_FALSE(stale.commit());
    EXPECT_TRUE(same_kept(before, codec.kept_streams())) << "a stage whose check refused a read ref changed the kept scope";
}

TEST(MemoryV3LiveScopeFaults, AThrowAtAnyFaultStepLeavesTheKeptScopeAsItWasAndTheNextWriteGivesTheSameBytes) {
    std::set<std::uint8_t> fired_steps;
    for (const std::uint64_t k : {1u, 2u}) {
        for (const bool first_write : {true, false}) {
            for (const FaultStep step : kFaultSteps) {
                SCOPED_TRACE("K=" + std::to_string(k) + (first_write ? " first write" : " increment") + " step " +
                             std::to_string(static_cast<int>(step)));
                Both              b(k);
                Both              control(k);
                const std::string run_id = "run-fault";
                auto              first = first_pub(run_id, solo_budget(), 10);
                attach_initial_lineage(first);
                if (!first_write) {
                    (void)write_measured(b, first);
                    (void)write_measured(control, first);
                }
                const ProgramTransitionPublication target = [&]() -> ProgramTransitionPublication {
                    if (first_write) return first;
                    auto second = with_run_data(next_pub(first, 20), [](ProgramRunRecordData& data) { data.event_sequence = 2; });
                    second.events = {make_event(run_id, 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 20)};
                    attach_same_generation_lineage(second, *first.run_lineage);
                    return second;
                }();

                const MemoryV3Codec&          codec = b.v3.codec();
                const std::vector<KeptStream> kept_before = codec.kept_streams();
                const std::string             layout_before = b.v3.layout().describe();
                bool                          fired = false;
                bool                          committed_it = false;
                b.v3.layout().set_fault_hook([&](FaultStep at) {
                    if (!fired && at == step) {
                        fired = true;
                        throw FaultInjected();
                    }
                });
                try {
                    Stage stage = stage_of(b, codec, target, first_write ? std::string() : head_id_of(b, run_id));
                    if (stage.check().ok()) committed_it = stage.commit();
                } catch (const FaultInjected&) {
                }
                b.v3.layout().set_fault_hook({});

                if (fired) {
                    fired_steps.insert(static_cast<std::uint8_t>(step));
                    EXPECT_FALSE(committed_it) << "a write that threw committed";
                    EXPECT_TRUE(same_kept(kept_before, codec.kept_streams())) << "a throw changed the kept scope";
                    EXPECT_TRUE(layout_before == b.v3.layout().describe()) << "a throw changed the layout";
                    (void)write_measured(b, target);
                } else {
                    EXPECT_TRUE(committed_it) << "the write neither threw nor committed";
                }
                (void)write_measured(control, target);
                EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe())
                    << "the bytes differ from a storage that never saw the failed write";
                EXPECT_GT(expect_kept_equals_cold(b, "after the write that followed the fault"), 0u);
            }
        }
    }
    for (const FaultStep step : kFaultSteps) {
        EXPECT_EQ(fired_steps.count(static_cast<std::uint8_t>(step)), 1u)
            << "no write reached the fault step " << static_cast<int>(step);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 5. A key that does not match falls back to the stored segments and gives the same bytes.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, AKeptScopeThatNamesAnOlderHeadThanTheLayoutBuildsColdAndWritesTheSameBytes) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    Both                control(k);
    const std::string   run_id = "run-stale";
    auto                pubs = write_run(b, run_id, 3, true);
    (void)write_run(control, run_id, 3, true);

    // A second codec writes the next publication over the same layout: the first codec's kept scope is now one head behind.
    const MemoryV3Codec other(config_with_k(k));
    auto fourth = with_run_data(next_pub(pubs.back(), 40), [](ProgramRunRecordData& data) { data.event_sequence = 4; });
    fourth.events = {make_event(run_id, 4, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 40)};
    attach_same_generation_lineage(fourth, *pubs.back().run_lineage);
    (void)write_measured(b, fourth, &other);
    (void)write_measured(control, fourth);
    ASSERT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());

    auto fifth = with_run_data(next_pub(fourth, 50), [](ProgramRunRecordData& data) { data.event_sequence = 5; });
    fifth.events = {make_event(run_id, 5, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 50)};
    attach_same_generation_lineage(fifth, *fourth.run_lineage);
    const Delta stale = write_measured(b, fifth);
    (void)write_measured(control, fifth);
    EXPECT_EQ(stale.kept, 0u) << "a kept scope that names an older head was used";
    EXPECT_EQ(stale.cold, 2u) << "the run and the lineage stream were built from the stored segments";
    EXPECT_GT(stale.checks, 0u) << "a cold scope checks the visible entries it produces";
    EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe()) << "the bytes differ";

    // The cold write kept its result: the write after it takes its scope from the kept state.
    auto sixth = with_run_data(next_pub(fifth, 60), [](ProgramRunRecordData& data) { data.event_sequence = 6; });
    sixth.events = {make_event(run_id, 6, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 60)};
    attach_same_generation_lineage(sixth, *fifth.run_lineage);
    const Delta again = write_measured(b, sixth);
    (void)write_measured(control, sixth);
    EXPECT_EQ(again.cold, 0u);
    EXPECT_EQ(again.kept, 2u);
    EXPECT_EQ(again.checks, 0u);
    EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());
}

TEST(MemoryV3LiveScopeKey, AKeptEntryThatNamesAnotherHeadOfTheSameSequenceIsNeverUsed) {
    constexpr std::uint64_t k = 2;
    Both                    x(k);
    Both                    y(k);
    Both                    control(k);
    auto                    xs = write_run(x, "run-x", 4, false);
    (void)write_run(y, "run-y", 4, false);
    (void)write_run(control, "run-x", 4, false);

    // Y's kept entry, made to name X's stream and X's layout: the sequence, the profile and the position in the frame are
    // X's; only the head it names differs.
    KeptStream forged = kept_of_run(y, "run-y");
    const auto x_run = run_ordinal_of(x, "run-x");
    ASSERT_TRUE(x_run.has_value());
    forged.layout_serial = x.v3.layout().serial();
    forged.stream = StreamId{StreamKind::Run, *x_run};
    const auto ref = x.v3.layout().run_ref(*x_run);
    ASSERT_TRUE(ref.has_value());
    ASSERT_EQ(forged.head_sequence, ref->sequence);
    ASSERT_NE(forged.head_id, ref->head_id);
    x.v3.codec().keep_stream(forged);

    // A head read does not use it.
    const ScopeStats before_read = stats_of(x);
    ASSERT_TRUE(MemoryV3Reader(x.v3).run(x.owner, "run-x").has_value());
    const Delta read = delta_of(before_read, stats_of(x));
    EXPECT_EQ(read.kept, 0u) << "a head read used an entry that names another head";
    EXPECT_GE(read.cold, 1u);

    // Nor does a write, and the bytes are those of a storage that never held it.
    x.v3.codec().keep_stream(forged);
    auto fifth = with_run_data(next_pub(xs.back(), 50), [](ProgramRunRecordData& data) { data.event_sequence = 5; });
    fifth.events = {make_event("run-x", 5, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 50)};
    const Delta write = write_measured(x, fifth);
    (void)write_measured(control, fifth);
    EXPECT_EQ(write.kept, 0u) << "a write used an entry that names another head";
    EXPECT_EQ(write.cold, 1u);
    EXPECT_TRUE(x.v3.layout().describe() == control.v3.layout().describe());
}

// ---------------------------------------------------------------------------------------------------------------------
// 6. Takeover, relation and lineage streams advance and reuse their kept scopes like run streams.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, ATakeoverAdvancesAndReusesTheKeptScopeOfTheRunStream) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    const std::string   run_id = "run-taken";
    auto                pubs = write_run(b, run_id, 2 * k + 2, false);

    const MemoryV3Reader reader(b.v3);
    const auto           run = reader.run(b.owner, run_id);
    const auto           head = reader.latest(b.owner, run_id);
    ASSERT_TRUE(run.has_value());
    ASSERT_TRUE(head.has_value());
    const auto decision = decide_takeover(V3Source{MemoryV3Reader(b.v3)}, b.owner, run_id, head->id, run->continuation().fence, nullptr);
    ASSERT_TRUE(decision.takeover.has_value());
    TakeoverWrite write{b.owner, head->id, run->continuation().fence, *decision.takeover, nullptr};
    const ScopeStats before = stats_of(b);
    Stage            stage = b.v3.codec().write_takeover(b.v3.layout(), write);
    const Delta      d = delta_of(before, stats_of(b));
    commit_stage(stage);
    EXPECT_EQ(d.checks, 0u);
    EXPECT_EQ(d.cold, 0u);
    EXPECT_EQ(d.kept, 1u);
    EXPECT_GT(expect_kept_equals_cold(b, "takeover"), 0u);

    // The write after the takeover takes its scope from the entry the takeover advanced.
    const ProgramTransitionPublication taken{*reader.run(b.owner, run_id), *reader.latest(b.owner, run_id), {}, {}};
    const Delta after = write_measured(b, next_pub(taken, 1000));
    EXPECT_EQ(after.checks, 0u);
    EXPECT_EQ(after.cold, 0u);
    EXPECT_EQ(after.kept, 1u);
    EXPECT_GT(expect_kept_equals_cold(b, "increment after the takeover"), 0u);
}

TEST_P(MemoryV3LiveScope, ATakeoverOfARunWithALineageAdvancesTheLineageStreamToo) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    const std::string   run_id = "lin-taken";
    auto                pubs = write_run(b, run_id, 2 * k + 2, true);

    const MemoryV3Reader reader(b.v3);
    const auto           run = reader.run(b.owner, run_id);
    const auto           head = reader.latest(b.owner, run_id);
    ASSERT_TRUE(run.has_value());
    ASSERT_TRUE(head.has_value());
    const auto decision = decide_takeover(V3Source{MemoryV3Reader(b.v3)}, b.owner, run_id, head->id, run->continuation().fence, nullptr);
    ASSERT_TRUE(decision.takeover.has_value());
    ASSERT_TRUE(decision.takeover->run_lineage.has_value());
    TakeoverWrite write{b.owner, head->id, run->continuation().fence, *decision.takeover, nullptr};
    const ScopeStats before = stats_of(b);
    Stage            stage = b.v3.codec().write_takeover(b.v3.layout(), write);
    const Delta      d = delta_of(before, stats_of(b));
    commit_stage(stage);
    EXPECT_EQ(d.checks, 0u);
    EXPECT_EQ(d.cold, 0u);
    EXPECT_EQ(d.kept, 2u) << "the run stream and the lineage stream";
    std::set<StreamKind> kinds;
    for (const KeptStream& kept : b.v3.codec().kept_streams()) kinds.insert(kept.stream.kind);
    EXPECT_EQ(kinds.count(StreamKind::Lineage), 1u);
    EXPECT_EQ(kinds.count(StreamKind::Run), 1u);
    EXPECT_GT(expect_kept_equals_cold(b, "takeover of a lineage run"), 0u);
}

TEST_P(MemoryV3LiveScope, StandaloneRelationWritesAdvanceAndReuseTheKeptScopeOfTheRelationStream) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    const auto          parent = first_pub("par-1", parent_budget(), 10);
    (void)write_measured(b, parent);

    const auto write_row = [&](RelationOp op, const ProgramChildRecord& child) {
        MemoryV3Reads reads(b.v3, b.owner);
        auto planned = op == RelationOp::Insert
                           ? transition::plan_relation_insert(reads, b.owner, "par-1", 1, child, false)
                           : transition::plan_relation_update(reads, b.owner, "par-1", 1, std::nullopt, child, nullptr);
        if (planned.status != ProgramChildRelationStatus::Applied || !planned.row || !planned.head) {
            ADD_FAILURE() << "the relation write was not planned: " << child.child_run_id;
            return Delta{};
        }
        const auto before_head = reads.relation_head("par-1", transition::TransitionReads::Lock::None);
        RelationWrite write{b.owner, *planned.row, *planned.head, before_head};
        const ScopeStats before = stats_of(b);
        Stage            stage = b.v3.codec().write_relation(b.v3.layout(), write);
        const Delta      d = delta_of(before, stats_of(b));
        commit_stage(stage);
        return d;
    };

    // Four children, each inserted, dispatched and cancelled: twelve epochs, so every K sees a frame boundary.
    std::uint64_t writes = 0;
    const auto    expect_reuse = [&](const Delta& d) {
        ++writes;
        if (writes == 1) {
            EXPECT_EQ(d.checks, 0u);
            EXPECT_EQ(d.kept, 0u) << "a relation stream without a segment has no scope to take";
            return;
        }
        EXPECT_EQ(d.checks, 0u) << "relation write " << writes;
        EXPECT_EQ(d.cold, 0u) << "relation write " << writes;
        EXPECT_EQ(d.kept, 1u) << "relation write " << writes;
    };
    for (int c = 1; c <= 4; ++c) {
        const std::string id = "x" + std::to_string(c);
        const auto        row = child_record(id, leaf_grant(), "par-1", 1, ProgramChildState::Publishing);
        expect_reuse(write_row(RelationOp::Insert, row));
        auto dispatched = row;
        dispatched.state = ProgramChildState::Dispatched;
        expect_reuse(write_row(RelationOp::Update, dispatched));
        auto cancelled = row;
        cancelled.state = ProgramChildState::Cancelled;
        cancelled.terminal_result = record_v3_cases::relation_child_result(id, ProgramTerminalStatus::Cancelled);
        expect_reuse(write_row(RelationOp::Update, cancelled));
    }
    EXPECT_GT(writes, k) << "the relation stream crossed a frame boundary";
    std::size_t relation_entries = 0;
    for (const KeptStream& kept : b.v3.codec().kept_streams()) relation_entries += kept.stream.kind == StreamKind::Relation ? 1u : 0u;
    EXPECT_EQ(relation_entries, 1u);
    EXPECT_GT(expect_kept_equals_cold(b, "relation writes"), 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// 7. The byte budget holds.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3LiveScopeBound, RotationWithinTwoFrameBudgetEvictsLeastRecentlyUsedAndMatchesUnboundedBytesAndReads) {
    const auto seed_pub = [](const std::string& run_id, std::int64_t time) {
        auto pub = first_pub(run_id, solo_budget(), time);
        ProgramEvent ev;
        ev.sequence           = 1;
        ev.timestamp_ms       = time;
        ev.run_id             = run_id;
        ev.program_version_id = digest('1');
        ev.bundle_id          = digest('2');
        ev.operation_id       = "root";
        ev.core_generation_id = digest('4');
        ev.core_run_id        = program_root_core_thread_id(run_id, digest('4'));
        ev.trace_id           = "trace-" + run_id + "-" + std::string(65536, 't');
        ev.kind               = ProgramEventKind::Started;
        ev.payload            = ProgramStartedEvent{solo_budget()};
        ev.attempt            = 1;
        pub.events            = {ProgramEvent::create(std::move(ev))};
        return pub;
    };

    for (const std::uint64_t k : {2u, 8u}) {
        SCOPED_TRACE("K=" + std::to_string(k));
        const std::uint64_t rotation_increments = 3 * k + 3;

        // Measure one run's frame size across the full frame depth on an unbounded storage.
        std::size_t min_frame = std::numeric_limits<std::size_t>::max();
        std::size_t max_frame = 0;
        {
            Both probe(k, kOwner, KeptScopeOptions{.budget_bytes = std::numeric_limits<std::size_t>::max()});
            auto pub = seed_pub("run-a", 1000);
            (void)write_measured(probe, pub);
            ASSERT_EQ(stats_of(probe).kept_streams, 1u);
            min_frame = std::min(min_frame, stats_of(probe).kept_bytes);
            max_frame = std::max(max_frame, stats_of(probe).kept_bytes);
            const std::uint64_t per_run_steps = (rotation_increments + 2) / 3 + 1;
            for (std::uint64_t s = 1; s <= per_run_steps; ++s) {
                pub = next_pub(pub, 1000 + static_cast<std::int64_t>(s));
                (void)write_measured(probe, pub);
                ASSERT_EQ(stats_of(probe).kept_streams, 1u);
                min_frame = std::min(min_frame, stats_of(probe).kept_bytes);
                max_frame = std::max(max_frame, stats_of(probe).kept_bytes);
            }
        }
        ASSERT_GT(max_frame, 0u);
        const std::size_t budget = 2 * max_frame;
        ASSERT_GT(3 * max_frame, budget);
        ASSERT_GT(3 * min_frame, budget);

        Both unbounded(k, kOwner, KeptScopeOptions{.budget_bytes = std::numeric_limits<std::size_t>::max()});
        Both bounded(k, kOwner, KeptScopeOptions{.budget_bytes = budget});
        Both bounded_reads(k, kOwner, KeptScopeOptions{.budget_bytes = budget});

        const std::array<std::string, 3>                 runs = {"run-a", "run-b", "run-c"};
        std::map<std::string, ProgramTransitionPublication> heads;
        std::int64_t                                     time = 1000;
        std::uint64_t                                    prev_reads_evicted = 0;

        const auto run_step = [&](const std::string& label, const ProgramTransitionPublication& pub, bool expect_eviction) {
            ASSERT_EQ(step_publish(unbounded, label, pub), ProgramTransitionPublishResult::Published) << label;

            const ScopeStats before = stats_of(bounded);
            (void)write_measured(bounded, pub);
            const ScopeStats after_write = stats_of(bounded);
            EXPECT_LE(after_write.kept_bytes, budget) << label;
            EXPECT_LE(after_write.kept_streams, 2u) << label;
            if (expect_eviction) {
                EXPECT_GT(after_write.evicted, before.evicted) << label;
            } else {
                EXPECT_EQ(after_write.evicted, before.evicted) << label;
            }
            EXPECT_TRUE(bounded.v3.layout().describe() == unbounded.v3.layout().describe()) << label;

            (void)write_measured(bounded_reads, pub);
            EXPECT_LE(stats_of(bounded_reads).kept_bytes, budget) << label;
            EXPECT_TRUE(bounded_reads.v3.layout().describe() == unbounded.v3.layout().describe()) << label;

            test_support::Differences diffs;
            const auto                subjects = subjects_of_both(unbounded);
            test_support::compare_public_reads(unbounded.store, bounded_reads.v3, subjects, diffs);
            test_support::compare_validator_reads(unbounded.store, bounded_reads.v3, subjects, diffs);
            EXPECT_TRUE(diffs.empty()) << label << (diffs.empty() ? "" : ": " + diffs.front());

            const ScopeStats after_reads = stats_of(bounded_reads);
            EXPECT_LE(after_reads.kept_bytes, budget) << label;
            if (expect_eviction) {
                EXPECT_GT(after_reads.evicted, prev_reads_evicted) << label;
            }
            prev_reads_evicted = after_reads.evicted;
        };

        for (std::size_t i = 0; i < runs.size(); ++i) {
            time += 10;
            heads.emplace(runs[i], seed_pub(runs[i], time));
            run_step("seed " + runs[i], heads.at(runs[i]), i == 2);
        }
        const std::uint64_t evicted_after_seeds = stats_of(bounded).evicted;
        EXPECT_GT(evicted_after_seeds, 0u);

        for (std::uint64_t inc = 0; inc < rotation_increments; ++inc) {
            const std::string& run_id = runs[inc % runs.size()];
            time += 10;
            heads.at(run_id) = next_pub(heads.at(run_id), time);
            run_step("inc " + std::to_string(inc) + " " + run_id, heads.at(run_id), true);
        }
        EXPECT_GT(stats_of(bounded).evicted, evicted_after_seeds);
        EXPECT_GT(expect_kept_equals_cold(bounded, "bounded rotation"), 0u);

        // Two runs within the two-frame budget stay kept without eviction.
        bounded.v3.codec().drop_kept_scopes();
        EXPECT_TRUE(bounded.v3.codec().kept_streams().empty());
        for (const std::string& run_id : {std::string("run-a"), std::string("run-b")}) {
            time += 10;
            heads.at(run_id) = next_pub(heads.at(run_id), time);
            ASSERT_EQ(step_publish(unbounded, "warm " + run_id, heads.at(run_id)),
                      ProgramTransitionPublishResult::Published);
            (void)write_measured(bounded, heads.at(run_id));
        }
        const std::uint64_t evicted_before_pair = stats_of(bounded).evicted;
        for (int round = 0; round < 3; ++round) {
            for (const std::string& run_id : {std::string("run-a"), std::string("run-b")}) {
                time += 10;
                heads.at(run_id) = next_pub(heads.at(run_id), time);
                ASSERT_EQ(step_publish(unbounded, "pair " + run_id, heads.at(run_id)),
                          ProgramTransitionPublishResult::Published);
                const Delta d = write_measured(bounded, heads.at(run_id));
                EXPECT_EQ(d.kept, 1u) << run_id;
                EXPECT_EQ(d.cold, 0u) << run_id;
                EXPECT_LE(stats_of(bounded).kept_bytes, budget) << run_id;
                EXPECT_EQ(stats_of(bounded).evicted, evicted_before_pair) << run_id;
            }
        }
        EXPECT_TRUE(bounded.v3.layout().describe() == unbounded.v3.layout().describe());
    }
}

TEST(MemoryV3LiveScopeBound, BudgetOneByteBelowFrameKeepsNothingAndWritesEqualBytes) {
    constexpr std::uint64_t k = 2;
    Both unbounded(k, kOwner, KeptScopeOptions{.budget_bytes = std::numeric_limits<std::size_t>::max()});
    auto pub = first_pub("run-tiny", solo_budget(), 10);
    (void)write_measured(unbounded, pub);
    const std::size_t first_bytes = stats_of(unbounded).kept_bytes;
    ASSERT_GT(first_bytes, 1u);

    Both tiny(k, kOwner, KeptScopeOptions{.budget_bytes = first_bytes - 1});
    Both zero(k, kOwner, KeptScopeOptions{.budget_bytes = 0});
    (void)write_measured(tiny, pub);
    (void)write_measured(zero, pub);

    const auto check_empty_kept = [](Both& x, const Both& ref, const std::string& label) {
        const ScopeStats st = stats_of(x);
        EXPECT_EQ(st.kept_streams, 0u) << label;
        EXPECT_EQ(st.kept_bytes, 0u) << label;
        EXPECT_EQ(st.evicted, 0u) << label;
        EXPECT_TRUE(x.v3.codec().kept_streams().empty()) << label;
        EXPECT_TRUE(x.v3.layout().describe() == ref.v3.layout().describe()) << label;
    };
    check_empty_kept(tiny, unbounded, "first tiny");
    check_empty_kept(zero, unbounded, "first zero");

    for (int step = 2; step <= 6; ++step) {
        pub = next_pub(pub, 10 * step);
        (void)write_measured(unbounded, pub);
        (void)write_measured(tiny, pub);
        (void)write_measured(zero, pub);
        const std::string label = "step " + std::to_string(step);
        check_empty_kept(tiny, unbounded, "tiny " + label);
        check_empty_kept(zero, unbounded, "zero " + label);
        EXPECT_GE(stats_of(unbounded).kept_bytes, first_bytes) << label;
    }
}

TEST(MemoryV3LiveScopeBound, ReplacingStreamEntryDoesNotLeakKeptBytes) {
    for (const std::uint64_t k : {2u, 8u}) {
        SCOPED_TRACE("K=" + std::to_string(k));
        Both              b(k);
        const std::string run_id = "run-replace";
        auto              pub = first_pub(run_id, solo_budget(), 10);
        (void)write_measured(b, pub);
        std::size_t history_bytes = stats_of(b).kept_bytes;

        const std::uint64_t total = 3 * k + 3;
        for (std::uint64_t n = 1; n <= total; ++n) {
            if (n > 1) {
                pub = with_run_data(next_pub(pub, 10 * static_cast<std::int64_t>(n)),
                                    [&](ProgramRunRecordData& data) { data.event_sequence = n; });
                pub.events = {make_event(run_id, n, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()},
                                         10 * static_cast<std::int64_t>(n))};
                (void)write_measured(b, pub);
                history_bytes += stats_of(b).kept_bytes;
            }
            const auto listed = b.v3.codec().kept_streams();
            ASSERT_EQ(listed.size(), 1u) << "write " << n;
            ASSERT_NE(listed.front().frame, nullptr) << "write " << n;
            const ScopeStats st = stats_of(b);
            EXPECT_EQ(st.kept_streams, 1u) << "write " << n;
            EXPECT_EQ(st.evicted, 0u) << "write " << n;
            EXPECT_EQ(st.kept_bytes, listed.front().byte_size()) << "write " << n;
            if (n >= 2) {
                EXPECT_LT(st.kept_bytes, history_bytes) << "write " << n;
            }
        }
    }
}

TEST(MemoryV3LiveScopeBound, KeptBytesEqualsSumOfListedEntrySizesAfterMixedScript) {
    const auto expect_stats_match_listing = [](Both& x, const std::string& label, std::size_t* max_entry = nullptr) {
        const auto       listed = x.v3.codec().kept_streams();
        const ScopeStats st = stats_of(x);
        EXPECT_EQ(st.kept_streams, listed.size()) << label;
        std::size_t sum = 0;
        for (const KeptStream& entry : listed) {
            ASSERT_NE(entry.frame, nullptr) << label;
            EXPECT_GE(entry.byte_size(), entry.frame->byte_size() + sizeof(KeptStream)) << label;
            if (max_entry != nullptr) {
                *max_entry = std::max(*max_entry, entry.byte_size());
            }
            sum += entry.byte_size();
        }
        EXPECT_EQ(st.kept_bytes, sum) << label;
    };

    const auto run_mixed = [&](Both& x, std::uint64_t k, std::size_t* max_entry = nullptr) {
        // Parent run with lineage across a frame boundary.
        auto par = first_pub("par-mix", parent_budget(), 10);
        attach_initial_lineage(par);
        (void)write_measured(x, par);
        expect_stats_match_listing(x, "par initial", max_entry);
        for (std::uint64_t n = 2; n <= k + 2; ++n) {
            auto next = next_pub(par, 10 * static_cast<std::int64_t>(n));
            attach_same_generation_lineage(next, *par.run_lineage);
            (void)write_measured(x, next);
            par = std::move(next);
            expect_stats_match_listing(x, "par inc " + std::to_string(n), max_entry);
        }

        // Second run without lineage.
        auto solo = first_pub("solo-mix", solo_budget(), 200);
        (void)write_measured(x, solo);
        expect_stats_match_listing(x, "solo initial", max_entry);
        for (std::uint64_t n = 2; n <= k + 1; ++n) {
            solo = next_pub(solo, 200 + 10 * static_cast<std::int64_t>(n));
            (void)write_measured(x, solo);
            expect_stats_match_listing(x, "solo inc " + std::to_string(n), max_entry);
        }

        // Standalone relation insert and updates under "par-mix".
        const auto write_row = [&](RelationOp op, const ProgramChildRecord& child, const std::string& label) {
            MemoryV3Reads reads(x.v3, x.owner);
            auto          planned =
                op == RelationOp::Insert
                    ? transition::plan_relation_insert(reads, x.owner, "par-mix", 1, child, false)
                    : transition::plan_relation_update(reads, x.owner, "par-mix", 1, std::nullopt, child, nullptr);
            ASSERT_EQ(planned.status, ProgramChildRelationStatus::Applied) << label;
            ASSERT_TRUE(planned.row.has_value() && planned.head.has_value()) << label;
            const auto    before_head = reads.relation_head("par-mix", transition::TransitionReads::Lock::None);
            RelationWrite write{x.owner, *planned.row, *planned.head, before_head};
            Stage         stage = x.v3.codec().write_relation(x.v3.layout(), write);
            commit_stage(stage);
            expect_stats_match_listing(x, label, max_entry);
        };
        const auto child = child_record("child-mix", leaf_grant(), "par-mix", 1, ProgramChildState::Publishing);
        write_row(RelationOp::Insert, child, "relation insert");
        auto dispatched = child;
        dispatched.state = ProgramChildState::Dispatched;
        write_row(RelationOp::Update, dispatched, "relation dispatched");
        auto cancelled = child;
        cancelled.state = ProgramChildState::Cancelled;
        cancelled.terminal_result = record_v3_cases::relation_child_result("child-mix", ProgramTerminalStatus::Cancelled);
        write_row(RelationOp::Update, cancelled, "relation cancelled");

        // Takeover of "par-mix" (advancing both Run and Lineage) and a follow-up publication.
        const MemoryV3Reader reader(x.v3);
        const auto           run = reader.run(x.owner, "par-mix");
        const auto           head = reader.latest(x.owner, "par-mix");
        ASSERT_TRUE(run.has_value() && head.has_value());
        const auto decision =
            decide_takeover(V3Source{MemoryV3Reader(x.v3)}, x.owner, "par-mix", head->id, run->continuation().fence, nullptr);
        ASSERT_TRUE(decision.takeover.has_value());
        TakeoverWrite take{x.owner, head->id, run->continuation().fence, *decision.takeover, nullptr};
        Stage         take_stage = x.v3.codec().write_takeover(x.v3.layout(), take);
        commit_stage(take_stage);
        expect_stats_match_listing(x, "takeover", max_entry);

        const ProgramTransitionPublication taken{*reader.run(x.owner, "par-mix"), *reader.latest(x.owner, "par-mix"), {}, {}};
        (void)write_measured(x, next_pub(taken, 1000));
        expect_stats_match_listing(x, "after takeover", max_entry);
    };

    for (const std::uint64_t k : {2u, 8u}) {
        SCOPED_TRACE("K=" + std::to_string(k));
        std::size_t max_entry = 0;
        Both        full(k);
        run_mixed(full, k, &max_entry);
        std::set<StreamKind> kinds;
        for (const KeptStream& entry : full.v3.codec().kept_streams()) {
            kinds.insert(entry.stream.kind);
        }
        EXPECT_EQ(kinds.count(StreamKind::Run), 1u);
        EXPECT_EQ(kinds.count(StreamKind::Relation), 1u);
        EXPECT_EQ(kinds.count(StreamKind::Lineage), 1u);
        const std::size_t full_bytes = stats_of(full).kept_bytes;
        EXPECT_GT(full_bytes, 0u);
        ASSERT_LT(max_entry, full_bytes);

        const std::size_t tight_budget = std::max(max_entry, full_bytes / 2);
        ASSERT_LT(tight_budget, full_bytes);
        Both tight(k, kOwner, KeptScopeOptions{.budget_bytes = tight_budget});
        run_mixed(tight, k);
        EXPECT_LE(stats_of(tight).kept_bytes, tight_budget);
        EXPECT_GT(stats_of(tight).evicted, 0u);
    }
}

TEST(MemoryV3LiveScopeBound, StoreUsesDeclaredKeptScopesBudgetBytes) {
    struct HookReset {
        ~HookReset() { InMemoryStoreShadowAccess::clear_next_configuration_hook(); }
    } reset;

    std::size_t one_frame_bytes = 0;
    {
        auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        const auto& v3 = InMemoryStoreShadowAccess::storage(store);
        EXPECT_EQ(v3.codec().kept_scope_options().budget_bytes,
                  static_cast<std::size_t>(record_v3::schema_data().configuration.kept_scopes_budget_bytes));
        EXPECT_EQ(v3.codec().kept_scope_options().budget_bytes, 67108864u);

        const auto pub = first_pub("run-m", solo_budget(), 10);
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, "", 1, pub, std::nullopt, std::nullopt),
                  ProgramTransitionPublishResult::Published);
        const ScopeStats st = v3.codec().scope_stats();
        EXPECT_EQ(st.kept_streams, 1u);
        one_frame_bytes = st.kept_bytes;
        ASSERT_GT(one_frame_bytes, 0u);
    }

    {
        InMemoryStoreShadowAccess::set_next_configuration_hook(
            [](record_v3::Configuration& cfg) { cfg.kept_scopes_budget_bytes = 0; });
        auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        const auto& v3 = InMemoryStoreShadowAccess::storage(store);
        EXPECT_EQ(v3.codec().kept_scope_options().budget_bytes, 0u);
        ASSERT_EQ(store.compare_publish_execution_sync(kOwner, "", 1, first_pub("run-z", solo_budget(), 10),
                                                       std::nullopt, std::nullopt),
                  ProgramTransitionPublishResult::Published);
        const ScopeStats st = v3.codec().scope_stats();
        EXPECT_EQ(st.kept_streams, 0u);
        EXPECT_EQ(st.kept_bytes, 0u);
    }

    {
        const std::size_t custom_budget = 2 * one_frame_bytes;
        InMemoryStoreShadowAccess::set_next_configuration_hook(
            [&](record_v3::Configuration& cfg) {
                cfg.kept_scopes_budget_bytes = static_cast<std::int64_t>(custom_budget);
            });
        auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
        const auto& v3 = InMemoryStoreShadowAccess::storage(store);
        EXPECT_EQ(v3.codec().kept_scope_options().budget_bytes, custom_budget);
        for (const std::string& id : {std::string("run-1"), std::string("run-2"), std::string("run-3")}) {
            ASSERT_EQ(store.compare_publish_execution_sync(kOwner, "", 1, first_pub(id, solo_budget(), 10),
                                                           std::nullopt, std::nullopt),
                      ProgramTransitionPublishResult::Published);
        }
        const ScopeStats st = v3.codec().scope_stats();
        EXPECT_EQ(st.kept_streams, 2u);
        EXPECT_EQ(st.evicted, 1u);
        EXPECT_LE(st.kept_bytes, custom_budget);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// 8. A kept scope is not consulted for a stream whose head it does not name.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, ADroppedScopeIsBuiltFromTheStoredSegmentsByAHeadReadOrAWriteAndKeptAgain) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    Both                control(k);
    const std::string   run_id = "run-dropped";
    auto                pubs = write_run(b, run_id, 2 * k + 1, false);
    (void)write_run(control, run_id, 2 * k + 1, false);
    const auto run = run_ordinal_of(b, run_id);
    ASSERT_TRUE(run.has_value());

    // A read of a segment that is not the head builds its scope from the stored segments and keeps nothing.
    b.v3.codec().drop_kept_scopes();
    EXPECT_TRUE(b.v3.codec().kept_streams().empty());
    {
        const ScopeStats before = stats_of(b);
        (void)b.v3.codec().read_run_segment(b.v3.layout(), *run, 1);
        const Delta read = delta_of(before, stats_of(b));
        EXPECT_EQ(read.kept, 0u);
        EXPECT_GE(read.cold, 1u);
        EXPECT_TRUE(b.v3.codec().kept_streams().empty()) << "a read of a segment that is not the head kept a scope";
    }
    // A head read builds its scope from the stored segments and keeps the result.
    {
        const ScopeStats before = stats_of(b);
        ASSERT_TRUE(MemoryV3Reader(b.v3).run(b.owner, run_id).has_value());
        const Delta read = delta_of(before, stats_of(b));
        EXPECT_EQ(read.kept, 0u);
        EXPECT_GE(read.cold, 1u);
        EXPECT_GT(read.checks, 0u) << "a cold scope checks the visible entries it produces";
        EXPECT_EQ(b.v3.codec().kept_streams().size(), 1u);
        EXPECT_GT(expect_kept_equals_cold(b, "after a cold head read"), 0u);
    }
    // So the next head read and the next write take theirs from the kept state.
    {
        const ScopeStats before = stats_of(b);
        ASSERT_TRUE(MemoryV3Reader(b.v3).run(b.owner, run_id).has_value());
        const Delta read = delta_of(before, stats_of(b));
        EXPECT_EQ(read.cold, 0u);
        EXPECT_EQ(read.checks, 0u);
    }
    auto next = with_run_data(next_pub(pubs.back(), 5000), [&](ProgramRunRecordData& data) { data.event_sequence = 2 * k + 2; });
    next.events = {make_event(run_id, 2 * k + 2, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 5000)};
    const Delta after_read = write_measured(b, next);
    (void)write_measured(control, next);
    EXPECT_EQ(after_read.kept, 1u);
    EXPECT_EQ(after_read.cold, 0u);
    EXPECT_EQ(after_read.checks, 0u);
    EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());

    // A write whose stream has no kept scope builds it from the stored segments, and the stream is kept by the commit.
    b.v3.codec().drop_kept_scopes();
    auto after = with_run_data(next_pub(next, 6000), [&](ProgramRunRecordData& data) { data.event_sequence = 2 * k + 3; });
    after.events = {make_event(run_id, 2 * k + 3, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 6000)};
    const Delta cold_write = write_measured(b, after);
    (void)write_measured(control, after);
    EXPECT_EQ(cold_write.kept, 0u);
    EXPECT_EQ(cold_write.cold, 1u);
    EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());
    EXPECT_EQ(b.v3.codec().kept_streams().size(), 1u);
    EXPECT_GT(expect_kept_equals_cold(b, "after a cold write"), 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// The bytes the scope was made from are the bytes that are stored.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3LiveScopeBytes, ASegmentWhoseBytesChangedAfterThePlanDoesNotAdvanceTheKeptScope) {
    Both               b(2);
    const std::string  run_id = "run-bytes";
    const auto         pubs = write_run(b, run_id, 3, false);
    const MemoryV3Codec& codec = b.v3.codec();
    const std::vector<KeptStream> before = codec.kept_streams();
    ASSERT_EQ(before.size(), 1u);
    ASSERT_EQ(before.front().head_sequence, 3u);

    auto fourth = with_run_data(next_pub(pubs.back(), 40), [](ProgramRunRecordData& data) { data.event_sequence = 4; });
    fourth.events = {make_event(run_id, 4, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 40)};
    PubWrite write(b, fourth, head_id_of(b, run_id));

    // The plan as it was made: its advance is for exactly these bytes.
    {
        Stage stage = b.v3.layout().begin_stage();
        WritePlan plan = codec.plan_publication(stage, b.v3.layout(), write.write());
        ASSERT_EQ(plan.segments.size(), 1u);
        ASSERT_NE(plan.segments.front().kept, nullptr);
        EXPECT_TRUE(plan.segments.front().kept->made_for(plan.segments.front().segment, b.v3.layout().serial()));
        Segment changed = plan.segments.front().segment;
        ASSERT_FALSE(changed.body.empty());
        changed.body.back() = static_cast<char>(changed.body.back() ^ 0x01);
        EXPECT_FALSE(plan.segments.front().kept->made_for(changed, b.v3.layout().serial()));
        EXPECT_FALSE(plan.segments.front().kept->made_for(plan.segments.front().segment, b.v3.layout().serial() + 1));
    }
    // A plan whose segment was changed before it was staged commits, and moves the ref, and the kept scope stays where it was.
    {
        Stage stage = b.v3.layout().begin_stage();
        WritePlan plan = codec.plan_publication(stage, b.v3.layout(), write.write());
        plan.segments.front().segment.body.back() = static_cast<char>(plan.segments.front().segment.body.back() ^ 0x01);
        MemoryV3Codec::apply_write_plan(stage, plan);
        commit_stage(stage);
        EXPECT_EQ(b.v3.layout().head_sequence(StreamKind::Run, before.front().stream.subject), std::optional<std::uint64_t>(4));
        EXPECT_TRUE(same_kept(before, codec.kept_streams())) << "a segment that is not the one the advance was made from advanced it";
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// A kept advance belongs to the layout it was made against.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3LiveScopeLayout, AnAdvanceMadeAgainstOneLayoutIsNotRunByTheCommitOfAnotherLayoutsStage) {
    constexpr std::uint64_t k = 2;
    Both                    b1(k);
    Both                    b2(k);
    Both                    control(k);
    const MemoryV3Codec     shared(config_with_k(k), kFixtureKeptScopes);
    const MemoryV3Codec     other(config_with_k(k));
    const std::string       run_id = "run-layouts";
    const auto              first = first_pub(run_id, solo_budget(), 10);

    // The plan is made against the first layout and applied to a stage of the second, whose tuples it also matches.
    {
        PubWrite write(b1, first, std::string());
        Stage    planned_on = b1.v3.layout().begin_stage();
        WritePlan plan = shared.plan_publication(planned_on, b1.v3.layout(), write.write());
        Stage applied_to = b2.v3.layout().begin_stage();
        const std::uint64_t owner = applied_to.owner_ordinal(b2.owner);
        (void)applied_to.run_ordinal(owner, run_id);
        MemoryV3Codec::apply_write_plan(applied_to, plan);
        commit_stage(applied_to);
    }
    for (const KeptStream& kept : shared.kept_streams()) {
        EXPECT_NE(kept.layout_serial, b1.v3.layout().serial()) << "an entry names a layout that never committed it";
    }

    // The first layout reaches the same head by another codec; the next write through the shared codec builds its scope
    // from the stored segments, and the bytes are those of a storage that never kept anything.
    (void)write_measured(b1, first, &other);
    (void)write_measured(control, first);
    const auto second = next_pub(first, 20);
    const Delta d = write_measured(b1, second, &shared);
    (void)write_measured(control, second);
    EXPECT_EQ(d.kept, 0u) << "an entry made for another layout's plan was used";
    EXPECT_EQ(d.cold, 1u);
    EXPECT_TRUE(b1.v3.layout().describe() == control.v3.layout().describe());
}

// ---------------------------------------------------------------------------------------------------------------------
// A cold head read walks its frame once.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, AColdHeadReadChecksEachVisibleEntryOfItsFrameOnce) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    const std::string   run_id = "run-cold-read";
    (void)write_run(b, run_id, 2 * k + 2, false);
    b.v3.codec().drop_kept_scopes();
    const ScopeStats before = stats_of(b);
    ASSERT_TRUE(MemoryV3Reader(b.v3).run(b.owner, run_id).has_value());
    const Delta read = delta_of(before, stats_of(b));

    // One walk: the visible entries of the head's frame through the head, and of the first segment when the frame does
    // not hold it. Each is checked when it is produced, and the read keeps exactly that frame.
    const KeptStream kept = kept_of_run(b, run_id);
    ASSERT_NE(kept.frame, nullptr);
    std::uint64_t once = 0;
    for (const auto& run : kept.frame->runs) once += run->entries().size();
    if (kept.frame->frame_start != 1) once += kept.frame->first->entries().size();
    ASSERT_GT(once, 0u);
    EXPECT_EQ(read.checks, once) << "the cold head read checked entries more than once";
    EXPECT_EQ(read.kept, 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// A frame that cannot be walked is a refusal, not an absent scope.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3LiveScopeFrames, AKeptEntryWhoseHeadHasNoSuccessorIsRefusedWithFrameBroken) {
    Both              b(2);
    const std::string run_id = "run-broken";
    (void)write_run(b, run_id, 3, false);
    KeptStream broken = kept_of_run(b, run_id);
    ASSERT_NE(broken.frame, nullptr);
    broken.head_sequence = std::numeric_limits<std::uint64_t>::max();
    try {
        (void)b.v3.codec().kept_scope(broken);
        ADD_FAILURE() << "a head without a successor was reported as an absent scope";
    } catch (const record_v3::RecordV3Error& error) {
        EXPECT_EQ(error.code(), record_v3::RecordV3ErrorCode::FrameBroken);
    }
    // An entry without a frame has no scope to give.
    KeptStream empty = kept_of_run(b, run_id);
    empty.frame.reset();
    EXPECT_FALSE(b.v3.codec().kept_scope(empty).has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// 9. A run that has ended releases its kept entry.
// ---------------------------------------------------------------------------------------------------------------------

TEST_P(MemoryV3LiveScope, TerminalPublicationReleasesRunEntryAndSubtractsItsBytes) {
    const std::uint64_t k = GetParam();
    {
        Both b(k);
        (void)write_run(b, "run-live", 2, false);
        const std::size_t live_bytes = kept_of_run(b, "run-live").byte_size();
        ASSERT_GT(live_bytes, 0u);

        const auto pubs = write_run(b, "run-ending", 2 * k + 1, false);
        const auto ending_ordinal = run_ordinal_of(b, "run-ending");
        ASSERT_TRUE(ending_ordinal.has_value());
        const std::size_t ending_bytes = kept_of_run(b, "run-ending").byte_size();
        ASSERT_GT(ending_bytes, 0u);

        const ScopeStats before = stats_of(b);
        ASSERT_EQ(before.kept_streams, 2u);
        ASSERT_EQ(before.released, 0u);

        const auto  end = terminal_pub(pubs.back(), 10000);
        const Delta d = write_measured(b, end);
        EXPECT_EQ(d.kept, 1u);
        EXPECT_EQ(d.cold, 0u);
        EXPECT_EQ(d.checks, 0u);

        const ScopeStats after = stats_of(b);
        EXPECT_EQ(after.released, 1u);
        EXPECT_EQ(after.evicted, 0u);
        EXPECT_EQ(after.kept_streams, 1u);
        EXPECT_EQ(after.kept_bytes, live_bytes);
        EXPECT_EQ(before.kept_bytes - after.kept_bytes, ending_bytes);
        const auto listed = b.v3.codec().kept_streams();
        ASSERT_EQ(listed.size(), 1u);
        EXPECT_NE(listed.front().stream, (StreamId{StreamKind::Run, *ending_ordinal}));
    }

    // Other final continuation states (Cancelled, Failed) release the run entry too.
    for (const auto& [state, status, id] :
         std::array<std::tuple<ContinuationState, ProgramTerminalStatus, std::string>, 2>{
             {{ContinuationState::Cancelled, ProgramTerminalStatus::Cancelled, "run-cancelled"},
              {ContinuationState::Failed, ProgramTerminalStatus::Failed, "run-failed"}}}) {
        Both       b(k);
        const auto pubs = write_run(b, id, 2, false);
        const auto prev = pubs.back();
        const auto cp = checkpoint_of(id);
        auto       journal = ProgramJournalRecord::create({prev.journal_record.id, id, digest('1'), digest('2'),
                                                           prev.journal_record.sequence + 1, {"root", state, 1},
                                                           prev.run_record.remaining_budget(), {}, cp, 50});
        ProgramResultData res_data;
        res_data.status = status;
        res_data.run_id = id;
        res_data.program_version_id = digest('1');
        res_data.bundle_id = digest('2');
        res_data.attempt = 1;
        res_data.output = {{"ok", false}};
        res_data.remaining_budget = prev.run_record.remaining_budget();
        res_data.checkpoint = cp;
        auto data = copy_run_record_data(prev.run_record);
        data.continuation = journal.continuation;
        data.exact_checkpoint = cp;
        data.terminal_result = ProgramResult::create(std::move(res_data));
        data.journal_head = journal.id;
        data.event_sequence = prev.run_record.event_sequence() + 1;
        data.updated_at_ms = 50;
        const auto seq = data.event_sequence;
        const ProgramTransitionPublication end{
            ProgramRunRecord::create(std::move(data)), std::move(journal),
            {make_event(id, seq, ProgramEventKind::Terminal, ProgramTerminalEvent{status}, 50)}, {}};
        const ScopeStats before = stats_of(b);
        ASSERT_EQ(before.kept_streams, 1u);
        (void)write_measured(b, end);
        const ScopeStats after = stats_of(b);
        EXPECT_EQ(after.released, 1u) << id;
        EXPECT_EQ(after.kept_streams, 0u) << id;
        EXPECT_EQ(after.kept_bytes, 0u) << id;
        EXPECT_TRUE(b.v3.codec().kept_streams().empty()) << id;
    }

    // Ending a parent run with lineage and a child relation releases only its run stream and leaves Lineage/Relation kept.
    {
        Both p(k);
        auto par_first = first_pub("par-end", parent_budget(), 10);
        attach_initial_lineage(par_first);
        (void)write_measured(p, par_first);
        insert_child_row(p, "par-end", "child-1");
        ASSERT_EQ(stats_of(p).kept_streams, 3u);

        auto par_end = terminal_pub(par_first, 20);
        attach_same_generation_lineage(par_end, *par_first.run_lineage);
        const Decision decision = v3_decide_and_write(p, par_first.journal_record.id, 1, par_end, nullptr, nullptr);
        ASSERT_EQ(decision.verdict, transition::TransitionVerdict::Proceed);

        const ScopeStats       after = stats_of(p);
        const auto             listed = p.v3.codec().kept_streams();
        std::set<StreamKind>   kinds;
        std::size_t            sum = 0;
        for (const KeptStream& entry : listed) {
            kinds.insert(entry.stream.kind);
            sum += entry.byte_size();
        }
        EXPECT_EQ(after.released, 1u);
        EXPECT_EQ(after.kept_streams, 2u);
        EXPECT_EQ(after.kept_bytes, sum);
        EXPECT_EQ(kinds.count(StreamKind::Run), 0u);
        EXPECT_EQ(kinds.count(StreamKind::Lineage), 1u);
        EXPECT_EQ(kinds.count(StreamKind::Relation), 1u);
    }

    // When no entry is kept (zero byte budget), ending a run does not count a released entry.
    {
        Both       zero(k, kOwner, KeptScopeOptions{.budget_bytes = 0});
        const auto first = first_pub("run-zero-end", solo_budget(), 10);
        (void)write_measured(zero, first);
        (void)write_measured(zero, terminal_pub(first, 20));
        const ScopeStats st = stats_of(zero);
        EXPECT_EQ(st.released, 0u);
        EXPECT_EQ(st.kept_streams, 0u);
        EXPECT_EQ(st.kept_bytes, 0u);
    }
}

TEST_P(MemoryV3LiveScope, NonCommittedTerminalPublicationLeavesKeptEntryAndCountersUnchanged) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    const std::string   run_id = "run-uncommitted";
    auto                pubs = write_run(b, run_id, 3, false);
    const auto          end = terminal_pub(pubs.back(), 40);
    const MemoryV3Codec& codec = b.v3.codec();

    const auto expect_unchanged = [&](const std::vector<KeptStream>& before_kept, const ScopeStats& before_stats,
                                      const std::string& what) {
        EXPECT_TRUE(same_kept(before_kept, codec.kept_streams())) << what;
        const ScopeStats now = codec.scope_stats();
        EXPECT_EQ(now.released, before_stats.released) << what;
        EXPECT_EQ(now.kept_streams, before_stats.kept_streams) << what;
        EXPECT_EQ(now.kept_bytes, before_stats.kept_bytes) << what;
        EXPECT_EQ(now.evicted, before_stats.evicted) << what;
    };

    // A refused plan leaves the kept entry and counters as they were.
    {
        const auto       before_kept = codec.kept_streams();
        const ScopeStats before_stats = codec.scope_stats();
        ASSERT_EQ(before_kept.size(), 1u);
        EXPECT_THROW((void)stage_of(b, codec, end, digest('9')), WriteRefused);
        expect_unchanged(before_kept, before_stats, "refused plan");
    }

    // An unchecked stage and a declined commit leave the kept entry and counters as they were.
    {
        const auto       before_kept = codec.kept_streams();
        const ScopeStats before_stats = codec.scope_stats();
        Stage            unchecked = stage_of(b, codec, end, head_id_of(b, run_id));
        expect_unchanged(before_kept, before_stats, "after stage construction before commit");
        EXPECT_FALSE(unchecked.commit());
        expect_unchanged(before_kept, before_stats, "declined unchecked commit");
    }

    // A checked stage whose commit is declined (layout version moved by an unrelated commit) does not release before commit().
    {
        Stage checked = stage_of(b, codec, end, head_id_of(b, run_id));
        ASSERT_TRUE(checked.check().ok());
        const auto       after_check_kept = codec.kept_streams();
        const ScopeStats after_check_stats = codec.scope_stats();
        EXPECT_EQ(after_check_stats.released, 0u);
        EXPECT_EQ(after_check_stats.kept_streams, 1u);

        (void)write_measured(b, first_pub("other-run", solo_budget(), 10));
        const auto       before_declined = codec.kept_streams();
        const ScopeStats stats_before_declined = codec.scope_stats();
        EXPECT_FALSE(checked.commit());
        expect_unchanged(before_declined, stats_before_declined, "declined checked commit");
    }

    // A failed check leaves the kept entry and counters as they were.
    {
        Stage stale = stage_of(b, codec, end, head_id_of(b, run_id));
        auto  fourth = with_run_data(next_pub(pubs.back(), 40), [](ProgramRunRecordData& data) { data.event_sequence = 4; });
        fourth.events = {make_event(run_id, 4, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 40)};
        (void)write_measured(b, fourth);
        pubs.push_back(std::move(fourth));

        const auto       after_fourth = codec.kept_streams();
        const ScopeStats stats_after_fourth = codec.scope_stats();
        EXPECT_FALSE(stale.check().ok());
        EXPECT_FALSE(stale.commit());
        expect_unchanged(after_fourth, stats_after_fourth, "failed check");
    }

    // A release action whose segment bytes or layout serial differ does not run.
    {
        const auto       before_kept = codec.kept_streams();
        const ScopeStats before_stats = codec.scope_stats();
        const auto       end_after_4 = terminal_pub(pubs.back(), 50);
        PubWrite         write(b, end_after_4, head_id_of(b, run_id));
        Stage            stage = b.v3.layout().begin_stage();
        WritePlan        plan = codec.plan_publication(stage, b.v3.layout(), write.write());
        ASSERT_EQ(plan.segments.size(), 1u);
        ASSERT_NE(plan.segments.front().kept, nullptr);
        EXPECT_TRUE(plan.segments.front().kept->made_for(plan.segments.front().segment, b.v3.layout().serial()));
        Segment changed = plan.segments.front().segment;
        changed.body.back() = static_cast<char>(changed.body.back() ^ 0x01);
        EXPECT_FALSE(plan.segments.front().kept->made_for(changed, b.v3.layout().serial()));
        EXPECT_FALSE(plan.segments.front().kept->made_for(plan.segments.front().segment, b.v3.layout().serial() + 1));

        plan.segments.front().segment.body.back() = static_cast<char>(plan.segments.front().segment.body.back() ^ 0x01);
        MemoryV3Codec::apply_write_plan(stage, plan);
        commit_stage(stage);
        expect_unchanged(before_kept, before_stats, "tampered segment bytes");
    }
}

TEST(MemoryV3LiveScopeFaults, TerminalPublicationThrowAtAnyFaultStepLeavesEntryAndCountersUnchanged) {
    std::set<std::uint8_t> fired_steps;
    for (const std::uint64_t k : {1u, 2u}) {
        for (const FaultStep step : kFaultSteps) {
            SCOPED_TRACE("K=" + std::to_string(k) + " step " + std::to_string(static_cast<int>(step)));
            Both              b(k);
            Both              control(k);
            const std::string run_id = "run-term-fault";
            const auto        first = first_pub(run_id, solo_budget(), 10);
            (void)write_measured(b, first);
            (void)write_measured(control, first);

            auto end = terminal_pub(first, 20);
            attach_initial_lineage(end);

            const MemoryV3Codec&          codec = b.v3.codec();
            const std::vector<KeptStream> kept_before = codec.kept_streams();
            const ScopeStats              stats_before = codec.scope_stats();
            ASSERT_EQ(stats_before.kept_streams, 1u);
            ASSERT_GT(stats_before.kept_bytes, 0u);
            ASSERT_EQ(stats_before.released, 0u);
            const std::string layout_before = b.v3.layout().describe();

            bool fired = false;
            bool committed_it = false;
            b.v3.layout().set_fault_hook([&](FaultStep at) {
                if (!fired && at == step) {
                    fired = true;
                    throw FaultInjected();
                }
            });
            try {
                Stage stage = stage_of(b, codec, end, head_id_of(b, run_id));
                if (stage.check().ok()) committed_it = stage.commit();
            } catch (const FaultInjected&) {
            }
            b.v3.layout().set_fault_hook({});

            ASSERT_TRUE(fired);
            fired_steps.insert(static_cast<std::uint8_t>(step));
            EXPECT_FALSE(committed_it);
            EXPECT_TRUE(same_kept(kept_before, codec.kept_streams()));
            const ScopeStats stats_after_fault = codec.scope_stats();
            EXPECT_EQ(stats_after_fault.released, 0u);
            EXPECT_EQ(stats_after_fault.kept_streams, stats_before.kept_streams);
            EXPECT_EQ(stats_after_fault.kept_bytes, stats_before.kept_bytes);
            EXPECT_EQ(stats_after_fault.evicted, stats_before.evicted);
            EXPECT_TRUE(layout_before == b.v3.layout().describe());

            (void)write_measured(b, end);
            (void)write_measured(control, end);
            EXPECT_EQ(codec.scope_stats().released, 1u);
            const auto run_ord = run_ordinal_of(b, run_id);
            ASSERT_TRUE(run_ord.has_value());
            for (const KeptStream& entry : codec.kept_streams()) {
                EXPECT_NE(entry.stream, (StreamId{StreamKind::Run, *run_ord}));
            }
            EXPECT_TRUE(b.v3.layout().describe() == control.v3.layout().describe());
        }
    }
    for (const FaultStep step : kFaultSteps) {
        EXPECT_EQ(fired_steps.count(static_cast<std::uint8_t>(step)), 1u)
            << "no terminal write reached the fault step " << static_cast<int>(step);
    }
}

TEST_P(MemoryV3LiveScope, EndedRunReadsBuildColdAndEqualStorageThatKeepsEverything) {
    const std::uint64_t k = GetParam();
    Both                ended(k);
    Both                keeps_all(k, kOwner, KeptScopeOptions{.budget_bytes = std::numeric_limits<std::size_t>::max()});
    const std::string   run_id = "run-ended";

    auto first = first_pub(run_id, solo_budget(), 10);
    (void)write_measured(ended, first);
    ASSERT_EQ(step_publish(keeps_all, "first", first), ProgramTransitionPublishResult::Published);

    auto prev = first;
    for (std::uint64_t n = 2; n <= 2 * k + 2; ++n) {
        auto next = with_run_data(next_pub(prev, 10 * static_cast<std::int64_t>(n)),
                                  [&](ProgramRunRecordData& data) { data.event_sequence = n; });
        next.events = {make_event(run_id, n, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()},
                                  10 * static_cast<std::int64_t>(n))};
        if (n == 2) next.commands = {command_for(run_id, 1)};
        (void)write_measured(ended, next);
        ASSERT_EQ(step_publish(keeps_all, "inc " + std::to_string(n), next), ProgramTransitionPublishResult::Published);
        prev = std::move(next);
    }

    const auto end = terminal_pub(prev, 5000);
    ASSERT_EQ(step_publish(keeps_all, "end", end), ProgramTransitionPublishResult::Published);
    const auto keep_ord = run_ordinal_of(keeps_all, run_id);
    ASSERT_TRUE(keep_ord.has_value());
    bool keep_has_run = false;
    for (const KeptStream& entry : keeps_all.v3.codec().kept_streams()) {
        if (entry.stream == (StreamId{StreamKind::Run, *keep_ord})) keep_has_run = true;
    }
    EXPECT_TRUE(keep_has_run);

    const Delta end_write = write_measured(ended, end);
    EXPECT_EQ(end_write.checks, 0u);
    EXPECT_EQ(end_write.cold, 0u);
    EXPECT_EQ(stats_of(ended).released, 1u);
    const auto end_ord = run_ordinal_of(ended, run_id);
    ASSERT_TRUE(end_ord.has_value());
    for (const KeptStream& entry : ended.v3.codec().kept_streams()) {
        EXPECT_NE(entry.stream, (StreamId{StreamKind::Run, *end_ord}));
    }

    // First head read of the ended run builds its scope cold and answers identically to keeps_all.
    const ScopeStats before_end_read = stats_of(ended);
    const auto       got_run = MemoryV3Reader(ended.v3).run(ended.owner, run_id);
    const Delta      end_read = delta_of(before_end_read, stats_of(ended));
    const ScopeStats before_keep_read = stats_of(keeps_all);
    const auto       want_run = MemoryV3Reader(keeps_all.v3).run(keeps_all.owner, run_id);
    const Delta      keep_read = delta_of(before_keep_read, stats_of(keeps_all));
    EXPECT_EQ(end_read.kept, 0u);
    EXPECT_GE(end_read.cold, 1u);
    EXPECT_GT(end_read.checks, 0u);
    EXPECT_GE(keep_read.kept, 1u);
    EXPECT_EQ(keep_read.cold, 0u);
    same(got_run, want_run, "ended run head read");

    // Compare all public and validator reads against keeps_all starting with no kept scopes.
    ended.v3.codec().drop_kept_scopes();
    test_support::Differences diffs;
    const auto                subjects = subjects_of_both(keeps_all);
    test_support::compare_public_reads(keeps_all.store, ended.v3, subjects, diffs);
    test_support::compare_validator_reads(keeps_all.store, ended.v3, subjects, diffs);
    EXPECT_TRUE(diffs.empty()) << (diffs.empty() ? "" : diffs.front());

    const auto got_stream = ended.v3.codec().replay_run_stream(ended.v3.layout(), *end_ord);
    const auto want_stream = keeps_all.v3.codec().replay_run_stream(keeps_all.v3.layout(), *keep_ord);
    ASSERT_EQ(got_stream.size(), want_stream.size());
    for (std::size_t i = 0; i < got_stream.size(); ++i) {
        EXPECT_EQ(got_stream[i].run().serialize_canonical(), want_stream[i].run().serialize_canonical());
        EXPECT_EQ(got_stream[i].journal().serialize_canonical(), want_stream[i].journal().serialize_canonical());
    }
}

TEST_P(MemoryV3LiveScope, InterruptedRunKeepsItsEntryAndContinuesFromKeptState) {
    const std::uint64_t k = GetParam();
    Both                b(k);
    Both                control(k);
    const std::string   run_id = "run-int";

    const auto start = first_pub(run_id, solo_budget(), 10);
    (void)write_measured(b, start);
    ASSERT_EQ(control.store.compare_publish_execution_sync(kOwner, "", 1, start, std::nullopt, std::nullopt),
              ProgramTransitionPublishResult::Published);

    const auto  paused = interrupted_effect_pub(start, 20);
    const Delta pause_write = write_measured(b, paused);
    ASSERT_EQ(control.store.compare_publish_execution_sync(kOwner, start.journal_record.id, 1, paused, std::nullopt,
                                                           std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(pause_write.kept, 1u);
    EXPECT_EQ(pause_write.cold, 0u);
    EXPECT_EQ(stats_of(b).released, 0u);
    const KeptStream kept_paused = kept_of_run(b, run_id);
    EXPECT_EQ(kept_paused.head_sequence, 2u);
    EXPECT_EQ(kept_paused.head_id, paused.journal_record.id);
    EXPECT_EQ(stats_of(b).kept_streams, 1u);
    EXPECT_EQ(stats_of(b).kept_bytes, kept_paused.byte_size());
    EXPECT_GT(stats_of(b).kept_bytes, 0u);

    // Resume from Interrupted -> Running (attempt 2), keeping the entry, then continue and end Completed.
    const auto pending = *paused.run_record.pending_effect();
    const auto consumed =
        pending.submit(pending.call_id(), pending.effect_id(), json{{"result", "recorded"}}, 30).value;
    const auto cp = checkpoint_of(run_id);
    auto       res_journal = ProgramJournalRecord::create({paused.journal_record.id, run_id, digest('1'), digest('2'),
                                                           paused.journal_record.sequence + 1,
                                                           {"root", ContinuationState::Running, 2}, solo_budget(), {}, cp, 30});
    ProgramRunRecordData res_data = copy_run_record_data(paused.run_record);
    res_data.continuation = res_journal.continuation;
    res_data.remaining_budget = res_journal.remaining_budget;
    res_data.exact_checkpoint = cp;
    res_data.pending_effect = consumed;
    res_data.terminal_result.reset();
    res_data.journal_head = res_journal.id;
    res_data.event_sequence = paused.run_record.event_sequence() + 1;
    res_data.updated_at_ms = 30;
    const auto res_ev_seq = res_data.event_sequence;
    const ProgramTransitionPublication resumed{
        ProgramRunRecord::create(std::move(res_data)), std::move(res_journal),
        {make_event(run_id, res_ev_seq, ProgramEventKind::Started, ProgramStartedEvent{solo_budget()}, 30, 2)}, {}};
    const Delta resume_write = write_measured(b, resumed);
    ASSERT_EQ(control.store.compare_publish_execution_sync(kOwner, paused.journal_record.id, 1, resumed, std::nullopt,
                                                           std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(resume_write.kept, 1u);
    EXPECT_EQ(resume_write.cold, 0u);
    EXPECT_EQ(resume_write.checks, 0u);
    EXPECT_EQ(stats_of(b).released, 0u);
    EXPECT_EQ(kept_of_run(b, run_id).head_id, resumed.journal_record.id);

    const auto  running_again = next_pub(resumed, 40);
    const Delta cont_write = write_measured(b, running_again);
    ASSERT_EQ(control.store.compare_publish_execution_sync(kOwner, resumed.journal_record.id, 1, running_again,
                                                           std::nullopt, std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(cont_write.kept, 1u);
    EXPECT_EQ(cont_write.cold, 0u);
    EXPECT_EQ(cont_write.checks, 0u);
    EXPECT_EQ(stats_of(b).released, 0u);
    EXPECT_EQ(kept_of_run(b, run_id).head_id, running_again.journal_record.id);

    auto end_journal = ProgramJournalRecord::create({running_again.journal_record.id, run_id, digest('1'), digest('2'),
                                                     running_again.journal_record.sequence + 1,
                                                     {"root", ContinuationState::Completed, 2}, solo_budget(), {}, cp, 50});
    ProgramResultData end_res_data;
    end_res_data.status = ProgramTerminalStatus::Completed;
    end_res_data.run_id = run_id;
    end_res_data.program_version_id = digest('1');
    end_res_data.bundle_id = digest('2');
    end_res_data.attempt = 2;
    end_res_data.output = {{"ok", true}};
    end_res_data.remaining_budget = solo_budget();
    end_res_data.checkpoint = cp;
    ProgramRunRecordData end_data = copy_run_record_data(running_again.run_record);
    end_data.continuation = end_journal.continuation;
    end_data.exact_checkpoint = cp;
    end_data.terminal_result = ProgramResult::create(std::move(end_res_data));
    end_data.journal_head = end_journal.id;
    end_data.event_sequence = running_again.run_record.event_sequence() + 1;
    end_data.updated_at_ms = 50;
    const auto end_ev_seq = end_data.event_sequence;
    const ProgramTransitionPublication completed{
        ProgramRunRecord::create(std::move(end_data)), std::move(end_journal),
        {make_event(run_id, end_ev_seq, ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Completed},
                    50, 2)},
        {}};
    const Delta complete_write = write_measured(b, completed);
    ASSERT_EQ(control.store.compare_publish_execution_sync(kOwner, running_again.journal_record.id, 1, completed,
                                                           std::nullopt, std::nullopt),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(complete_write.kept, 1u);
    EXPECT_EQ(complete_write.cold, 0u);
    EXPECT_EQ(complete_write.checks, 0u);
    EXPECT_EQ(stats_of(b).released, 1u);
    EXPECT_EQ(stats_of(b).kept_streams, 0u);
    EXPECT_EQ(stats_of(b).kept_bytes, 0u);
    EXPECT_TRUE(b.v3.codec().kept_streams().empty());
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

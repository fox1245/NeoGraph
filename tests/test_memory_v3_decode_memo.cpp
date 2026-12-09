// The codec's memo of typed command journal entries, on the reads of the v3 layout: a parent's join, which every child
// reads with the parent's head, is decoded once; the shared scripts read the same with the memo off as with it on.

#include "fixtures/memory_v3_reads_fixtures.h"

#include "memory_transition_store_shadow.h"
#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

// The memo state the codecs made in its scope take; the one before is restored after.
struct DefaultDecodeMemo {
    bool saved;
    explicit DefaultDecodeMemo(bool enabled) : saved(MemoryV3Codec::default_decode_memo_for_testing()) {
        MemoryV3Codec::set_default_decode_memo_for_testing(enabled);
    }
    ~DefaultDecodeMemo() { MemoryV3Codec::set_default_decode_memo_for_testing(saved); }
    DefaultDecodeMemo(const DefaultDecodeMemo&)            = delete;
    DefaultDecodeMemo& operator=(const DefaultDecodeMemo&) = delete;
};

struct HooksGuard {
    BothHooks saved;
    HooksGuard() : saved(both_hooks()) {}
    ~HooksGuard() { both_hooks() = saved; }
    HooksGuard(const HooksGuard&)            = delete;
    HooksGuard& operator=(const HooksGuard&) = delete;
};

// The pending join of a parent that spawns `children`, its first command.
ProgramJavaScriptCommandJournalEntry parent_join(std::size_t children) {
    std::vector<JavaScriptCommand> members;
    for (std::size_t i = 0; i < children; ++i) {
        members.push_back(JavaScriptCommand::spawn("journal:spawn-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest('2'), 1, JavaScriptCommand::join("journal:join", "all", std::move(members)), std::nullopt,
        std::nullopt});
}

struct FanOut {
    std::uint64_t join_builds = 0;
    std::uint64_t memo_hits   = 0;
};

// A parent publishes its join and its children are spawned one by one; after each spawn the child reads its parent's
// run and command publication heads. Counts the typed builds of the join from the publication that holds it on.
FanOut fan_out(std::size_t children, std::size_t head_reads_per_child) {
    Both b(2);
    const auto parent = first_pub("par-1", parent_budget(), 10);
    step_publish(b, "first publication of the parent", parent);
    auto       joined = next_pub(parent, 20);
    const auto join   = parent_join(children);
    joined.commands   = {join};
    record_v3::reset_typed_command_entry_builds_for_testing();
    step_publish(b, "the parent's join", joined);
    for (std::size_t i = 0; i < children; ++i) {
        const std::string child = "child-" + std::to_string(i);
        auto spawned = first_pub(child, leaf_grant(), static_cast<std::int64_t>(30 + i), "par-1", 1);
        spawned.child_relations        = ProgramChildRelationPart{};
        spawned.child_relations->spawn = ProgramChildRelationSpawn{
            "par-1", 1, child_record(child, leaf_grant(), "par-1", 1, ProgramChildState::Dispatched)};
        step_publish(b, child + " spawned", spawned);
        const MemoryV3Reader reader(b.v3);
        for (std::size_t r = 0; r < head_reads_per_child; ++r) {
            const auto command = reader.command_publication_head(kOwner, "par-1");
            EXPECT_TRUE(command.has_value());
            EXPECT_TRUE(reader.run_publication_head(kOwner, "par-1").has_value());
        }
    }
    return FanOut{record_v3::typed_command_entry_builds_for_testing(join.id()),
                  b.v3.codec().decode_memo_stats_for_testing().hits};
}

TEST(MemoryV3DecodeMemo, AParentsJoinIsDecodedOnceHoweverOftenItsChildrenReadTheParentsHead) {
    constexpr std::size_t kChildren        = 3;
    constexpr std::size_t kReadsPerChild   = 2;
    FanOut                without;
    {
        const DefaultDecodeMemo off(false);
        without = fan_out(kChildren, kReadsPerChild);
    }
    FanOut with;
    {
        const DefaultDecodeMemo on(true);
        with = fan_out(kChildren, kReadsPerChild);
    }
    RecordProperty("join_builds_without_memo", std::to_string(without.join_builds));
    RecordProperty("join_builds_with_memo", std::to_string(with.join_builds));
    EXPECT_GT(without.join_builds, kChildren * kReadsPerChild) << "without the memo every read of the head builds it";
    EXPECT_EQ(without.memo_hits, 0U);
    EXPECT_EQ(with.join_builds, 1U);
    EXPECT_GE(with.memo_hits, without.join_builds - 1) << "every later decode of the join was answered by the memo";
}

TEST(MemoryV3DecodeMemo, ACodecWithoutAKeptBudgetHoldsNothing) {
    const DefaultDecodeMemo on(true);
    Both b(2, kOwner, KeptScopeOptions{0});
    const auto parent = first_pub("par-1", parent_budget(), 10);
    step_publish(b, "first publication of the parent", parent);
    auto joined     = next_pub(parent, 20);
    joined.commands = {parent_join(2)};
    step_publish(b, "the parent's join", joined);
    const auto stats = b.v3.codec().decode_memo_stats_for_testing();
    EXPECT_EQ(stats.entries, 0U);
    EXPECT_EQ(stats.hits, 0U);
}

// A pending join of `children` spawns whose source site ends in `tag`: joins of different tags have stored bytes of one
// length, and so one charge.
ProgramJavaScriptCommandJournalEntry tagged_parent_join(char tag, std::size_t children = 4) {
    std::vector<JavaScriptCommand> members;
    for (std::size_t i = 0; i < children; ++i) {
        members.push_back(JavaScriptCommand::spawn("journal:spawn-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest('2'), 1, JavaScriptCommand::join(std::string("journal:join-") + tag, "all", std::move(members)),
        std::nullopt, std::nullopt});
}

// The run `run` publishes a first publication and then `join`; the pair reads every head after each step.
void publish_join(Both& b, const std::string& run, const ProgramJavaScriptCommandJournalEntry& join) {
    const auto parent = first_pub(run, parent_budget(), 10);
    step_publish(b, "first publication of " + run, parent);
    auto joined     = next_pub(parent, 20);
    joined.commands = {join};
    step_publish(b, "the join of " + run, joined);
}

// The bytes the memo is charged for one tagged join, on a codec with room for everything.
std::size_t charge_of_one_join() {
    Both b(2, kOwner, kFixtureKeptScopes);
    publish_join(b, "par-probe", tagged_parent_join('p'));
    const auto stats = b.v3.codec().decode_memo_stats_for_testing();
    EXPECT_EQ(stats.entries, 1U) << "the probe's memo holds its join";
    return stats.bytes;
}

TEST(MemoryV3DecodeMemo, ACodecWithAKeptBudgetAndNoMemoBudgetKeepsFramesAndHoldsNoEntry) {
    const DefaultDecodeMemo on(true);
    Both b(2, kOwner, KeptScopeOptions{kFixtureKeptScopes.budget_bytes, 0});
    publish_join(b, "par-1", tagged_parent_join('a'));
    EXPECT_GT(b.v3.codec().scope_stats().kept_streams, 0U) << "the kept table keeps frames";
    const auto stats = b.v3.codec().decode_memo_stats_for_testing();
    EXPECT_EQ(stats.entries, 0U);
    EXPECT_EQ(stats.built, 0U);
    EXPECT_EQ(stats.digests, 0U) << "a memo without a budget computes no key";
}

// Each budget bounds its own part: a memo with room for one join holds one beside a kept table that keeps the frames of
// both runs, and a memo with room for both holds both beside a kept table without a budget.
TEST(MemoryV3DecodeMemo, TheKeptBudgetAndTheMemoBudgetEachBoundTheirOwnPart) {
    const DefaultDecodeMemo on(true);
    const std::size_t       charge = charge_of_one_join();
    ASSERT_GT(charge, 0U);
    {
        const std::size_t memo_budget = charge + charge - 1;
        Both b(2, kOwner, KeptScopeOptions{kFixtureKeptScopes.budget_bytes, memo_budget});
        publish_join(b, "par-a", tagged_parent_join('a'));
        publish_join(b, "par-b", tagged_parent_join('b'));
        const auto memo = b.v3.codec().decode_memo_stats_for_testing();
        EXPECT_EQ(memo.entries, 1U);
        EXPECT_LE(memo.bytes, memo_budget);
        EXPECT_GE(memo.evicted, 1U);
        const ScopeStats kept = b.v3.codec().scope_stats();
        EXPECT_GE(kept.kept_streams, 2U) << "the kept table keeps the frames of both runs";
        EXPECT_LE(kept.kept_bytes, kFixtureKeptScopes.budget_bytes);
    }
    {
        Both b(2, kOwner, KeptScopeOptions{0, kFixtureKeptScopes.decode_memo_budget_bytes});
        publish_join(b, "par-a", tagged_parent_join('a'));
        publish_join(b, "par-b", tagged_parent_join('b'));
        EXPECT_EQ(b.v3.codec().decode_memo_stats_for_testing().entries, 2U);
        EXPECT_EQ(b.v3.codec().scope_stats().kept_streams, 0U);
    }
}

TEST(MemoryV3DecodeMemo, TheInMemoryStoreGivesItsCodecTheMemoBudgetOfItsConfiguration) {
    auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
    const KeptScopeOptions scopes   = InMemoryStoreShadowAccess::storage(store).codec().kept_scope_options();
    const auto             declared = static_cast<std::size_t>(record_v3::schema_data().configuration.kept_scopes_budget_bytes);
    EXPECT_EQ(scopes.budget_bytes, declared);
    EXPECT_EQ(scopes.decode_memo_budget_bytes, declared);
}

// Reads on several threads share one codec's memo while it lets entries go for its budget: every read gives the join of
// its run, and the memo stays within its budget.
TEST(MemoryV3DecodeMemo, ReadsOnSeveralThreadsShareOneMemoWithinItsBudget) {
    const DefaultDecodeMemo on(true);
    const std::size_t       charge = charge_of_one_join();
    ASSERT_GT(charge, 0U);
    const std::size_t budget = 2 * charge + charge - 1;  // room for two of the three joins
    Both              b(2, kOwner, KeptScopeOptions{kFixtureKeptScopes.budget_bytes, budget});
    const std::array<std::string, 3> runs{"par-a", "par-b", "par-c"};
    std::array<std::string, 3>       joins;
    for (std::size_t i = 0; i < runs.size(); ++i) {
        const auto join = tagged_parent_join(static_cast<char>('a' + i));
        joins[i]        = join.serialize_canonical();
        publish_join(b, runs[i], join);
    }
    ASSERT_FALSE(HasFailure());

    constexpr std::size_t    kThreads        = 8;
    constexpr std::size_t    kReadsPerThread = 200;
    std::atomic<std::size_t> wrong{0};
    std::atomic<std::size_t> refused{0};
    {
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                const MemoryV3Reader reader(b.v3);
                for (std::size_t r = 0; r < kReadsPerThread; ++r) {
                    const std::size_t i = (t + r / 2) % runs.size();  // each run twice in a row
                    try {
                        const auto head = reader.command_publication_head(kOwner, runs[i]);
                        if (!head || !head->latest_command || head->latest_command->serialize_canonical() != joins[i]) {
                            wrong.fetch_add(1);
                        }
                    } catch (const std::exception&) {
                        refused.fetch_add(1);
                    }
                }
            });
        }
        for (std::thread& thread : threads) thread.join();
    }
    EXPECT_EQ(wrong.load(), 0U);
    EXPECT_EQ(refused.load(), 0U);
    const auto stats = b.v3.codec().decode_memo_stats_for_testing();
    EXPECT_LE(stats.bytes, budget);
    EXPECT_LE(stats.entries, 2U);
    EXPECT_GT(stats.hits, 0U);
    EXPECT_GT(stats.evicted, 0U);
}

// The scripts of the reads differential, with the memo off (the reads differential runs them with it on). Each step
// compares every read of the layout with the in-memory store's own answer.
class MemoryV3DecodeMemoDifferential : public ::testing::TestWithParam<std::uint64_t> {};
INSTANTIATE_TEST_SUITE_P(FrameSizes, MemoryV3DecodeMemoDifferential, ::testing::Values(1u, 2u, 8u),
                         [](const ::testing::TestParamInfo<std::uint64_t>& info) {
                             return "K" + std::to_string(info.param);
                         });

TEST_P(MemoryV3DecodeMemoDifferential, EveryScriptReadsTheSameWithTheMemoOffAndOn) {
    for (const bool enabled : {false, true}) {
        const DefaultDecodeMemo state(enabled);
        const HooksGuard        hooks;
        std::uint64_t           hits = 0;
        both_hooks().on_step = [&](Both& b, const std::string&) {
            hits = std::max(hits, b.v3.codec().decode_memo_stats_for_testing().hits);
        };
        for (const DifferentialScript& script : differential_scripts()) {
            SCOPED_TRACE(std::string(script.name) + (enabled ? " (memo on)" : " (memo off)"));
            std::unique_ptr<ScopedSimulatedClock> clock;
            if (script.needs_simulated_clock) clock = std::make_unique<ScopedSimulatedClock>();
            script.run(GetParam());
        }
        if (enabled) {
            EXPECT_GT(hits, 0U) << "the scripts read a command entry the memo answered";
        } else {
            EXPECT_EQ(hits, 0U);
        }
    }
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

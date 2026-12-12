// End-to-end characterization of the task graph expansion scheduler.
//
// These tests pin the behavior of ExpandTaskGraph that later work builds on: dispatch in
// waves, a barrier per chunk, settlement in launch order, the failure policies, and the
// durable per-task record. They observe the scheduler only through the fragment store, as a
// host would: every compare-and-swap of the record is logged as the task transition it makes.

#include "program_expansion_nodes.h"
#include "program_run_watches.h"
#include "fixtures/unique_temp_dir.h"
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
#include <neograph/program/postgres_store.h>
#include <neograph/program/postgres_transition_store.h>
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT
#include <neograph/graph/postgres_checkpoint.h>
#endif
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT
#include <neograph/graph/sqlite_checkpoint.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#endif
#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) && defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT)
#include "fixtures/tool_effect_ledger.h"
#include <neograph/sqlite_runtime_stores.h>
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

const char* expansion_postgres_test_url() noexcept {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    return (url && *url) ? url : nullptr;
}

using neograph::json;
using neograph::program::test_support::TransitionStoreHandle;
using namespace neograph::graph;
using namespace neograph::program;
using namespace neograph::program_test;

using namespace neograph::program_test::expansion;

}  // namespace

TEST(TaskGraphExpansionCharacterization, ADependencyChainRunsOneTaskPerChunkInOrder) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "ok/v1"), task("b", "ok/v1", {"a"}),
                                        task("c", "ok/v1", {"b"})}));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:completed:1", "b:active:1", "b:completed:1",
                                  "c:active:1", "c:completed:1", "terminal"}));
    ASSERT_TRUE(run.record.has_value());
    // publish, an Active and a settled write per task, and the terminal write
    EXPECT_EQ(run.record->revision, 8U);
    EXPECT_TRUE(run.record->terminal);
    EXPECT_EQ(run.result.remaining_budget().max_dynamic_compiles, 0U);
}

TEST(TaskGraphExpansionCharacterization, IndependentTasksShareAChunkUpToTheConcurrencyWidth) {
    ExpansionHarness h;
    h.reset_observations();
    gate_target.store(2);
    const auto run = h.run(proposal_of({task("a", "gate/v1"), task("b", "gate/v1")}),
                           RunOptions{.concurrency = 2});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    // Both are Active before either settles: one chunk of two, then settlement in launch order.
    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "a:completed:1", "b:completed:1",
                                  "terminal"}));
    EXPECT_EQ(gate_peak.load(), 2);
}

TEST(TaskGraphExpansionCharacterization, WidthOneRunsIndependentTasksInSeparateChunks) {
    ExpansionHarness h;
    h.reset_observations();
    gate_target.store(1);
    const auto run = h.run(proposal_of({task("a", "gate/v1"), task("b", "gate/v1")}),
                           RunOptions{.concurrency = 1});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:completed:1", "b:active:1", "b:completed:1",
                                  "terminal"}));
    EXPECT_EQ(gate_peak.load(), 1);
}

TEST(TaskGraphExpansionCharacterization, ATaskReadyMidChunkWaitsForTheWholeChunk) {
    // a is slow, b is quick, c needs only b. c is ready as soon as b settles in the model, but
    // the scheduler takes a snapshot of ready tasks and waits for the whole chunk.
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "slow/v1"), task("b", "ok/v1"),
                                        task("c", "ok/v1", {"b"})}),
                           RunOptions{.concurrency = 2});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "a:completed:1", "b:completed:1",
                                  "c:active:1", "c:completed:1", "terminal"}));
    const auto log = node_log_copy();
    const auto slow_end = std::find(log.begin(), log.end(), "slow:end");
    ASSERT_NE(slow_end, log.end());
    // c's echo starts after the slow task ended; b's echo ended before it.
    EXPECT_EQ(std::count(log.begin(), slow_end, "echo:end"), 1);
    EXPECT_EQ(std::count(slow_end, log.end(), "echo:start"), 1);
}

TEST(TaskGraphExpansionCharacterization, SettlementFollowsLaunchOrderNotCompletionOrder) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "slow/v1"), task("b", "ok/v1")}),
                           RunOptions{.concurrency = 2});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed);
    const auto log = node_log_copy();
    const auto echo_end = std::find(log.begin(), log.end(), "echo:end");
    const auto slow_end = std::find(log.begin(), log.end(), "slow:end");
    ASSERT_NE(echo_end, log.end());
    ASSERT_NE(slow_end, log.end());
    EXPECT_LT(echo_end, slow_end);  // b finished first ...
    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "a:completed:1", "b:completed:1",
                                  "terminal"}));  // ... and is still settled second
}

TEST(TaskGraphExpansionCharacterization, DispatchOrderIsCanonicalWhateverTheDeclarationOrder) {
    ExpansionHarness first;
    first.reset_observations();
    const auto forward = first.run(proposal_of({task("a", "ok/v1"), task("b", "ok/v1"),
                                                task("c", "ok/v1", {"a"})}));
    ExpansionHarness second;
    second.reset_observations();
    const auto reversed = second.run(proposal_of({task("c", "ok/v1", {"a"}), task("b", "ok/v1"),
                                                  task("a", "ok/v1")}));

    ASSERT_EQ(forward.result.status(), ProgramTerminalStatus::Completed);
    ASSERT_EQ(reversed.result.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(forward.events, reversed.events);
    EXPECT_EQ(forward.events, (Events{"a:active:1", "a:completed:1", "b:active:1", "b:completed:1",
                                      "c:active:1", "c:completed:1", "terminal"}));
    ASSERT_TRUE(forward.record.has_value());
    ASSERT_TRUE(reversed.record.has_value());
    // The fragment id also binds the parent run; the proposal identity does not.
    EXPECT_EQ(forward.record->fragment.proposal_hash(), reversed.record->fragment.proposal_hash());
}

TEST(TaskGraphExpansionCharacterization, FailFastCancelsEveryTaskThatHasNotStarted) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "fail/v1"), task("b", "ok/v1"),
                                        task("c", "ok/v1", {"a"})}),
                           RunOptions{.failure_policy = "fail_fast"});

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(run.result.failure().has_value());
    EXPECT_EQ(run.result.failure()->code, "P_TASK_FAILED");
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:failed:1", "b:cancelled:0", "c:cancelled:0",
                                  "terminal"}));
    ASSERT_TRUE(run.record.has_value());
    EXPECT_EQ((*run.record->tasks[1].failure)["code"], "P_TASK_FAIL_FAST");
    EXPECT_EQ(run.record->tasks[1].attempt, 0U);
}

TEST(TaskGraphExpansionCharacterization, CollectFailsOnlyTheDependentsOfAFailedTask) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "fail/v1"), task("b", "ok/v1"),
                                        task("c", "ok/v1", {"a"}), task("d", "ok/v1", {"b"})}));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    // b runs in the same snapshot as a; c is failed by the next scan; d still runs.
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:failed:1", "b:active:1", "b:completed:1",
                                  "c:failed:0", "d:active:1", "d:completed:1", "terminal"}));
    ASSERT_TRUE(run.record.has_value());
    const auto& c = run.record->tasks[2];
    EXPECT_EQ(c.task_id, "c");
    EXPECT_EQ(c.state, TaskGraphTaskState::Failed);
    EXPECT_EQ((*c.failure)["code"], "P_TASK_DEPENDENCY");
    EXPECT_TRUE(c.attempt_identity.empty());
}

TEST(TaskGraphExpansionCharacterization, EverySettledTaskKeepsAStableAttemptAndChildIdentity) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("a", "ok/v1"), task("b", "ok/v1", {"a"})}));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed);
    ASSERT_TRUE(run.record.has_value());
    for (const auto& record : run.record->tasks) {
        EXPECT_EQ(record.attempt, 1U);
        EXPECT_EQ(record.attempt_identity, attempt_identity(run.fragment_id, record.task_id, 1));
        ASSERT_TRUE(record.child_run_id.has_value());
        EXPECT_TRUE(record.output.has_value());
    }
    EXPECT_NE(*run.record->tasks[0].child_run_id, *run.record->tasks[1].child_run_id);
}

TEST(TaskGraphExpansionCharacterization, ARunWithNoDependenciesBetweenTasksSettlesThemInPositionOrder) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("b", "ok/v1"), task("a", "ok/v1"), task("c", "ok/v1")}),
                           RunOptions{.concurrency = 4});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "c:active:1", "a:completed:1",
                                  "b:completed:1", "c:completed:1", "terminal"}));
}


// ---- Schema 2: literal inputs and attempts reach the running graph ----

namespace {

json with_literal(json task, const std::string& field, json value) {
    json literals = task.contains("literals") ? task["literals"] : json::array();
    literals.push_back(json{{"to", json{{"field", field}}}, {"value", std::move(value)}});
    task["literals"] = literals;
    return task;
}

}  // namespace

TEST(TaskGraphExpansionSchemaTwo, ALiteralReachesTheChildInputAndBeatsTheExpansionState) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({with_literal(task("a", "ok/v1"), "/item", "hello")}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    ASSERT_TRUE(run.record.has_value());
    EXPECT_EQ(run.record->fragment.schema_version(), 2U);
    ASSERT_EQ(run.record->fragment.tasks()[0].input_literals.size(), 1U);
    // The expansion state says "seed"; the literal is what the child read.
    EXPECT_EQ((*run.record->tasks[0].output)["channels"]["value"]["value"], "hello");
}

TEST(TaskGraphExpansionSchemaTwo, ABindingAndALiteralFillDifferentFieldsOfOneChild) {
    ExpansionHarness h;
    h.reset_observations();
    auto joined = with_literal(task("b", "join/v1", {"a"}), "/extra", json{{"note", "E"}});
    const auto run = h.run(proposal_of({with_literal(task("a", "ok/v1"), "/item", "A"), joined}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    ASSERT_TRUE(run.record.has_value());
    EXPECT_EQ((*run.record->tasks[1].output)["channels"]["value"]["value"],
              (json{{"item", "A"}, {"extra", json{{"note", "E"}}}}));
}

TEST(TaskGraphExpansionSchemaTwo, AHostThatSetsNoLiteralLimitRefusesLiteralsBeforeAnythingRuns) {
    ExpansionHarness h;
    h.reset_observations();
    h.fixture.expansion->limits.max_literal_bytes       = 0;
    h.fixture.expansion->limits.max_total_literal_bytes = 0;
    const auto run = h.run(proposal_of({with_literal(task("a", "ok/v1"), "/item", "hello")}, 2));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(run.result.failure().has_value());
    EXPECT_EQ(run.result.failure()->code, "P_EXPAND_REJECTED");
    EXPECT_EQ(run.result.failure()->witness["diagnostics"][0]["code"], "P_PROPOSAL_LITERAL_SIZE");
    EXPECT_FALSE(run.record.has_value());
    EXPECT_TRUE(run.events.empty());
}

TEST(TaskGraphExpansionSchemaTwo, EachAttemptGetsTheWholeBudgetWhileTheAggregateReservesAllOfThem) {
    ExpansionHarness h;
    h.reset_observations();
    json retried = task("a", "ok/v1");
    retried["max_attempts"] = 2;
    const auto run = h.run(proposal_of({retried, task("b", "ok/v1")}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    ASSERT_TRUE(run.record.has_value());
    const auto& tasks = run.record->fragment.tasks();
    EXPECT_EQ(tasks[0].max_attempts, 2U);
    EXPECT_EQ(tasks[0].requested_budget, (TaskGraphBudget{1000, 1, 1, 512}));
    EXPECT_EQ(tasks[0].reserved_budget, (TaskGraphBudget{2000, 2, 2, 1024}));
    EXPECT_EQ(run.record->fragment.aggregate_budget(), (TaskGraphBudget{3000, 3, 3, 1536}));
    // The child of the one attempt that ran was launched with the requested, not the reserved, budget.
    const auto& child_id = *run.record->tasks[0].child_run_id;
    ASSERT_TRUE(run.child_budgets.count(child_id) != 0);
    EXPECT_EQ(run.child_budgets.at(child_id).wall_time_ms, 1000U);
    EXPECT_EQ(run.child_budgets.at(child_id).model_tokens, 1U);
    EXPECT_EQ(run.child_budgets.at(child_id).monetary_microunits, 1U);
}

TEST(TaskGraphExpansionSchemaTwo, AnOutputIsHeldToTheBytesOfOneAttemptNotAllOfThem) {
    ExpansionHarness h;
    h.reset_observations();
    json retried = task("a", "ok/v1");
    retried["max_attempts"] = 3;
    retried["budget"]["output_bytes"] = 8;  // far less than the child's output
    const auto run = h.run(proposal_of({retried}, 2));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(run.record.has_value());
    ASSERT_TRUE(run.record->tasks[0].failure.has_value());
    EXPECT_EQ((*run.record->tasks[0].failure)["code"], "P_TASK_OUTPUT_BUDGET");
    EXPECT_EQ((*run.record->tasks[0].failure)["witness"]["reserved_output_bytes"], 8);
}

// ---- Retry of a task ----

namespace {

json retried_task(const std::string& id, const std::string& template_id, std::uint32_t attempts,
                  std::vector<std::string> dependencies = {}) {
    auto result            = task(id, template_id, std::move(dependencies));
    result["max_attempts"] = attempts;
    return result;
}

}  // namespace

TEST(TaskGraphExpansionRetry, ARetryableFailureIsTriedAgainWithANewAttemptAndChild) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(1);
    const auto run = h.run(proposal_of({retried_task("a", "flaky/v1", 2)}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    // Nothing is written as Failed for the first attempt: terminal states are absorbing.
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:active:2", "a:completed:2", "terminal"}));
    EXPECT_EQ(flaky_calls.load(), 2);
    ASSERT_TRUE(run.record.has_value());
    const auto& record = run.record->tasks[0];
    EXPECT_EQ(record.attempt, 2U);
    EXPECT_EQ(record.attempt_identity, attempt_identity(run.fragment_id, "a", 2));
    EXPECT_FALSE(record.failure.has_value());  // the outcome of attempt 2 replaced the old failure

    // The record of the retried attempt kept the failure of the first one, and its child.
    ASSERT_EQ(run.images.size(), 4U);
    const auto& first_active  = run.images[0].tasks[0];
    const auto& second_active = run.images[1].tasks[0];
    EXPECT_EQ(second_active.attempt, 2U);
    EXPECT_EQ(second_active.attempt_identity, attempt_identity(run.fragment_id, "a", 2));
    ASSERT_TRUE(second_active.failure.has_value());
    EXPECT_EQ((*second_active.failure)["code"], "NG.TaskFailed");
    EXPECT_EQ((*second_active.failure)["witness"]["node_failure"]["retryable"], true);
    EXPECT_FALSE(first_active.failure.has_value());
    // Each attempt is its own child run, derived from its attempt identity.
    ASSERT_TRUE(record.child_run_id.has_value());
    EXPECT_EQ(run.child_budgets.size(), 2U);
    EXPECT_TRUE(run.child_budgets.count(*record.child_run_id) != 0);
    if (second_active.child_run_id) EXPECT_NE(*second_active.child_run_id, *record.child_run_id);
    // Both children had the whole budget of one attempt; the aggregate reserved it twice.
    for (const auto& [id, granted] : run.child_budgets) {
        EXPECT_EQ(granted.wall_time_ms, 1000U);
        EXPECT_EQ(granted.model_tokens, 1U);
    }
    EXPECT_EQ(run.record->fragment.aggregate_budget(), (TaskGraphBudget{2000, 2, 2, 1024}));
}

TEST(TaskGraphExpansionRetry, ATaskThatKeepsFailingEndsFailedAfterItsLastAttempt) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(10);
    const auto run = h.run(proposal_of({retried_task("a", "flaky/v1", 2)}, 2));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:active:2", "a:failed:2", "terminal"}));
    EXPECT_EQ(flaky_calls.load(), 2);
    ASSERT_TRUE(run.result.failure().has_value());
    EXPECT_EQ(run.result.failure()->code, "P_TASK_FAILED");
    EXPECT_EQ(run.record->tasks[0].attempt, 2U);
}

TEST(TaskGraphExpansionRetry, AFailureTheClassifierDoesNotRetryIsNotRetried) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({retried_task("a", "logic/v1", 3)}, 2));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:failed:1", "terminal"}));
    EXPECT_EQ(logic_calls.load(), 1);
    EXPECT_EQ((*run.record->tasks[0].failure)["witness"]["node_failure"]["retryable"], false);
}

TEST(TaskGraphExpansionRetry, ATaskWithoutTheHintIsNotRetried) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(1);
    const auto run = h.run(proposal_of({task("a", "flaky/v1")}, 2));

    EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:failed:1", "terminal"}));
    EXPECT_EQ(flaky_calls.load(), 1);
}

TEST(TaskGraphExpansionRetry, ADependentWaitsForTheRetryInsteadOfFailing) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(1);
    const auto run = h.run(proposal_of({retried_task("a", "flaky/v1", 2), task("b", "ok/v1", {"a"})}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    EXPECT_EQ(run.events, (Events{"a:active:1", "a:active:2", "a:completed:2", "b:active:1",
                                  "b:completed:1", "terminal"}));
}

TEST(TaskGraphExpansionRetry, ARetryableFailureDoesNotTriggerFailFast) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(1);
    const auto run = h.run(proposal_of({retried_task("a", "flaky/v1", 2), task("c", "ok/v1")}, 2),
                           RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    // c ran in the first chunk beside the first attempt of a; a is dispatched again by the next scan.
    EXPECT_EQ(run.events, (Events{"a:active:1", "c:active:1", "c:completed:1", "a:active:2",
                                  "a:completed:2", "terminal"}));
}

TEST(TaskGraphExpansionRetry, EveryAttemptIdentityIsAPureFunctionOfTheFragmentTaskAndNumber) {
    ExpansionHarness h;
    h.reset_observations();
    flaky_failures_left.store(2);
    const auto run = h.run(proposal_of({retried_task("a", "flaky/v1", 3)}, 2));

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed);
    ASSERT_EQ(run.images.size(), 5U);
    std::set<std::string> identities;
    for (std::size_t index = 0; index < 3; ++index) {
        const auto& image = run.images[index].tasks[0];
        EXPECT_EQ(image.attempt, index + 1);
        EXPECT_EQ(image.attempt_identity, attempt_identity(run.fragment_id, "a", image.attempt));
        identities.insert(image.attempt_identity);
    }
    EXPECT_EQ(identities.size(), 3U);
    EXPECT_EQ(flaky_calls.load(), 3);
}

// ---- A task whose child pauses ----

namespace {

bool asks_to_reconcile(const ProgramResult& result) {
    const auto interrupt = result.interrupt();
    if (result.status() != ProgramTerminalStatus::Interrupted || !interrupt) return false;
    const auto& value = interrupt->value;
    return value.is_object() && value.contains("value") && value.at("value").is_object() &&
           value.at("value").value("kind", std::string()) == "tool_effect_reconciliation";
}

ProgramResult answer(ProgramRuntime& runtime, const ProgramChildRecord& child, json decision) {
    EXPECT_TRUE(child.terminal_result.has_value());
    EXPECT_TRUE(child.terminal_result->interrupt().has_value());
    EXPECT_TRUE(child.terminal_result->interrupt()->pending_input.has_value());
    return runtime
        .resume("tenant:runtime", child.child_run_id,
                ProgramResume{std::move(decision), "trace-expansion-answer", {},
                              child.terminal_result->interrupt()->pending_input->call_id()})
        .wait();
}

ProgramResult answer(ExpansionRuntime& fixture, const ProgramChildRecord& child, json decision) {
    return answer(*fixture.runtime, child, std::move(decision));
}

void wait_for_pause_wake(WakePausedParentWatch& wakes, ExpansionRuntime& fixture,
                         const std::string& parent_run_id) {
    using neograph::program::detail::WakePausedParentReason;
    ASSERT_TRUE(wakes.wait_for(parent_run_id, WakePausedParentReason::ChildNotFinal))
        << wakes.describe(fixture, parent_run_id);
}

ProgramResult wait_until_continued(ExpansionRuntime& fixture, ProgramRuntime& runtime,
                                   WakePausedParentWatch& wakes, AttemptFinishWatch& finished,
                                   const std::string& parent_run_id) {
    using neograph::program::detail::WakePausedParentReason;
    EXPECT_TRUE(wakes.wait_for(parent_run_id, WakePausedParentReason::Continued))
        << wakes.describe(fixture, parent_run_id);
    const auto stored = fixture.journal->load("tenant:runtime", parent_run_id);
    EXPECT_TRUE(stored.has_value());
    if (stored) {
        EXPECT_TRUE(finished.wait_for(parent_run_id, stored->continuation().attempt))
            << finished.describe();
    }
    return runtime.reconnect("tenant:runtime", parent_run_id).wait();
}

ProgramResult wait_until_continued(ExpansionRuntime& fixture, WakePausedParentWatch& wakes,
                                   AttemptFinishWatch& finished,
                                   const std::string& parent_run_id) {
    return wait_until_continued(fixture, *fixture.runtime, wakes, finished, parent_run_id);
}

std::vector<ProgramChildRelation> child_relations_of(ExpansionRuntime& fixture,
                                                     const std::string& parent_run_id) {
    return fixture.journal->load_child_relations("tenant:runtime", parent_run_id);
}

const TaskGraphTaskRecord& task_record(const TaskGraphFragmentRecord& record,
                                       std::string_view task_id) {
    for (const auto& task : record.tasks) {
        if (task.task_id == task_id) return task;
    }
    throw std::runtime_error("missing task record: " + std::string(task_id));
}

const ProgramChildRecord& child_row_of(const std::vector<ProgramChildRelation>& relations,
                                       std::string_view child_run_id) {
    for (const auto& relation : relations) {
        if (relation.child().child_run_id == child_run_id) return relation.child();
    }
    throw std::runtime_error("missing child relation row: " + std::string(child_run_id));
}

std::set<std::string> child_ids_from_witness(const json& witness) {
    std::set<std::string> ids;
    if (witness.is_object() && witness.contains("child_run_ids") &&
        witness["child_run_ids"].is_array()) {
        for (std::size_t i = 0; i < witness["child_run_ids"].size(); ++i) {
            ids.insert(witness["child_run_ids"][i].get<std::string>());
        }
    }
    return ids;
}

const ProgramChildRecord& child_for_item(const std::vector<ProgramChildRelation>& relations,
                                         const json& item) {
    const json expected{{"item", item}};
    for (const auto& relation : relations) {
        if (relation.child().invocation.input == expected) return relation.child();
    }
    throw std::runtime_error("missing child relation row for item: " + item.dump());
}

json map_entry(const ProgramRunRecord& record) {
    const auto settled = record.settled_branches();
    EXPECT_TRUE(settled.has_value());
    if (!settled || !settled->is_object()) {
        ADD_FAILURE() << "Expected settled_branches object on paused parent record";
        return json::object();
    }
    std::optional<json> found;
    std::size_t         matches = 0;
    for (const auto& [_, entry] : settled->items()) {
        if (entry.is_object() && entry.contains("claimed")) {
            found = entry;
            ++matches;
        }
    }
    EXPECT_EQ(matches, 1U) << settled->dump();
    return found.value_or(json::object());
}

}  // namespace

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) && defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT)
TEST(TaskGraphExpansionPause, AnUncertainEffectInATaskPausesTheExpansionAndSettlesOnce) {
    neograph::graph::test_support::UniqueTempDir temp_dir("neograph-expansion-ledger-");
    const auto ledger_path  = temp_dir.file("effects.ledger");
    const auto journal_path = temp_dir.file("effects.sqlite");

    neograph::test::tool_effects::LedgerTool tool(ledger_path, nullptr);
    expansion_ledger_tool = &tool;
    struct ResetLedgerTool {
        ~ResetLedgerTool() { expansion_ledger_tool = nullptr; }
    } reset_ledger_tool;

    auto broker = std::make_shared<neograph::SQLiteToolEffectBroker>(
        journal_path,
        std::vector<neograph::SQLiteToolExecutableBinding>{
            {&tool, neograph::test::tool_effects::kExecutable}});
    auto controller = std::make_shared<neograph::ToolExecutionController>();
    neograph::ToolExecutionPolicy widened;
    widened.concurrency = neograph::ToolConcurrency::Capacity;
    widened.capacity    = 16;
    widened.effect      = neograph::ToolEffectClass::ExternalWrite;
    controller->policies()->upsert("ledger", widened);

    ExpansionHarness h;
    h.reset_observations();
    h.fixture.core_tool_grant_resolver =
        [controller, broker](const ProgramCoreToolGrantContext& context)
        -> std::optional<ProgramCoreToolGrant> {
        ProgramCoreToolGrant grant;
        grant.owner_scope         = std::string(context.owner_scope);
        grant.program_version_id  = std::string(context.program_version_id);
        grant.run_id              = std::string(context.run_id);
        grant.operation_id        = std::string(context.operation_id);
        grant.attempt             = context.attempt;
        grant.grant_id            = "grant-" + std::string(context.run_id);
        grant.binding_fingerprint = std::string(context.binding_fingerprint);
        grant.gate = [](neograph::ToolCall, neograph::ToolGateContext)
            -> asio::awaitable<neograph::ToolDecision> {
            co_return neograph::ToolDecision::allow();
        };
        grant.controller    = controller;
        grant.effect_broker = broker;
        return grant;
    };
    h.fixture.runtime = h.fixture.make_runtime();

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto            run = h.run(proposal_of({task("a", "ledger/v1"), task("b", "ok/v1", {"a"})}),
                                      RunOptions{.concurrency = 1, .failure_policy = "fail_fast"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(run.result));
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    EXPECT_EQ(neograph::test::tool_effects::LedgerTool::count(ledger_path), 1);
    const auto rows = neograph::test::tool_effects::effect_rows(journal_path);
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_FALSE(rows[0].has_receipt);

    ASSERT_TRUE(run.record.has_value());
    EXPECT_FALSE(run.record->terminal);
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_b = task_record(*run.record, "b");
    EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
    ASSERT_TRUE(task_a.child_run_id.has_value());
    EXPECT_EQ(task_b.state, TaskGraphTaskState::Pending);

    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    ASSERT_EQ(relations.size(), 1U);
    const auto& child_a = child_row_of(relations, *task_a.child_run_id);
    ASSERT_TRUE(child_a.terminal_result.has_value());
    EXPECT_EQ(child_a.terminal_result->status(), ProgramTerminalStatus::Interrupted);

    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", run.result.run_id(),
            ProgramResume{json{{"decision", "reconciled"}}, "trace-parent-resume", {},
                          run.result.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{*task_a.child_run_id}));
    }

    const json receipt{
        {"status", std::string(neograph::to_string(neograph::ToolTerminalStatus::Succeeded))},
        {"effect_uncertain", false},
        {"retryable", false},
        {"output_truncated", false},
        {"exit_code", nullptr},
        {"signal_number", nullptr},
        {"error", ""},
        {"output", "reconciled-ledger"}};
    neograph::test::tool_effects::update_effect_field(journal_path, rows[0], "receipt",
                                                      receipt.dump());

    const auto child_resumed = answer(h.fixture, child_a, json{{"decision", "reconciled"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed)
        << child_resumed.serialize_canonical();
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();

    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    EXPECT_TRUE(final_record->terminal);
    EXPECT_EQ(task_record(*final_record, "b").state, TaskGraphTaskState::Completed);
    EXPECT_EQ(neograph::test::tool_effects::LedgerTool::count(ledger_path), 1);
    EXPECT_EQ(tool.executions.load(), 1);
}
#endif

TEST(TaskGraphExpansionPause, AnsweringThePausedChildContinuesTheExpansionToCompletion) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto run = h.run(
        proposal_of({retried_task("a", "reconcile/v1", 2), task("b", "ok/v1", {"a"})}, 2),
        RunOptions{.concurrency = 1, .failure_policy = "fail_fast"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(run.result));
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    EXPECT_EQ(run.events, (Events{"a:active:1"}));
    ASSERT_TRUE(run.record.has_value());
    EXPECT_FALSE(run.record->terminal);
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_b = task_record(*run.record, "b");
    EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_a.attempt, 1U);
    ASSERT_TRUE(task_a.child_run_id.has_value());
    EXPECT_FALSE(task_a.failure.has_value());
    EXPECT_EQ(task_b.state, TaskGraphTaskState::Pending);
    EXPECT_EQ(task_b.attempt, 0U);

    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    ASSERT_EQ(relations.size(), 1U);
    const auto& child_a = child_row_of(relations, *task_a.child_run_id);
    EXPECT_EQ(child_a.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(child_a.terminal_result.has_value());
    EXPECT_EQ(child_a.terminal_result->status(), ProgramTerminalStatus::Interrupted);
    ASSERT_TRUE(child_a.terminal_result->interrupt().has_value());
    ASSERT_TRUE(child_a.terminal_result->interrupt()->pending_input.has_value());

    const auto parent_stored = h.fixture.journal->load("tenant:runtime", run.result.run_id());
    ASSERT_TRUE(parent_stored.has_value());
    ASSERT_TRUE(parent_stored->pending_input().has_value());
    EXPECT_EQ(parent_stored->pending_input()->call_id(),
              child_a.terminal_result->interrupt()->pending_input->call_id());
    ASSERT_TRUE(parent_stored->settled_branches().has_value());
    const auto settled = *parent_stored->settled_branches();
    ASSERT_TRUE(settled.contains(task_a.operation_id));
    EXPECT_EQ(settled.at(task_a.operation_id),
              (json{{"kind", "entered"}, {"child_run_id", *task_a.child_run_id}}));

    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", run.result.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          parent_stored->pending_input()->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{*task_a.child_run_id}));
    }
    try {
        (void)h.fixture.runtime->reconcile(
            "tenant:runtime", run.result.run_id(),
            ProgramEffectResolution{"effect-unused", ProgramEffectReconciliation::Completed,
                                    json::object(), "trace-parent-reconcile"});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{*task_a.child_run_id}));
    }

    const auto child_resumed = answer(h.fixture, child_a, json{{"decision", "settled"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();

    EXPECT_EQ(h.store->events(),
              (Events{"a:active:1", "a:completed:1", "b:active:1", "b:completed:1", "terminal"}));
    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    EXPECT_TRUE(final_record->terminal);
    const auto& final_a = task_record(*final_record, "a");
    const auto& final_b = task_record(*final_record, "b");
    EXPECT_EQ(final_a.attempt, 1U);
    EXPECT_EQ(final_a.child_run_id, task_a.child_run_id);
    ASSERT_TRUE(final_b.output.has_value());
    EXPECT_EQ((*final_b.output)["channels"]["value"]["value"], "settled");
    EXPECT_EQ(child_relations_of(h.fixture, run.result.run_id()).size(), 2U);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(reconcile_settles.load(), 1);
    EXPECT_EQ(completed.remaining_budget().max_dynamic_compiles, 0U);
}

TEST(TaskGraphExpansionPause, ADependentOfAPausedTaskWaitsAndAnIndependentTaskStillRuns) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "ok/v1"),
                                        task("c", "ok/v1", {"a"})}),
                           RunOptions{.concurrency = 2, .failure_policy = "collect"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "b:completed:1"}));
    ASSERT_TRUE(run.record.has_value());
    EXPECT_FALSE(run.record->terminal);
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_c = task_record(*run.record, "c");
    ASSERT_TRUE(task_a.child_run_id.has_value());
    EXPECT_EQ(task_c.state, TaskGraphTaskState::Pending);
    EXPECT_EQ(task_c.attempt, 0U);

    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
    const auto resumed   = answer(h.fixture, child_a, json{{"decision", "settled-a"}});
    EXPECT_EQ(resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();

    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    const auto& final_c = task_record(*final_record, "c");
    EXPECT_EQ(final_c.state, TaskGraphTaskState::Completed);
    ASSERT_TRUE(final_c.output.has_value());
    EXPECT_EQ((*final_c.output)["channels"]["value"]["value"], "settled-a");
}

TEST(TaskGraphExpansionPause, FailFastBesideAFailedTaskPausesAndCancelsOnlyTasksThatHaveNotStarted) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "fail/v1"),
                                        task("c", "ok/v1"), task("d", "ok/v1", {"a"})}),
                           RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(run.result));
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    EXPECT_EQ(run.events,
              (Events{"a:active:1", "b:active:1", "b:failed:1", "c:cancelled:0", "d:cancelled:0"}));
    ASSERT_TRUE(run.record.has_value());
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_b = task_record(*run.record, "b");
    ASSERT_TRUE(task_a.child_run_id.has_value());
    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
    ASSERT_TRUE(child_a.terminal_result.has_value());
    EXPECT_EQ(child_a.terminal_result->status(), ProgramTerminalStatus::Interrupted);

    const auto resumed = answer(h.fixture, child_a, json{{"decision", "settled"}});
    EXPECT_EQ(resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    EXPECT_EQ(completed.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->code, "P_TASK_FAILED");
    EXPECT_EQ(completed.failure()->witness["child_operation_id"], task_b.operation_id);

    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    EXPECT_EQ(task_record(*final_record, "a").state, TaskGraphTaskState::Completed);
    const auto final_relations = child_relations_of(h.fixture, run.result.run_id());
    const auto& final_child_a  = child_row_of(final_relations, *task_a.child_run_id);
    ASSERT_TRUE(final_child_a.terminal_result.has_value());
    EXPECT_EQ(final_child_a.terminal_result->status(), ProgramTerminalStatus::Completed);
    EXPECT_EQ(reconcile_settles.load(), 1);
}

TEST(TaskGraphExpansionPause, CollectBesideAFailedTaskPausesAndCascadesOnResume) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "fail/v1"),
                                        task("c", "ok/v1", {"a"}), task("d", "ok/v1", {"b"})}),
                           RunOptions{.concurrency = 2, .failure_policy = "collect"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "b:failed:1"}));
    ASSERT_TRUE(run.record.has_value());
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_b = task_record(*run.record, "b");
    ASSERT_TRUE(task_a.child_run_id.has_value());
    EXPECT_EQ(task_record(*run.record, "c").state, TaskGraphTaskState::Pending);
    EXPECT_EQ(task_record(*run.record, "d").state, TaskGraphTaskState::Pending);

    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
    const auto resumed   = answer(h.fixture, child_a, json{{"decision", "from-a"}});
    EXPECT_EQ(resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    EXPECT_EQ(completed.status(), ProgramTerminalStatus::Failed);
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->code, "P_TASK_FAILED");
    EXPECT_EQ(completed.failure()->witness["child_operation_id"], task_b.operation_id);

    EXPECT_EQ(h.store->events(),
              (Events{"a:active:1", "b:active:1", "b:failed:1", "d:failed:0", "a:completed:1",
                      "c:active:1", "c:completed:1", "terminal"}));
    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    const auto& final_c = task_record(*final_record, "c");
    ASSERT_TRUE(final_c.output.has_value());
    EXPECT_EQ((*final_c.output)["channels"]["value"]["value"], "from-a");
}

TEST(TaskGraphExpansionPause, TwoTasksPausedAtOnceAreBothListedAndTheParentWaitsForBoth) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "reconcile/v1"),
                                        task("c", "ok/v1", {"a"})}),
                           RunOptions{.concurrency = 2, .failure_policy = "collect"});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
        << run.result.serialize_canonical();
    wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

    ASSERT_TRUE(run.record.has_value());
    const auto& task_a = task_record(*run.record, "a");
    const auto& task_b = task_record(*run.record, "b");
    EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_b.state, TaskGraphTaskState::Active);
    ASSERT_TRUE(task_a.child_run_id.has_value());
    ASSERT_TRUE(task_b.child_run_id.has_value());
    EXPECT_NE(*task_a.child_run_id, *task_b.child_run_id);

    const auto relations = child_relations_of(h.fixture, run.result.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_a = child_row_of(relations, *task_a.child_run_id);
    const auto& child_b = child_row_of(relations, *task_b.child_run_id);
    ASSERT_TRUE(run.result.interrupt().has_value());
    ASSERT_TRUE(run.result.interrupt()->pending_input.has_value());
    EXPECT_EQ(run.result.interrupt()->pending_input->call_id(),
              child_a.terminal_result->interrupt()->pending_input->call_id());

    const auto parent_stored = h.fixture.journal->load("tenant:runtime", run.result.run_id());
    ASSERT_TRUE(parent_stored.has_value());
    ASSERT_TRUE(parent_stored->settled_branches().has_value());
    const auto settled = *parent_stored->settled_branches();
    EXPECT_EQ(settled.at(task_a.operation_id),
              (json{{"kind", "entered"}, {"child_run_id", *task_a.child_run_id}}));
    EXPECT_EQ(settled.at(task_b.operation_id),
              (json{{"kind", "entered"}, {"child_run_id", *task_b.child_run_id}}));

    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", run.result.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          run.result.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{*task_a.child_run_id, *task_b.child_run_id}));
    }

    const auto recovered =
        h.fixture.runtime->recover_children("tenant:runtime", run.result.run_id());
    std::set<std::string> recovered_ids;
    for (const auto& handle : recovered) recovered_ids.insert(handle.run_id());
    EXPECT_EQ(recovered_ids, (std::set<std::string>{*task_a.child_run_id, *task_b.child_run_id}));
    EXPECT_EQ(reconcile_asks.load(), 2);
    EXPECT_EQ(child_relations_of(h.fixture, run.result.run_id()).size(), 2U);

    using neograph::program::detail::WakePausedParentReason;
    const auto before_b =
        wakes.count_of(run.result.run_id(), WakePausedParentReason::ChildNotFinal);
    const auto b_resumed = answer(h.fixture, child_b, json{{"decision", "from-b"}});
    EXPECT_EQ(b_resumed.status(), ProgramTerminalStatus::Completed);
    ASSERT_TRUE(
        wakes.wait_for(run.result.run_id(), WakePausedParentReason::ChildNotFinal, before_b + 1))
        << wakes.describe(h.fixture, run.result.run_id());

    const auto parent_after_b = h.fixture.journal->load("tenant:runtime", run.result.run_id());
    ASSERT_TRUE(parent_after_b.has_value());
    EXPECT_EQ(parent_after_b->continuation().state, ContinuationState::Interrupted);
    EXPECT_EQ(parent_after_b->continuation().attempt, parent_stored->continuation().attempt);

    const auto a_resumed = answer(h.fixture, child_a, json{{"decision", "from-a"}});
    EXPECT_EQ(a_resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();

    const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
    ASSERT_TRUE(final_record.has_value());
    const auto& final_c = task_record(*final_record, "c");
    ASSERT_TRUE(final_c.output.has_value());
    EXPECT_EQ((*final_c.output)["channels"]["value"]["value"], "from-a");
    EXPECT_EQ(reconcile_asks.load(), 2);
    EXPECT_EQ(reconcile_settles.load(), 2);
    EXPECT_EQ(child_relations_of(h.fixture, run.result.run_id()).size(), 3U);
}

TEST(TaskGraphExpansionPause, AnOrdinaryQuestionPausesTheExpansionAndAnUncertainEffectIsReportedFirst) {
    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto run = h.run(proposal_of({task("a", "ask/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 1, .failure_policy = "fail_fast"});

        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        EXPECT_FALSE(asks_to_reconcile(run.result));
        ASSERT_TRUE(run.result.interrupt().has_value());
        EXPECT_EQ(run.result.interrupt()->value.at("value"), (json{{"request", "approve"}}));
        wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        const auto& task_b = task_record(*run.record, "b");
        EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
        ASSERT_TRUE(task_a.child_run_id.has_value());
        EXPECT_EQ(task_b.state, TaskGraphTaskState::Pending);

        try {
            (void)h.fixture.runtime->resume(
                "tenant:runtime", run.result.run_id(),
                ProgramResume{json{{"decision", "approved"}}, "trace-parent-resume", {},
                              run.result.interrupt()->pending_input->call_id()});
            FAIL() << "Expected P_CHILD_INTERRUPTED";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
            EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                      (std::set<std::string>{*task_a.child_run_id}));
        }

        const auto relations = child_relations_of(h.fixture, run.result.run_id());
        const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
        const auto resumed   = answer(h.fixture, child_a, json{{"decision", "approved"}});
        EXPECT_EQ(resumed.status(), ProgramTerminalStatus::Completed);
        const auto completed =
            wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
            << completed.serialize_canonical();
        EXPECT_EQ(ask_asks.load(), 1);
        EXPECT_EQ(ask_answers.load(), 1);
    }

    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto run = h.run(proposal_of({task("a", "ask/v1"), task("b", "reconcile/v1")}),
                               RunOptions{.concurrency = 2, .failure_policy = "collect"});

        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        EXPECT_TRUE(asks_to_reconcile(run.result));
        wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        const auto& task_b = task_record(*run.record, "b");
        ASSERT_TRUE(task_a.child_run_id.has_value());
        ASSERT_TRUE(task_b.child_run_id.has_value());

        const auto relations = child_relations_of(h.fixture, run.result.run_id());
        const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
        const auto& child_b  = child_row_of(relations, *task_b.child_run_id);
        EXPECT_EQ(run.result.interrupt()->pending_input->call_id(),
                  child_b.terminal_result->interrupt()->pending_input->call_id());

        try {
            (void)h.fixture.runtime->resume(
                "tenant:runtime", run.result.run_id(),
                ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                              run.result.interrupt()->pending_input->call_id()});
            FAIL() << "Expected P_CHILD_INTERRUPTED";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
            EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                      (std::set<std::string>{*task_a.child_run_id, *task_b.child_run_id}));
        }

        using neograph::program::detail::WakePausedParentReason;
        const auto before_a =
            wakes.count_of(run.result.run_id(), WakePausedParentReason::ChildNotFinal);
        EXPECT_EQ(answer(h.fixture, child_a, json{{"decision", "approved"}}).status(),
                  ProgramTerminalStatus::Completed);
        ASSERT_TRUE(wakes.wait_for(run.result.run_id(), WakePausedParentReason::ChildNotFinal,
                                   before_a + 1))
            << wakes.describe(h.fixture, run.result.run_id());
        EXPECT_EQ(answer(h.fixture, child_b, json{{"decision", "settled"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed =
            wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
            << completed.serialize_canonical();
    }
}

TEST(TaskGraphExpansionPause, AnOrdinaryQuestionBesideAFailedTaskEndsFailFastAndPausesCollect) {
    {
        ExpansionHarness h;
        h.reset_observations();
        const auto run = h.run(
            proposal_of({task("a", "ask/v1"), task("b", "fail/v1"), task("c", "ok/v1")}),
            RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});

        EXPECT_EQ(run.result.status(), ProgramTerminalStatus::Failed);
        ASSERT_TRUE(run.result.failure().has_value());
        EXPECT_EQ(run.result.failure()->code, "P_TASK_FAILED");
        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        const auto& task_b = task_record(*run.record, "b");
        EXPECT_EQ(run.result.failure()->witness["child_operation_id"], task_b.operation_id);
        EXPECT_EQ(run.events, (Events{"a:active:1", "b:active:1", "b:failed:1", "a:cancelled:1",
                                      "c:cancelled:0", "terminal"}));
        ASSERT_TRUE(task_a.failure.has_value());
        EXPECT_EQ((*task_a.failure)["code"], "P_TASK_FAIL_FAST");
        ASSERT_TRUE(task_a.child_run_id.has_value());
        const auto stored_child_a = h.fixture.journal->load("tenant:runtime", *task_a.child_run_id);
        ASSERT_TRUE(stored_child_a.has_value());
        EXPECT_EQ(stored_child_a->continuation().state, ContinuationState::Cancelled);
    }

    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto run = h.run(proposal_of({task("a", "ask/v1"), task("b", "fail/v1"),
                                            task("c", "reconcile/v1")}),
                               RunOptions{.concurrency = 3, .failure_policy = "fail_fast"});

        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        EXPECT_TRUE(asks_to_reconcile(run.result));
        wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        const auto& task_b = task_record(*run.record, "b");
        const auto& task_c = task_record(*run.record, "c");
        EXPECT_EQ(task_a.state, TaskGraphTaskState::Cancelled);
        ASSERT_TRUE(task_a.failure.has_value());
        EXPECT_EQ((*task_a.failure)["code"], "P_TASK_FAIL_FAST");
        ASSERT_TRUE(task_a.child_run_id.has_value());
        ASSERT_TRUE(task_b.child_run_id.has_value());
        ASSERT_TRUE(task_c.child_run_id.has_value());
        const auto stored_child_a = h.fixture.journal->load("tenant:runtime", *task_a.child_run_id);
        ASSERT_TRUE(stored_child_a.has_value());
        EXPECT_EQ(stored_child_a->continuation().state, ContinuationState::Cancelled);

        try {
            (void)h.fixture.runtime->resume(
                "tenant:runtime", run.result.run_id(),
                ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                              run.result.interrupt()->pending_input->call_id()});
            FAIL() << "Expected P_CHILD_INTERRUPTED";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
            EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                      (std::set<std::string>{*task_c.child_run_id}));
        }

        // recover_children answers one handle per relation row: the cancelled question, the
        // failed task and the paused task, and it dispatches none of them again.
        const auto recovered =
            h.fixture.runtime->recover_children("tenant:runtime", run.result.run_id());
        std::map<std::string, ProgramTerminalStatus> recovered_status;
        for (const auto& handle : recovered) {
            const auto res = handle.try_result();
            ASSERT_TRUE(res.has_value()) << handle.run_id();
            recovered_status[handle.run_id()] = res->status();
        }
        EXPECT_EQ(recovered_status, (std::map<std::string, ProgramTerminalStatus>{
                                        {*task_a.child_run_id, ProgramTerminalStatus::Cancelled},
                                        {*task_b.child_run_id, ProgramTerminalStatus::Failed},
                                        {*task_c.child_run_id, ProgramTerminalStatus::Interrupted}}));
        EXPECT_EQ(child_relations_of(h.fixture, run.result.run_id()).size(), 3U);
        EXPECT_EQ(ask_asks.load(), 1);
        EXPECT_EQ(reconcile_asks.load(), 1);

        const auto relations = child_relations_of(h.fixture, run.result.run_id());
        const auto& child_c  = child_row_of(relations, *task_c.child_run_id);
        EXPECT_EQ(answer(h.fixture, child_c, json{{"decision", "settled"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed =
            wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
        EXPECT_EQ(completed.status(), ProgramTerminalStatus::Failed);
        ASSERT_TRUE(completed.failure().has_value());
        EXPECT_EQ(completed.failure()->code, "P_TASK_FAILED");
        EXPECT_EQ(completed.failure()->witness["child_operation_id"], task_b.operation_id);
    }

    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto run = h.run(proposal_of({task("a", "ask/v1"), task("b", "fail/v1")}),
                               RunOptions{.concurrency = 2, .failure_policy = "collect"});

        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        EXPECT_FALSE(asks_to_reconcile(run.result));
        wait_for_pause_wake(wakes, h.fixture, run.result.run_id());

        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        const auto& task_b = task_record(*run.record, "b");
        ASSERT_TRUE(task_a.child_run_id.has_value());
        const auto relations = child_relations_of(h.fixture, run.result.run_id());
        const auto& child_a  = child_row_of(relations, *task_a.child_run_id);
        EXPECT_EQ(run.result.interrupt()->pending_input->call_id(),
                  child_a.terminal_result->interrupt()->pending_input->call_id());

        EXPECT_EQ(answer(h.fixture, child_a, json{{"decision", "approved"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed =
            wait_until_continued(h.fixture, wakes, finished, run.result.run_id());
        EXPECT_EQ(completed.status(), ProgramTerminalStatus::Failed);
        ASSERT_TRUE(completed.failure().has_value());
        EXPECT_EQ(completed.failure()->code, "P_TASK_FAILED");
        EXPECT_EQ(completed.failure()->witness["child_operation_id"], task_b.operation_id);
        const auto final_record = h.fixture.task_graph_fragments->load(run.fragment_id);
        ASSERT_TRUE(final_record.has_value());
        EXPECT_EQ(task_record(*final_record, "a").state, TaskGraphTaskState::Completed);
    }
}

TEST(TaskGraphExpansionPause, AChildLeftAmbiguousEndsTheRunAmbiguousAndKeepsTheChild) {
    auto shared_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss_view          = std::make_shared<ProcessLossView>(shared_transitions);
    ExpansionHarness h({}, loss_view);
    h.reset_observations();

    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto run = h.run(proposal_of({task("a", "effect/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 1, .failure_policy = "collect",
                                          .max_operations = 2});
        parent_run_id = run.result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared_transitions);

    const auto relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(relations.size(), 1U);
    const auto& child_a = relations.front().child();
    ASSERT_TRUE(child_a.terminal_result.has_value());
    ASSERT_TRUE(child_a.terminal_result->interrupt().has_value());
    ASSERT_TRUE(child_a.terminal_result->interrupt()->pending_effect.has_value());
    const auto call_id = child_a.terminal_result->interrupt()->pending_effect->call_id();

    auto second = h.second_runtime(shared_transitions);
    const auto child_ambiguous =
        second
            ->reconcile("tenant:runtime", child_a.child_run_id,
                        ProgramEffectResolution{call_id, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ambiguous"})
            .wait();
    ASSERT_EQ(child_ambiguous.status(), ProgramTerminalStatus::AmbiguousEffect)
        << child_ambiguous.serialize_canonical();

    const auto parent_result = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_result.status(), ProgramTerminalStatus::AmbiguousEffect)
        << parent_result.serialize_canonical();
    ASSERT_TRUE(parent_result.interrupt().has_value());
    ASSERT_TRUE(parent_result.interrupt()->pending_effect.has_value());
    EXPECT_EQ(parent_result.interrupt()->pending_effect->call_id(), call_id);

    const auto stored_child = h.fixture.journal->load("tenant:runtime", child_a.child_run_id);
    ASSERT_TRUE(stored_child.has_value());
    EXPECT_EQ(stored_child->continuation().state, ContinuationState::AmbiguousEffect);

    const auto final_record = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(final_record.has_value());
    EXPECT_FALSE(final_record->terminal);
    const auto& task_a = task_record(*final_record, "a");
    const auto& task_b = task_record(*final_record, "b");
    EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_a.child_run_id, std::optional<std::string>{child_a.child_run_id});
    EXPECT_EQ(task_b.state, TaskGraphTaskState::Pending);
}

TEST(TaskGraphExpansionPause, CancellingThePausedRunStillCancelsThePausedChild) {
    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 1, .failure_policy = "fail_fast"});

        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        wait_for_pause_wake(wakes, h.fixture, run.result.run_id());
        ASSERT_TRUE(run.record.has_value());
        const auto& task_a = task_record(*run.record, "a");
        ASSERT_TRUE(task_a.child_run_id.has_value());

        auto handle = h.fixture.runtime->reconnect("tenant:runtime", run.result.run_id());
        handle.cancel();
        const auto cancelled = handle.wait();
        EXPECT_EQ(cancelled.status(), ProgramTerminalStatus::Cancelled);

        const auto stored_parent = h.fixture.journal->load("tenant:runtime", run.result.run_id());
        ASSERT_TRUE(stored_parent.has_value());
        EXPECT_EQ(stored_parent->continuation().state, ContinuationState::Cancelled);

        const auto stored_child = h.fixture.journal->load("tenant:runtime", *task_a.child_run_id);
        ASSERT_TRUE(stored_child.has_value());
        EXPECT_EQ(stored_child->continuation().state, ContinuationState::Cancelled);
    }

    {
        // A cancellation that arrives after a task's child paused and before the chunk is ranked:
        // the chunk's settlement holds b's write, which comes after a's.
        ExpansionHarness h;
        h.reset_observations();
        h.store->hold_update("b", TaskGraphTaskState::Completed);
        struct ReleaseHeldUpdate {
            RecordingFragmentStore& store;
            ~ReleaseHeldUpdate() { store.release_held_update(); }
        } release_on_exit{*h.store};
        auto handle = h.start(proposal_of({task("a", "reconcile/v1"), task("b", "ok/v1")}),
                              RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});
        ASSERT_TRUE(h.store->wait_for_held_update());

        const auto settling = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", handle.run_id(), "root");
        ASSERT_TRUE(settling.has_value());
        const auto& settling_a = task_record(*settling, "a");
        EXPECT_EQ(settling_a.state, TaskGraphTaskState::Active);
        ASSERT_TRUE(settling_a.child_run_id.has_value());
        const auto child_a_id   = *settling_a.child_run_id;
        const auto paused_child = h.fixture.journal->load("tenant:runtime", child_a_id);
        ASSERT_TRUE(paused_child.has_value());
        EXPECT_EQ(paused_child->continuation().state, ContinuationState::Interrupted);

        handle.cancel();
        h.store->release_held_update();
        const auto cancelled = handle.wait();
        EXPECT_EQ(cancelled.status(), ProgramTerminalStatus::Cancelled)
            << cancelled.serialize_canonical();

        const auto stored_parent = h.fixture.journal->load("tenant:runtime", handle.run_id());
        ASSERT_TRUE(stored_parent.has_value());
        EXPECT_EQ(stored_parent->continuation().state, ContinuationState::Cancelled);

        const auto stored_child = h.fixture.journal->load("tenant:runtime", child_a_id);
        ASSERT_TRUE(stored_child.has_value());
        EXPECT_EQ(stored_child->continuation().state, ContinuationState::Cancelled);

        EXPECT_EQ(h.store->events(), (Events{"a:active:1", "b:active:1", "b:completed:1",
                                             "a:cancelled:1", "terminal"}));
        const auto final_record = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", handle.run_id(), "root");
        ASSERT_TRUE(final_record.has_value());
        EXPECT_TRUE(final_record->terminal);
        const auto& final_a = task_record(*final_record, "a");
        EXPECT_EQ(final_a.state, TaskGraphTaskState::Cancelled);
        ASSERT_TRUE(final_a.failure.has_value());
        EXPECT_EQ((*final_a.failure)["code"], "P_TASK_CANCELLED");
        EXPECT_EQ(reconcile_settles.load(), 0);
    }
}

TEST(TaskGraphExpansionPause, ACancellationBeforeAFailedChunkIsRankedOutranksFailFast) {
    // A cancellation of the run that arrives after a chunk's tasks have ended and before the chunk
    // is ranked ranks before fail_fast, also beside a failed task: the tasks that have not started
    // record the cancellation as their cause. The chunk's settlement holds b's write, which comes
    // after a's. c is in a later chunk of the same ready snapshot, and d depends on a.
    ExpansionHarness h;
    h.reset_observations();
    h.store->hold_update("b", TaskGraphTaskState::Completed);
    struct ReleaseHeldUpdate {
        RecordingFragmentStore& store;
        ~ReleaseHeldUpdate() { store.release_held_update(); }
    } release_on_exit{*h.store};
    auto handle = h.start(proposal_of({task("a", "fail/v1"), task("b", "ok/v1"), task("c", "ok/v1"),
                                       task("d", "ok/v1", {"a"})}),
                          RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});
    ASSERT_TRUE(h.store->wait_for_held_update());

    // The chunk's failure is settled, and the chunk is not ranked yet.
    const auto settling = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", handle.run_id(), "root");
    ASSERT_TRUE(settling.has_value());
    EXPECT_EQ(task_record(*settling, "a").state, TaskGraphTaskState::Failed);
    EXPECT_EQ(task_record(*settling, "b").state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_record(*settling, "c").state, TaskGraphTaskState::Pending);
    EXPECT_EQ(task_record(*settling, "d").state, TaskGraphTaskState::Pending);

    handle.cancel();
    h.store->release_held_update();
    const auto cancelled = handle.wait();
    EXPECT_EQ(cancelled.status(), ProgramTerminalStatus::Cancelled)
        << cancelled.serialize_canonical();
    ASSERT_TRUE(cancelled.failure().has_value());
    EXPECT_EQ(cancelled.failure()->code, "P_RUNTIME_CANCELLED");

    const auto stored_parent = h.fixture.journal->load("tenant:runtime", handle.run_id());
    ASSERT_TRUE(stored_parent.has_value());
    EXPECT_EQ(stored_parent->continuation().state, ContinuationState::Cancelled);

    EXPECT_EQ(h.store->events(), (Events{"a:active:1", "b:active:1", "a:failed:1", "b:completed:1",
                                         "c:cancelled:0", "d:cancelled:0", "terminal"}));
    const auto final_record = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", handle.run_id(), "root");
    ASSERT_TRUE(final_record.has_value());
    EXPECT_TRUE(final_record->terminal);
    EXPECT_EQ(task_record(*final_record, "a").state, TaskGraphTaskState::Failed);
    EXPECT_EQ(task_record(*final_record, "b").state, TaskGraphTaskState::Completed);
    for (const auto* id : {"c", "d"}) {
        const auto& unstarted = task_record(*final_record, id);
        EXPECT_EQ(unstarted.state, TaskGraphTaskState::Cancelled) << id;
        EXPECT_EQ(unstarted.attempt, 0U) << id;
        ASSERT_TRUE(unstarted.failure.has_value()) << id;
        EXPECT_EQ((*unstarted.failure)["code"], "P_TASK_CANCELLED") << id;
    }
}

namespace {

struct PauseRecoveryParam {
    std::string backend;
    std::string boundary;
};

class TaskGraphExpansionPauseRecovery : public ::testing::TestWithParam<PauseRecoveryParam> {
protected:
    std::string database;
    void SetUp() override {
        if (GetParam().backend == "PostgreSQL" && !expansion_postgres_test_url())
            GTEST_SKIP() << "PostgreSQL test URL is required";
        database = neograph::graph::test_support::unique_temp_path("neograph-expansion-recovery-",
                                                                   ".db")
                       .string();
    }
    std::shared_ptr<CheckpointStore> checkpoint_backend() {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT
        if (GetParam().backend == "SQLite")
            return std::make_shared<neograph::graph::SqliteCheckpointStore>(database);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT
        if (GetParam().backend == "PostgreSQL") {
            const char* url = expansion_postgres_test_url();
            if (!url) throw std::runtime_error("NEOGRAPH_TEST_POSTGRES_URL is not set");
            return std::make_shared<neograph::graph::PostgresCheckpointStore>(url, 2);
        }
#endif
        return std::make_shared<InMemoryCheckpointStore>();
    }
    std::shared_ptr<ProgramTransitionStore> transition_backend() {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
        if (GetParam().backend == "SQLite")
            return std::make_shared<SQLiteProgramTransitionStore>(database);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
        if (GetParam().backend == "PostgreSQL") {
            const char* url = expansion_postgres_test_url();
            if (!url) throw std::runtime_error("NEOGRAPH_TEST_POSTGRES_URL is not set");
            return std::make_shared<PostgreSQLProgramTransitionStore>(url);
        }
#endif
        return std::make_shared<InMemoryProgramTransitionStore>();
    }
};

std::vector<PauseRecoveryParam> pause_recovery_params() {
    std::vector<std::string> backends{"Memory"};
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    backends.push_back("SQLite");
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    backends.push_back("PostgreSQL");
#endif
    std::vector<PauseRecoveryParam> params;
    for (const auto& backend : backends) {
        params.push_back({backend, "AfterThePause"});
        params.push_back({backend, "BeforeTheParentPauses"});
    }
    return params;
}

INSTANTIATE_TEST_SUITE_P(
    Backends, TaskGraphExpansionPauseRecovery, ::testing::ValuesIn(pause_recovery_params()),
    [](const auto& info) { return info.param.backend + "_" + info.param.boundary; });

}  // namespace

TEST_P(TaskGraphExpansionPauseRecovery, RecoversAndContinuesToCompletion) {
    auto first_checkpoints  = checkpoint_backend();
    auto raw_transitions    = transition_backend();
    auto first_transitions  = raw_transitions;
    if (GetParam().boundary == "BeforeTheParentPauses") {
        first_transitions = std::make_shared<ProcessLossView>(raw_transitions);
    }

    ExpansionHarness h(first_checkpoints, first_transitions);
    h.reset_observations();

    std::string parent_run_id;
    if (GetParam().boundary == "AfterThePause") {
        WakePausedParentWatch first_wakes;
        const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 1, .failure_policy = "collect",
                                          .max_operations = 3});
        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        parent_run_id = run.result.run_id();
        wait_for_pause_wake(first_wakes, h.fixture, parent_run_id);
    } else {
        AttemptFinishWatch first_finished;
        const auto run = h.run(proposal_of({task("a", "reconcile/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 1, .failure_policy = "collect",
                                          .max_operations = 3});
        parent_run_id = run.result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();

    auto second_checkpoints =
        GetParam().backend == "Memory" ? first_checkpoints : checkpoint_backend();
    auto second_transitions =
        GetParam().backend == "Memory" ? raw_transitions : transition_backend();
    h.fixture.checkpoints = second_checkpoints;
    h.fixture.journal     = TransitionStoreHandle(second_transitions);

    if (GetParam().boundary == "BeforeTheParentPauses") {
        const auto parent_before = h.fixture.journal->load("tenant:runtime", parent_run_id);
        ASSERT_TRUE(parent_before.has_value());
        EXPECT_EQ(parent_before->continuation().state, ContinuationState::Running);
        EXPECT_EQ(parent_before->continuation().attempt, 1U);
        const auto relations_before = child_relations_of(h.fixture, parent_run_id);
        ASSERT_EQ(relations_before.size(), 1U);
        const auto child_before = h.fixture.journal->load(
            "tenant:runtime", relations_before.front().child().child_run_id);
        ASSERT_TRUE(child_before.has_value());
        EXPECT_EQ(child_before->continuation().state, ContinuationState::Interrupted);
    }

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    auto                  second      = h.second_runtime(second_transitions);
    const auto            reconnected = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(reconnected.status(), ProgramTerminalStatus::Interrupted)
        << reconnected.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(reconnected));
    wait_for_pause_wake(wakes, h.fixture, parent_run_id);

    const auto paused_record = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(paused_record.has_value());
    EXPECT_FALSE(paused_record->terminal);
    const auto& task_a = task_record(*paused_record, "a");
    const auto& task_b = task_record(*paused_record, "b");
    EXPECT_EQ(task_a.state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_a.attempt, 1U);
    ASSERT_TRUE(task_a.child_run_id.has_value());
    EXPECT_EQ(task_b.state, TaskGraphTaskState::Pending);

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", parent_run_id);
    ASSERT_TRUE(paused_parent.has_value());
    EXPECT_EQ(paused_parent->continuation().state, ContinuationState::Interrupted);
    EXPECT_TRUE(paused_parent->exact_checkpoint().has_value());
    ASSERT_TRUE(paused_parent->pending_input().has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    EXPECT_EQ(settled->at(task_a.operation_id),
              (json{{"kind", "entered"}, {"child_run_id", *task_a.child_run_id}}));

    const auto relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(relations.size(), 1U);
    const auto& child_a = child_row_of(relations, *task_a.child_run_id);
    EXPECT_EQ(child_a.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(child_a.terminal_result.has_value());
    EXPECT_EQ(child_a.terminal_result->status(), ProgramTerminalStatus::Interrupted);
    EXPECT_EQ(reconcile_asks.load(), 1);

    const auto child_resumed = answer(*second, child_a, json{{"decision", "recovered"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    EXPECT_EQ(reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);

    const auto final_record = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(final_record.has_value());
    EXPECT_TRUE(final_record->terminal);
    const auto& final_b = task_record(*final_record, "b");
    ASSERT_TRUE(final_b.output.has_value());
    EXPECT_EQ((*final_b.output)["channels"]["value"]["value"],
              "recovered");
}

// ---- A parallel_map item whose child pauses ----

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE) && defined(NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT)
TEST(ParallelMapPause, AnUncertainEffectInAnItemPausesTheMapBesideAFailedItemAndSettlesOnce) {
    neograph::graph::test_support::UniqueTempDir temp_dir("neograph-parallel-map-ledger-");
    const auto ledger_path  = temp_dir.file("effects.ledger");
    const auto journal_path = temp_dir.file("effects.sqlite");

    neograph::test::tool_effects::LedgerTool tool(ledger_path, nullptr);
    expansion_ledger_tool = &tool;
    struct ResetLedgerTool {
        ~ResetLedgerTool() { expansion_ledger_tool = nullptr; }
    } reset_ledger_tool;

    auto broker = std::make_shared<neograph::SQLiteToolEffectBroker>(
        journal_path,
        std::vector<neograph::SQLiteToolExecutableBinding>{
            {&tool, neograph::test::tool_effects::kExecutable}});
    auto controller = std::make_shared<neograph::ToolExecutionController>();
    neograph::ToolExecutionPolicy widened;
    widened.concurrency = neograph::ToolConcurrency::Capacity;
    widened.capacity    = 16;
    widened.effect      = neograph::ToolEffectClass::ExternalWrite;
    controller->policies()->upsert("ledger", widened);

    ExpansionHarness h;
    h.reset_observations();
    h.fixture.core_tool_grant_resolver =
        [controller, broker](const ProgramCoreToolGrantContext& context)
        -> std::optional<ProgramCoreToolGrant> {
        ProgramCoreToolGrant grant;
        grant.owner_scope         = std::string(context.owner_scope);
        grant.program_version_id  = std::string(context.program_version_id);
        grant.run_id              = std::string(context.run_id);
        grant.operation_id        = std::string(context.operation_id);
        grant.attempt             = context.attempt;
        grant.grant_id            = "grant-" + std::string(context.run_id);
        grant.binding_fingerprint = std::string(context.binding_fingerprint);
        grant.gate = [](neograph::ToolCall, neograph::ToolGateContext)
            -> asio::awaitable<neograph::ToolDecision> {
            co_return neograph::ToolDecision::allow();
        };
        grant.controller    = controller;
        grant.effect_broker = broker;
        return grant;
    };
    h.fixture.runtime = h.fixture.make_runtime();

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto items  = json::array({json{{"act", "ledger"}}, json{{"act", "fail"}}});
    const auto paused =
        h.start_map(items, MapOptions{.failure_policy = "fail_fast", .max_in_flight = 1}).wait();

    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(paused));

    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    EXPECT_EQ(neograph::test::tool_effects::LedgerTool::count(ledger_path), 1);
    const auto rows = neograph::test::tool_effects::effect_rows(journal_path);
    ASSERT_EQ(rows.size(), 1U);
    EXPECT_FALSE(rows[0].has_receipt);

    EXPECT_EQ(child_0.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(child_0.terminal_result.has_value());
    EXPECT_EQ(child_0.terminal_result->status(), ProgramTerminalStatus::Interrupted);
    EXPECT_EQ(child_1.state, ProgramChildState::Failed);
    ASSERT_TRUE(child_1.terminal_result.has_value());
    ASSERT_TRUE(child_1.terminal_result->failure().has_value());

    const auto entry = map_entry(*paused_parent);
    ASSERT_TRUE(entry.contains("failed_item"));
    EXPECT_EQ(entry.at("failed_item").get<std::uint64_t>(), 1U);

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "reconciled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id}));
    }

    const json receipt{
        {"status", std::string(neograph::to_string(neograph::ToolTerminalStatus::Succeeded))},
        {"effect_uncertain", false},
        {"retryable", false},
        {"output_truncated", false},
        {"exit_code", nullptr},
        {"signal_number", nullptr},
        {"error", ""},
        {"output", "reconciled-ledger"}};
    neograph::test::tool_effects::update_effect_field(journal_path, rows[0], "receipt",
                                                      receipt.dump());

    const auto child_resumed = answer(h.fixture, child_0, json{{"decision", "reconciled"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed)
        << child_resumed.serialize_canonical();
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Failed)
        << completed.serialize_canonical();
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->witness.at("item_index").get<std::uint64_t>(), 1U);
    EXPECT_EQ(completed.failure()->code, child_1.terminal_result->failure()->code);

    const auto final_relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(final_relations.size(), 2U);
    EXPECT_EQ(child_row_of(final_relations, child_0.child_run_id).state,
              ProgramChildState::Completed);
    EXPECT_EQ(neograph::test::tool_effects::LedgerTool::count(ledger_path), 1);
    EXPECT_EQ(tool.executions.load(), 1);
}
#endif

TEST(ParallelMapPause, AnsweringThePausedItemContinuesTheMapWithItsOutputInPlace) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto items =
        json::array({json{{"act", "reconcile"}}, json{{"act", "ok"}, {"value", "b"}}});
    const auto paused =
        h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 1}).wait();

    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(paused));
    EXPECT_EQ(paused.output(), (json::array({json(nullptr), "b"})));

    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));

    const auto entry = map_entry(*paused_parent);
    EXPECT_EQ(entry.at("ordinal").get<std::uint64_t>(), 0U);
    EXPECT_EQ(entry.at("claimed").get<std::uint64_t>(), 2U);
    EXPECT_FALSE(entry.contains("failed_item"));
    EXPECT_FALSE(entry.contains("child_run_id"));

    std::size_t entries_with_child_id = 0;
    for (const auto& [_, branch_entry] : settled->items()) {
        if (branch_entry.is_object() && branch_entry.contains("child_run_id"))
            ++entries_with_child_id;
    }
    EXPECT_EQ(entries_with_child_id, 1U);

    ASSERT_TRUE(paused_parent->pending_input().has_value());
    ASSERT_TRUE(child_0.terminal_result.has_value());
    ASSERT_TRUE(child_0.terminal_result->interrupt().has_value());
    ASSERT_TRUE(child_0.terminal_result->interrupt()->pending_input.has_value());
    EXPECT_EQ(paused_parent->pending_input()->call_id(),
              child_0.terminal_result->interrupt()->pending_input->call_id());

    EXPECT_EQ(item_ok_runs.load(), 1);

    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused_parent->pending_input()->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id}));
    }
    try {
        (void)h.fixture.runtime->reconcile(
            "tenant:runtime", paused.run_id(),
            ProgramEffectResolution{"effect-unused", ProgramEffectReconciliation::Completed,
                                    json::object(), "trace-parent-reconcile"});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id}));
    }

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    const auto child_resumed = answer(h.fixture, child_0, json{{"decision", "settled"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    EXPECT_EQ(completed.output(), (json::array({"settled", "b"})));

    const auto final_relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(final_relations.size(), 2U);
    EXPECT_EQ(child_for_item(final_relations, items.at(0)).child_run_id, child_0.child_run_id);
    EXPECT_EQ(child_for_item(final_relations, items.at(1)).child_run_id, child_1.child_run_id);
    EXPECT_EQ(item_ok_runs.load(), 1);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
}

TEST(ParallelMapPause, FailFastBesideAFailedItemPausesOnTheUncertainEffectAndLaunchesNoFurtherItem) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto items = json::array(
        {json{{"act", "reconcile"}}, json{{"act", "fail"}}, json{{"act", "ok"}, {"value", "c"}}});
    const auto paused =
        h.start_map(items, MapOptions{.failure_policy = "fail_fast", .max_in_flight = 1}).wait();

    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(paused));

    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    ASSERT_TRUE(child_0.terminal_result.has_value());
    EXPECT_EQ(child_0.terminal_result->status(), ProgramTerminalStatus::Interrupted);
    EXPECT_EQ(child_1.state, ProgramChildState::Failed);
    EXPECT_EQ(item_ok_runs.load(), 0);

    const auto entry = map_entry(*paused_parent);
    EXPECT_EQ(entry.at("claimed").get<std::uint64_t>(), 2U);
    EXPECT_EQ(entry.at("failed_item").get<std::uint64_t>(), 1U);

    const auto stored_child_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
    ASSERT_TRUE(stored_child_0.has_value());
    EXPECT_EQ(stored_child_0->continuation().state, ContinuationState::Interrupted);

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id}));
    }

    EXPECT_EQ(answer(h.fixture, child_0, json{{"decision", "settled"}}).status(),
              ProgramTerminalStatus::Completed);
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Failed)
        << completed.serialize_canonical();
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->witness.at("item_index").get<std::uint64_t>(), 1U);

    const auto final_relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(final_relations.size(), 2U);
    EXPECT_EQ(child_row_of(final_relations, child_0.child_run_id).state,
              ProgramChildState::Completed);
    EXPECT_EQ(item_ok_runs.load(), 0);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(item_fail_runs.load(), 1);
}

TEST(ParallelMapPause, FailFastBesideAFailedItemCancelsAnItemPausedOnAQuestion) {
    {
        ExpansionHarness h;
        h.reset_observations();
        const auto items  = json::array({json{{"act", "ask"}}, json{{"act", "fail"}}});
        const auto result =
            h.start_map(items, MapOptions{.failure_policy = "fail_fast", .max_in_flight = 1}).wait();

        ASSERT_EQ(result.status(), ProgramTerminalStatus::Failed)
            << result.serialize_canonical();
        ASSERT_TRUE(result.failure().has_value());
        EXPECT_EQ(result.failure()->witness.at("item_index").get<std::uint64_t>(), 1U);

        const auto relations = child_relations_of(h.fixture, result.run_id());
        ASSERT_EQ(relations.size(), 2U);
        const auto& child_0 = child_for_item(relations, items.at(0));
        const auto stored_child_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
        ASSERT_TRUE(stored_child_0.has_value());
        EXPECT_EQ(stored_child_0->continuation().state, ContinuationState::Cancelled);
        EXPECT_EQ(item_ask_answers.load(), 0);
    }

    {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto items = json::array(
            {json{{"act", "ask"}}, json{{"act", "reconcile"}}, json{{"act", "fail"}}});
        const auto paused =
            h.start_map(items, MapOptions{.failure_policy = "fail_fast", .max_in_flight = 1}).wait();

        ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
            << paused.serialize_canonical();
        EXPECT_TRUE(asks_to_reconcile(paused));

        const auto relations = child_relations_of(h.fixture, paused.run_id());
        ASSERT_EQ(relations.size(), 3U);
        const auto& child_0 = child_for_item(relations, items.at(0));
        const auto& child_1 = child_for_item(relations, items.at(1));
        const auto& child_2 = child_for_item(relations, items.at(2));

        const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
        ASSERT_TRUE(paused_parent.has_value());
        const auto settled = paused_parent->settled_branches();
        ASSERT_TRUE(settled.has_value());
        ASSERT_TRUE(settled->contains(child_1.child_run_id)) << settled->dump();
        ASSERT_EQ(settled->at(child_1.child_run_id),
                  (json{{"kind", "entered"}, {"child_run_id", child_1.child_run_id}}));
        ASSERT_FALSE(settled->contains(child_0.child_run_id)) << settled->dump();

        wait_for_pause_wake(wakes, h.fixture, paused.run_id());

        ASSERT_TRUE(paused.interrupt().has_value());
        ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
        try {
            (void)h.fixture.runtime->resume(
                "tenant:runtime", paused.run_id(),
                ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                              paused.interrupt()->pending_input->call_id()});
            FAIL() << "Expected P_CHILD_INTERRUPTED";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
            EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                      (std::set<std::string>{child_1.child_run_id}));
        }

        const auto stored_child_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
        ASSERT_TRUE(stored_child_0.has_value());
        EXPECT_EQ(stored_child_0->continuation().state, ContinuationState::Cancelled);

        const auto recovered =
            h.fixture.runtime->recover_children("tenant:runtime", paused.run_id());
        std::map<std::string, ContinuationState> recovered_states;
        for (const auto& handle : recovered) {
            const auto stored = h.fixture.journal->load("tenant:runtime", handle.run_id());
            ASSERT_TRUE(stored.has_value()) << handle.run_id();
            recovered_states[handle.run_id()] = stored->continuation().state;
        }
        EXPECT_EQ(recovered_states,
                  (std::map<std::string, ContinuationState>{
                      {child_0.child_run_id, ContinuationState::Cancelled},
                      {child_1.child_run_id, ContinuationState::Interrupted},
                      {child_2.child_run_id, ContinuationState::Failed}}));

        EXPECT_EQ(child_relations_of(h.fixture, paused.run_id()).size(), 3U);
        EXPECT_EQ(item_ask_asks.load(), 1);
        EXPECT_EQ(item_reconcile_asks.load(), 1);
        EXPECT_EQ(item_fail_runs.load(), 1);

        EXPECT_EQ(answer(h.fixture, child_1, json{{"decision", "settled"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Failed)
            << completed.serialize_canonical();
        ASSERT_TRUE(completed.failure().has_value());
        EXPECT_EQ(completed.failure()->witness.at("item_index").get<std::uint64_t>(), 2U);
        ASSERT_TRUE(child_2.terminal_result.has_value());
        ASSERT_TRUE(child_2.terminal_result->failure().has_value());
        EXPECT_EQ(completed.failure()->code, child_2.terminal_result->failure()->code);
    }
}

TEST(ParallelMapPause, CollectPausesOnEveryPausedItemReportsTheUncertainEffectFirstAndTheFailureLast) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto items = json::array(
        {json{{"act", "ask"}}, json{{"act", "reconcile"}}, json{{"act", "fail"}}});
    const auto paused = h.start_map(
        items,
        MapOptions{.failure_policy = "collect", .max_in_flight = 1, .concurrency = 2}).wait();

    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(paused));

    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 3U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));
    ASSERT_TRUE(settled->contains(child_1.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_1.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_1.child_run_id}}));

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    ASSERT_TRUE(child_1.terminal_result.has_value());
    ASSERT_TRUE(child_1.terminal_result->interrupt().has_value());
    ASSERT_TRUE(child_1.terminal_result->interrupt()->pending_input.has_value());
    EXPECT_EQ(paused.interrupt()->pending_input->call_id(),
              child_1.terminal_result->interrupt()->pending_input->call_id());

    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id, child_1.child_run_id}));
    }

    using neograph::program::detail::WakePausedParentReason;
    const auto before_1 =
        wakes.count_of(paused.run_id(), WakePausedParentReason::ChildNotFinal);
    EXPECT_EQ(answer(h.fixture, child_1, json{{"decision", "settled"}}).status(),
              ProgramTerminalStatus::Completed);
    ASSERT_TRUE(
        wakes.wait_for(paused.run_id(), WakePausedParentReason::ChildNotFinal, before_1 + 1))
        << wakes.describe(h.fixture, paused.run_id());

    const auto parent_after_1 = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(parent_after_1.has_value());
    EXPECT_EQ(parent_after_1->continuation().state, ContinuationState::Interrupted);
    EXPECT_EQ(parent_after_1->continuation().attempt, paused_parent->continuation().attempt);

    EXPECT_EQ(answer(h.fixture, child_0, json{{"decision", "approved"}}).status(),
              ProgramTerminalStatus::Completed);
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Failed)
        << completed.serialize_canonical();
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->witness.at("item_index").get<std::uint64_t>(), 2U);
    EXPECT_EQ(item_ask_asks.load(), 1);
    EXPECT_EQ(item_ask_answers.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(item_fail_runs.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, paused.run_id()).size(), 3U);
}

TEST(ParallelMapPause, AnOrdinaryQuestionPausesTheMapUnderEitherPolicy) {
    for (const char* policy : {"fail_fast", "collect"}) {
        ExpansionHarness h;
        h.reset_observations();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto items =
            json::array({json{{"act", "ask"}}, json{{"act", "ok"}, {"value", "b"}}});
        const auto paused =
            h.start_map(items, MapOptions{.failure_policy = policy, .max_in_flight = 1}).wait();

        ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
            << policy << ": " << paused.serialize_canonical();
        EXPECT_FALSE(asks_to_reconcile(paused)) << policy;
        ASSERT_TRUE(paused.interrupt().has_value()) << policy;
        EXPECT_EQ(paused.interrupt()->value.at("value"), (json{{"request", "approve"}})) << policy;

        const auto relations = child_relations_of(h.fixture, paused.run_id());
        ASSERT_EQ(relations.size(), 2U) << policy;
        const auto& child_0 = child_for_item(relations, items.at(0));

        const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
        ASSERT_TRUE(paused_parent.has_value()) << policy;
        const auto settled = paused_parent->settled_branches();
        ASSERT_TRUE(settled.has_value()) << policy;
        ASSERT_TRUE(settled->contains(child_0.child_run_id)) << policy << ": " << settled->dump();
        ASSERT_EQ(settled->at(child_0.child_run_id),
                  (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}))
            << policy;

        wait_for_pause_wake(wakes, h.fixture, paused.run_id());

        EXPECT_EQ(item_ok_runs.load(), 1) << policy;

        ASSERT_TRUE(paused.interrupt()->pending_input.has_value()) << policy;
        try {
            (void)h.fixture.runtime->resume(
                "tenant:runtime", paused.run_id(),
                ProgramResume{json{{"decision", "approved"}}, "trace-parent-resume", {},
                              paused.interrupt()->pending_input->call_id()});
            FAIL() << "Expected P_CHILD_INTERRUPTED";
        } catch (const ProgramDiagnosticError& error) {
            EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED") << policy;
            EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                      (std::set<std::string>{child_0.child_run_id}))
                << policy;
        }

        EXPECT_EQ(answer(h.fixture, child_0, json{{"decision", "approved"}}).status(),
                  ProgramTerminalStatus::Completed)
            << policy;
        const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
            << policy << ": " << completed.serialize_canonical();
        EXPECT_EQ(completed.output(), (json::array({"approved", "b"}))) << policy;
    }
}

TEST(ParallelMapPause, AMapInsideAPlanMapRejoinsTheChildrenOfItsOwnIteration) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const MapOptions options{
        .failure_policy = "collect", .max_in_flight = 1, .children = 3, .operations = 8};
    const json root{
        {"op", "map"},
        {"items",
         json::array({json{{"items", json::array({json{{"act", "ok"}, {"value", "first"}}})}},
                      json{{"items", json::array({json{{"act", "reconcile"}}})}},
                      json{{"items", json::array({json{{"act", "ok"}, {"value", "third"}}})}}})},
        {"body", map_operation(json{{"artifact", "input"}, {"field", "/items"}}, 1, options)}};

    const auto paused = h.start_map(root, options).wait();
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(paused));

    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_1 = child_for_item(relations, json{{"act", "reconcile"}});

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_1.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_1.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_1.child_run_id}}));

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    const auto entry = map_entry(*paused_parent);
    EXPECT_EQ(entry.at("ordinal").get<std::uint64_t>(), 1U);

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_1.child_run_id}));
    }

    EXPECT_EQ(answer(h.fixture, child_1, json{{"decision", "settled"}}).status(),
              ProgramTerminalStatus::Completed);
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    EXPECT_EQ(completed.output(),
              (json::array({json::array({"first"}), json::array({"settled"}),
                            json::array({"third"})})));
    EXPECT_EQ(child_relations_of(h.fixture, paused.run_id()).size(), 3U);
    EXPECT_EQ(item_ok_runs.load(), 2);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
}

TEST(ParallelMapPause, AChildLeftAmbiguousBesideAFailedItemEndsTheRunAmbiguousAndKeepsTheChild) {
    auto shared_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss_view          = std::make_shared<ProcessLossView>(shared_transitions);
    ExpansionHarness h({}, loss_view);
    h.reset_observations();

    const auto items = json::array({json{{"act", "fail"}}, json{{"act", "effect"}}});
    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto result =
            h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 1}).wait();
        parent_run_id = result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared_transitions);

    const auto parent_before = h.fixture.journal->load("tenant:runtime", parent_run_id);
    ASSERT_TRUE(parent_before.has_value());
    ASSERT_EQ(parent_before->continuation().state, ContinuationState::Running);
    ASSERT_EQ(parent_before->continuation().attempt, 1U);

    const auto relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    const auto stored_child_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
    ASSERT_TRUE(stored_child_0.has_value());
    ASSERT_EQ(stored_child_0->continuation().state, ContinuationState::Failed);

    const auto stored_child_1 = h.fixture.journal->load("tenant:runtime", child_1.child_run_id);
    ASSERT_TRUE(stored_child_1.has_value());
    ASSERT_EQ(stored_child_1->continuation().state, ContinuationState::Interrupted);
    ASSERT_TRUE(stored_child_1->pending_effect().has_value());
    const auto call_id = stored_child_1->pending_effect()->call_id();

    auto second = h.second_runtime(shared_transitions);
    const auto child_ambiguous =
        second
            ->reconcile("tenant:runtime", child_1.child_run_id,
                        ProgramEffectResolution{call_id, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ambiguous"})
            .wait();
    ASSERT_EQ(child_ambiguous.status(), ProgramTerminalStatus::AmbiguousEffect)
        << child_ambiguous.serialize_canonical();

    const auto parent_result = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_result.status(), ProgramTerminalStatus::AmbiguousEffect)
        << parent_result.serialize_canonical();
    ASSERT_TRUE(parent_result.interrupt().has_value());
    ASSERT_TRUE(parent_result.interrupt()->pending_effect.has_value());
    EXPECT_EQ(parent_result.interrupt()->pending_effect->call_id(), call_id);

    const auto final_child_1 = h.fixture.journal->load("tenant:runtime", child_1.child_run_id);
    ASSERT_TRUE(final_child_1.has_value());
    EXPECT_EQ(final_child_1->continuation().state, ContinuationState::AmbiguousEffect);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
}

TEST(ParallelMapPause, CancellingThePausedRunCancelsThePausedChild) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    const auto items =
        json::array({json{{"act", "reconcile"}}, json{{"act", "ok"}, {"value", "b"}}});
    const auto paused =
        h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 1}).wait();

    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();
    const auto relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0.child_run_id}));
    }

    auto handle = h.fixture.runtime->reconnect("tenant:runtime", paused.run_id());
    handle.cancel();
    const auto cancelled = handle.wait();
    EXPECT_EQ(cancelled.status(), ProgramTerminalStatus::Cancelled);

    const auto stored_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(stored_parent.has_value());
    EXPECT_EQ(stored_parent->continuation().state, ContinuationState::Cancelled);

    const auto stored_child = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
    ASSERT_TRUE(stored_child.has_value());
    EXPECT_EQ(stored_child->continuation().state, ContinuationState::Cancelled);
    EXPECT_EQ(item_reconcile_settles.load(), 0);
}

TEST(ParallelMapPause, ACancellationWhileAnItemRunsRanksBeforeAPausedItem) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    const auto items  = json::array({json{{"act", "reconcile"}}, json{{"act", "hold"}}});
    auto       handle = h.start_map(
        items, MapOptions{.failure_policy = "collect", .max_in_flight = 2, .concurrency = 2});

    ASSERT_TRUE(wait_for_items(
        [&] { return item_reconcile_asks.load() == 1 && item_holds_started.load() == 1; }));

    const auto relations = child_relations_of(h.fixture, handle.run_id());
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));

    using neograph::program::detail::WakePausedParentReason;
    ASSERT_TRUE(wakes.wait_for(child_0.child_run_id, WakePausedParentReason::NotPausedOnChildren))
        << wakes.describe(h.fixture, child_0.child_run_id);

    handle.cancel();
    const auto cancelled = handle.wait();
    EXPECT_EQ(cancelled.status(), ProgramTerminalStatus::Cancelled)
        << cancelled.serialize_canonical();
    EXPECT_EQ(cancelled.output(), json::array());

    const auto stored_parent = h.fixture.journal->load("tenant:runtime", handle.run_id());
    ASSERT_TRUE(stored_parent.has_value());
    EXPECT_EQ(stored_parent->continuation().state, ContinuationState::Cancelled);
    EXPECT_FALSE(stored_parent->settled_branches().has_value());

    const auto stored_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
    const auto stored_1 = h.fixture.journal->load("tenant:runtime", child_1.child_run_id);
    ASSERT_TRUE(stored_0.has_value());
    ASSERT_TRUE(stored_1.has_value());
    EXPECT_EQ(stored_0->continuation().state, ContinuationState::Cancelled);
    EXPECT_EQ(stored_1->continuation().state, ContinuationState::Cancelled);
    EXPECT_EQ(item_reconcile_settles.load(), 0);
}

TEST(ParallelMapPause, AMapWhoseItemsAllCompleteIsUnchanged) {
    for (const char* policy : {"fail_fast", "collect"}) {
        ExpansionHarness h;
        h.reset_observations();
        const auto items = json::array({json{{"act", "ok"}, {"value", "a"}},
                                        json{{"act", "ok"}, {"value", "b"}},
                                        json{{"act", "ok"}, {"value", "c"}}});
        const auto result = h.start_map(
            items,
            MapOptions{.failure_policy = policy, .max_in_flight = 2, .concurrency = 2}).wait();

        ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed)
            << policy << ": " << result.serialize_canonical();
        EXPECT_EQ(result.output(), (json::array({"a", "b", "c"}))) << policy;

        const auto relations = child_relations_of(h.fixture, result.run_id());
        ASSERT_EQ(relations.size(), 3U) << policy;
        for (const auto& relation : relations) {
            EXPECT_EQ(relation.child().state, ProgramChildState::Completed) << policy;
        }
        const auto stored_parent = h.fixture.journal->load("tenant:runtime", result.run_id());
        ASSERT_TRUE(stored_parent.has_value()) << policy;
        EXPECT_FALSE(stored_parent->settled_branches().has_value()) << policy;
        EXPECT_EQ(item_ok_runs.load(), 3) << policy;
    }
}

namespace {

class ParallelMapPauseRecovery : public TaskGraphExpansionPauseRecovery {};

INSTANTIATE_TEST_SUITE_P(
    Backends, ParallelMapPauseRecovery, ::testing::ValuesIn(pause_recovery_params()),
    [](const auto& info) { return info.param.backend + "_" + info.param.boundary; });

}  // namespace

TEST_P(ParallelMapPauseRecovery, RecoversAndContinuesToCompletion) {
    auto first_checkpoints = checkpoint_backend();
    auto raw_transitions   = transition_backend();
    auto first_transitions = raw_transitions;
    if (GetParam().boundary == "BeforeTheParentPauses") {
        first_transitions = std::make_shared<ProcessLossView>(raw_transitions);
    }

    ExpansionHarness h(first_checkpoints, first_transitions);
    h.reset_observations();

    const auto items =
        json::array({json{{"act", "reconcile"}}, json{{"act", "ok"}, {"value", "b"}}});
    std::string parent_run_id;
    if (GetParam().boundary == "AfterThePause") {
        WakePausedParentWatch first_wakes;
        const auto paused =
            h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 1}).wait();
        ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
            << paused.serialize_canonical();
        parent_run_id = paused.run_id();
        const auto first_relations = child_relations_of(h.fixture, parent_run_id);
        ASSERT_EQ(first_relations.size(), 2U);
        const auto& first_child_0 = child_for_item(first_relations, items.at(0));
        const auto first_parent   = h.fixture.journal->load("tenant:runtime", parent_run_id);
        ASSERT_TRUE(first_parent.has_value());
        const auto first_settled = first_parent->settled_branches();
        ASSERT_TRUE(first_settled.has_value());
        ASSERT_TRUE(first_settled->contains(first_child_0.child_run_id)) << first_settled->dump();
        wait_for_pause_wake(first_wakes, h.fixture, parent_run_id);
    } else {
        AttemptFinishWatch first_finished;
        const auto result =
            h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 1}).wait();
        parent_run_id = result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();

    auto second_checkpoints =
        GetParam().backend == "Memory" ? first_checkpoints : checkpoint_backend();
    auto second_transitions =
        GetParam().backend == "Memory" ? raw_transitions : transition_backend();
    h.fixture.checkpoints = second_checkpoints;
    h.fixture.journal     = TransitionStoreHandle(second_transitions);

    if (GetParam().boundary == "BeforeTheParentPauses") {
        const auto parent_before = h.fixture.journal->load("tenant:runtime", parent_run_id);
        ASSERT_TRUE(parent_before.has_value());
        EXPECT_EQ(parent_before->continuation().state, ContinuationState::Running);
        EXPECT_EQ(parent_before->continuation().attempt, 1U);
        const auto relations_before = child_relations_of(h.fixture, parent_run_id);
        ASSERT_EQ(relations_before.size(), 2U);
        const auto& child_0_before = child_for_item(relations_before, items.at(0));
        const auto& child_1_before = child_for_item(relations_before, items.at(1));
        const auto stored_0 =
            h.fixture.journal->load("tenant:runtime", child_0_before.child_run_id);
        const auto stored_1 =
            h.fixture.journal->load("tenant:runtime", child_1_before.child_run_id);
        ASSERT_TRUE(stored_0.has_value());
        ASSERT_TRUE(stored_1.has_value());
        EXPECT_EQ(stored_0->continuation().state, ContinuationState::Interrupted);
        EXPECT_EQ(stored_1->continuation().state, ContinuationState::Completed);
    }

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    auto                  second      = h.second_runtime(second_transitions);
    const auto            reconnected = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(reconnected.status(), ProgramTerminalStatus::Interrupted)
        << reconnected.serialize_canonical();
    EXPECT_TRUE(asks_to_reconcile(reconnected));

    const auto relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(relations.size(), 2U);
    const auto& child_0 = child_for_item(relations, items.at(0));

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", parent_run_id);
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_0.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_0.child_run_id}}));
    const auto entry = map_entry(*paused_parent);
    EXPECT_EQ(entry.at("claimed").get<std::uint64_t>(), 2U);

    wait_for_pause_wake(wakes, h.fixture, parent_run_id);

    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_ok_runs.load(), 1);

    const auto child_resumed = answer(*second, child_0, json{{"decision", "settled"}});
    EXPECT_EQ(child_resumed.status(), ProgramTerminalStatus::Completed);
    const auto completed =
        wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    EXPECT_EQ(completed.output(), (json::array({"settled", "b"})));
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
}

TEST(ParallelMapPause, AReentryRejoinsEveryClaimedItemWhenTwoWorkersMeetFailuresFirst) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto items = json::array(
        {json{{"act", "ask"}}, json{{"act", "hold"}}, json{{"act", "reconcile"}}});
    auto handle = h.start_map(
        items,
        MapOptions{.failure_policy = "fail_fast",
                   .max_in_flight  = 2,
                   .concurrency    = 2,
                   .children       = 3});

    ASSERT_TRUE(wait_for_items([&] {
        return (item_ask_asks.load() == 1 && item_holds_started.load() == 1 &&
                item_reconcile_asks.load() == 1) ||
               item_holds_ended.load() == 1;
    }));
    ASSERT_EQ(item_holds_ended.load(), 0);
    ASSERT_EQ(item_reconcile_asks.load(), 1);

    const auto relations = child_relations_of(h.fixture, handle.run_id());
    ASSERT_EQ(relations.size(), 3U);
    const auto& child_0 = child_for_item(relations, items.at(0));
    const auto& child_1 = child_for_item(relations, items.at(1));
    const auto& child_2 = child_for_item(relations, items.at(2));

    using neograph::program::detail::WakePausedParentReason;
    ASSERT_TRUE(wakes.wait_for(child_0.child_run_id, WakePausedParentReason::NotPausedOnChildren))
        << wakes.describe(h.fixture, child_0.child_run_id);
    ASSERT_TRUE(wakes.wait_for(child_2.child_run_id, WakePausedParentReason::NotPausedOnChildren))
        << wakes.describe(h.fixture, child_2.child_run_id);

    h.fixture.runtime->reconnect("tenant:runtime", child_1.child_run_id).cancel();

    const auto paused = handle.wait();
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
        << paused.serialize_canonical();

    const auto paused_parent = h.fixture.journal->load("tenant:runtime", paused.run_id());
    ASSERT_TRUE(paused_parent.has_value());
    const auto settled = paused_parent->settled_branches();
    ASSERT_TRUE(settled.has_value());
    ASSERT_TRUE(settled->contains(child_2.child_run_id)) << settled->dump();
    ASSERT_EQ(settled->at(child_2.child_run_id),
              (json{{"kind", "entered"}, {"child_run_id", child_2.child_run_id}}));
    ASSERT_FALSE(settled->contains(child_0.child_run_id)) << settled->dump();
    ASSERT_FALSE(settled->contains(child_1.child_run_id)) << settled->dump();

    const auto entry = map_entry(*paused_parent);
    EXPECT_EQ(entry.at("claimed").get<std::uint64_t>(), 3U);
    EXPECT_EQ(entry.at("failed_item").get<std::uint64_t>(), 1U);

    const auto stored_0 = h.fixture.journal->load("tenant:runtime", child_0.child_run_id);
    const auto stored_1 = h.fixture.journal->load("tenant:runtime", child_1.child_run_id);
    const auto stored_2 = h.fixture.journal->load("tenant:runtime", child_2.child_run_id);
    ASSERT_TRUE(stored_0.has_value());
    ASSERT_TRUE(stored_1.has_value());
    ASSERT_TRUE(stored_2.has_value());
    EXPECT_EQ(stored_0->continuation().state, ContinuationState::Cancelled);
    EXPECT_EQ(stored_1->continuation().state, ContinuationState::Cancelled);
    EXPECT_EQ(stored_2->continuation().state, ContinuationState::Interrupted);

    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_2.child_run_id}));
    }

    const auto paused_relations = child_relations_of(h.fixture, paused.run_id());
    const auto& paused_child_1  = child_row_of(paused_relations, child_1.child_run_id);
    const auto& paused_child_2  = child_row_of(paused_relations, child_2.child_run_id);

    EXPECT_EQ(answer(h.fixture, paused_child_2, json{{"decision", "settled"}}).status(),
              ProgramTerminalStatus::Completed);
    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_TRUE(paused_child_1.terminal_result.has_value());
    ASSERT_TRUE(paused_child_1.terminal_result->failure().has_value());
    EXPECT_EQ(paused_child_1.terminal_result->status(), ProgramTerminalStatus::Cancelled);
    EXPECT_EQ(completed.status(), paused_child_1.terminal_result->status())
        << completed.serialize_canonical();
    ASSERT_TRUE(completed.failure().has_value());
    EXPECT_EQ(completed.failure()->witness.at("item_index").get<std::uint64_t>(),
              entry.at("failed_item").get<std::uint64_t>());
    EXPECT_EQ(completed.failure()->code, paused_child_1.terminal_result->failure()->code);
    EXPECT_EQ(completed.output(), (json::array({json(nullptr), json(nullptr), "settled"})));
    const auto final_relations = child_relations_of(h.fixture, paused.run_id());
    ASSERT_EQ(final_relations.size(), 3U);
    EXPECT_EQ(child_for_item(final_relations, items.at(0)).child_run_id, child_0.child_run_id);
    EXPECT_EQ(child_for_item(final_relations, items.at(1)).child_run_id, child_1.child_run_id);
    EXPECT_EQ(child_for_item(final_relations, items.at(2)).child_run_id, child_2.child_run_id);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(item_ask_answers.load(), 0);
}

namespace {

class StrippedAmbiguousRelationView final : public SyncProgramTransitionStore {
public:
    StrippedAmbiguousRelationView(std::shared_ptr<ProgramTransitionStore> inner,
                                  std::string                             stripped_child_run_id)
        : inner_(std::make_shared<BlockingProgramTransitionStore>(std::move(inner)))
        , stripped_child_run_id_(std::move(stripped_child_run_id)) {}

    std::optional<ProgramRunRecord> load_sync(std::string_view owner,
                                              std::string_view run) const override {
        return inner_->load(owner, run);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner,
                                                    std::string_view run) const override {
        return inner_->latest(owner, run);
    }
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_run_publication_head(owner, run);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run,
                                               std::uint64_t after) const override {
        return inner_->load_events(owner, run, after);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner,
                                                            std::string_view run,
                                                            std::uint64_t after) const override {
        return inner_->load_effects(owner, run, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_javascript_commands(owner, run, after);
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_command_publication_head(owner, run);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_context_publications(owner, run, after);
    }
    std::vector<neograph::HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_hook_outbox_entries(owner, run);
    }
    void verify_stored_history_sync(std::string_view owner, std::string_view run) const override {
        inner_->verify_stored_history(owner, run);
    }
    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_effective_runtime_state(owner, run);
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_child_syntheses(owner, run);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner,
                                                          std::string_view run) const override {
        return inner_->load_migration_plan(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner,
                                                       std::string_view lineage) const override {
        return inner_->load_lineage(owner, lineage);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner,
                                                           std::string_view run) const override {
        return inner_->load_run_lineage(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner,
                                                            std::string_view lineage,
                                                            std::string_view head) const override {
        return inner_->load_lineage_head(owner, lineage, head);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation(owner, lineage, generation);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation_initial_publication(owner, lineage, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view source, std::string_view head) const override {
        return inner_->load_graph_migration_capsule(owner, source, head);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_execution_lease(owner, run);
    }
    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner, std::string_view parent) const override {
        return inner_->load_child_relation_head(owner, parent);
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner, std::string_view parent, std::string_view child) const override {
        return inner_->load_child_relation(owner, parent, child);
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view owner,
                                                                std::string_view parent,
                                                                bool open_only) const override {
        return inner_->load_child_relations(owner, parent, open_only);
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view   owner,
                                                           std::string_view   parent,
                                                           std::uint64_t      fence,
                                                           ProgramChildRecord child) override {
        return inner_->insert_child_relation(owner, parent, fence, std::move(child));
    }
    ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view owner, std::string_view parent, std::uint64_t fence,
        std::optional<std::uint64_t> version, ProgramChildRecord next) override {
        if (next.child_run_id == stripped_child_run_id_ &&
            next.state == ProgramChildState::Dispatched && next.terminal_result &&
            next.terminal_result->status() == ProgramTerminalStatus::AmbiguousEffect) {
            next.terminal_result.reset();
        }
        return inner_->update_child_relation(owner, parent, fence, version, std::move(next));
    }
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication) override {
        strip_completion(publication);
        return inner_->compare_publish(owner, head, expected_fence, std::move(publication));
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication        publication,
        std::optional<ProgramExecutionLease> expected,
        std::optional<ProgramExecutionLease> next) override {
        strip_completion(publication);
        return inner_->compare_publish_execution(owner, head, expected_fence,
                                                 std::move(publication), std::move(expected),
                                                 std::move(next));
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule, const ProgramExecutionLease& lease) override {
        return inner_->compare_publish_graph_safe_point(owner, head, expected_fence,
                                                        std::move(publication), evidence, capsule,
                                                        lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence) override {
        return inner_->compare_publish_takeover(owner, run_id, head, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        return inner_->compare_publish_takeover_execution(owner, run_id, head, expected_fence,
                                                          std::move(expected_lease));
    }

private:
    void strip_completion(ProgramTransitionPublication& publication) const {
        if (!publication.child_relations || !publication.child_relations->completion) return;
        const auto& next = publication.child_relations->completion->child;
        if (next.child_run_id == stripped_child_run_id_ &&
            next.state == ProgramChildState::Dispatched && next.terminal_result &&
            next.terminal_result->status() == ProgramTerminalStatus::AmbiguousEffect) {
            publication.child_relations->completion.reset();
            if (!publication.child_relations->expected_epoch &&
                !publication.child_relations->spawn) {
                publication.child_relations.reset();
            }
        }
    }

    std::shared_ptr<BlockingProgramTransitionStore> inner_;
    std::string                                     stripped_child_run_id_;
};

std::map<std::string, ProgramTerminalStatus> recovered_statuses(std::vector<ProgramHandle> handles) {
    std::map<std::string, ProgramTerminalStatus> out;
    for (auto& handle : handles) {
        out.emplace(std::string(handle.run_id()), handle.wait().status());
    }
    return out;
}

}  // namespace

TEST(TaskGraphExpansionPause,
     RecoverChildrenOnPausedParentReturnsUnlistedAmbiguousSiblingWithoutRedispatch) {
    auto shared_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss_view          = std::make_shared<ProcessLossView>(shared_transitions);
    ExpansionHarness h({}, loss_view);
    h.reset_observations();

    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto         run =
            h.run(proposal_of({task("a", "effect/v1"), task("b", "reconcile/v1")}),
                  RunOptions{.concurrency = 2, .failure_policy = "collect"});
        parent_run_id = run.result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared_transitions);

    const auto fragment_before =
        h.fixture.task_graph_fragments->find_published_lineage("tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(fragment_before.has_value());
    const auto& task_a = task_record(*fragment_before, "a");
    const auto& task_b = task_record(*fragment_before, "b");
    ASSERT_TRUE(task_a.child_run_id.has_value());
    ASSERT_TRUE(task_b.child_run_id.has_value());
    const std::string child_a_id = *task_a.child_run_id;
    const std::string child_b_id = *task_b.child_run_id;

    const auto initial_relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(initial_relations.size(), 2U);
    const auto& initial_child_a = child_row_of(initial_relations, child_a_id);
    ASSERT_TRUE(initial_child_a.terminal_result.has_value());
    ASSERT_TRUE(initial_child_a.terminal_result->interrupt().has_value());
    ASSERT_TRUE(initial_child_a.terminal_result->interrupt()->pending_effect.has_value());
    const auto call_id_a = initial_child_a.terminal_result->interrupt()->pending_effect->call_id();

    auto second = h.second_runtime(shared_transitions);
    const auto child_ambiguous =
        second
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ambiguous-a"})
            .wait();
    ASSERT_EQ(child_ambiguous.status(), ProgramTerminalStatus::AmbiguousEffect)
        << child_ambiguous.serialize_canonical();

    const auto parent_paused = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_paused.status(), ProgramTerminalStatus::Interrupted)
        << parent_paused.serialize_canonical();
    ASSERT_TRUE(parent_paused.interrupt().has_value());
    ASSERT_TRUE(parent_paused.interrupt()->pending_input.has_value());

    try {
        (void)second->resume("tenant:runtime", parent_run_id,
                             ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                                           parent_paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_a_id, child_b_id}));
    }
    EXPECT_FALSE(second->reconnect("tenant:runtime", parent_run_id).cancel());

    const auto paused_relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(paused_relations.size(), 2U);
    const auto& paused_child_a = child_row_of(paused_relations, child_a_id);
    const auto& paused_child_b = child_row_of(paused_relations, child_b_id);
    EXPECT_EQ(paused_child_a.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(paused_child_a.terminal_result.has_value());
    EXPECT_EQ(paused_child_a.terminal_result->status(), ProgramTerminalStatus::AmbiguousEffect);
    EXPECT_EQ(paused_child_b.state, ProgramChildState::Dispatched);

    const auto child_a_before = h.fixture.journal->load("tenant:runtime", child_a_id);
    const auto child_b_before = h.fixture.journal->load("tenant:runtime", child_b_id);
    ASSERT_TRUE(child_a_before.has_value());
    ASSERT_TRUE(child_b_before.has_value());
    EXPECT_EQ(child_a_before->continuation().attempt, 1U);
    EXPECT_EQ(child_b_before->continuation().attempt, 1U);
    const auto child_a_fence = child_a_before->continuation().fence;
    const auto child_b_fence = child_b_before->continuation().fence;
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(reconcile_settles.load(), 0);

    const auto recovered_same = second->recover_children("tenant:runtime", parent_run_id);
    EXPECT_EQ(recovered_statuses(recovered_same),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_a_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_b_id, ProgramTerminalStatus::Interrupted}}));

    auto       third           = h.second_runtime(shared_transitions);
    const auto recovered_fresh = third->recover_children("tenant:runtime", parent_run_id);
    EXPECT_EQ(recovered_statuses(recovered_fresh),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_a_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_b_id, ProgramTerminalStatus::Interrupted}}));

    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(reconcile_settles.load(), 0);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
    const auto parent_still_paused = h.fixture.journal->load("tenant:runtime", parent_run_id);
    const auto child_a_after       = h.fixture.journal->load("tenant:runtime", child_a_id);
    const auto child_b_after       = h.fixture.journal->load("tenant:runtime", child_b_id);
    ASSERT_TRUE(parent_still_paused.has_value());
    ASSERT_TRUE(child_a_after.has_value());
    ASSERT_TRUE(child_b_after.has_value());
    EXPECT_EQ(parent_still_paused->continuation().state, ContinuationState::Interrupted);
    EXPECT_EQ(child_a_after->continuation().attempt, 1U);
    EXPECT_EQ(child_a_after->continuation().fence, child_a_fence);
    EXPECT_EQ(child_b_after->continuation().attempt, 1U);
    EXPECT_EQ(child_b_after->continuation().fence, child_b_fence);

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto            b_resumed = answer(*second, paused_child_b, json{{"decision", "settled"}});
    ASSERT_EQ(b_resumed.status(), ProgramTerminalStatus::Completed) << b_resumed.serialize_canonical();
    ASSERT_TRUE(wakes.wait_for(
        parent_run_id, neograph::program::detail::WakePausedParentReason::ChildNotFinal))
        << wakes.describe(h.fixture, parent_run_id);
    const auto parent_still_waiting = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_still_waiting.status(), ProgramTerminalStatus::Interrupted)
        << parent_still_waiting.serialize_canonical();
    EXPECT_FALSE(second->reconnect("tenant:runtime", parent_run_id).cancel());

    const auto child_b_before_final_recover = h.fixture.journal->load("tenant:runtime", child_b_id);
    ASSERT_TRUE(child_b_before_final_recover.has_value());
    const auto child_b_resumed_fence = child_b_before_final_recover->continuation().fence;

    const auto recovered_on_waiting_parent =
        third->recover_children("tenant:runtime", parent_run_id);
    EXPECT_EQ(recovered_statuses(recovered_on_waiting_parent),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_a_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_b_id, ProgramTerminalStatus::Completed}}));
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
    const auto child_a_final = h.fixture.journal->load("tenant:runtime", child_a_id);
    const auto child_b_final = h.fixture.journal->load("tenant:runtime", child_b_id);
    ASSERT_TRUE(child_a_final.has_value());
    ASSERT_TRUE(child_b_final.has_value());
    EXPECT_EQ(child_a_final->continuation().attempt, 1U);
    EXPECT_EQ(child_a_final->continuation().fence, child_a_fence);
    EXPECT_EQ(child_b_final->continuation().attempt, 2U);
    EXPECT_EQ(child_b_final->continuation().fence, child_b_resumed_fence);

    const auto child_a_completed =
        third
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{
                            call_id_a, ProgramEffectReconciliation::Completed,
                            json{{"channels", json{{"value", json{{"value", "settled"}}}}}},
                            "trace-reconcile-a"})
            .wait();
    ASSERT_EQ(child_a_completed.status(), ProgramTerminalStatus::Completed)
        << child_a_completed.serialize_canonical();
    const auto parent_completed =
        wait_until_continued(h.fixture, *third, wakes, finished, parent_run_id);
    ASSERT_EQ(parent_completed.status(), ProgramTerminalStatus::Completed)
        << parent_completed.serialize_canonical();
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
}

TEST(ParallelMapPause,
     RecoverChildrenOnPausedParentReturnsUnlistedAmbiguousItemWithoutRedispatch) {
    auto shared_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss_view          = std::make_shared<ProcessLossView>(shared_transitions);
    ExpansionHarness h({}, loss_view);
    h.reset_observations();

    const auto  items = json::array({json{{"act", "effect"}}, json{{"act", "reconcile"}}});
    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto         result =
            h.start_map(items,
                        MapOptions{.failure_policy = "collect", .max_in_flight = 2, .concurrency = 2})
                .wait();
        parent_run_id = result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared_transitions);

    const auto initial_relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(initial_relations.size(), 2U);
    const auto& child_0   = child_for_item(initial_relations, items.at(0));
    const auto& child_1   = child_for_item(initial_relations, items.at(1));
    const auto  child_0_id = child_0.child_run_id;
    const auto  child_1_id = child_1.child_run_id;
    ASSERT_TRUE(child_0.terminal_result.has_value());
    ASSERT_TRUE(child_0.terminal_result->interrupt().has_value());
    ASSERT_TRUE(child_0.terminal_result->interrupt()->pending_effect.has_value());
    const auto call_id_0 = child_0.terminal_result->interrupt()->pending_effect->call_id();

    auto second = h.second_runtime(shared_transitions);
    const auto child_ambiguous =
        second
            ->reconcile("tenant:runtime", child_0_id,
                        ProgramEffectResolution{call_id_0, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ambiguous-0"})
            .wait();
    ASSERT_EQ(child_ambiguous.status(), ProgramTerminalStatus::AmbiguousEffect)
        << child_ambiguous.serialize_canonical();

    const auto parent_paused = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_paused.status(), ProgramTerminalStatus::Interrupted)
        << parent_paused.serialize_canonical();
    ASSERT_TRUE(parent_paused.interrupt().has_value());
    ASSERT_TRUE(parent_paused.interrupt()->pending_input.has_value());

    try {
        (void)second->resume("tenant:runtime", parent_run_id,
                             ProgramResume{json{{"decision", "settled"}}, "trace-parent-resume", {},
                                           parent_paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{child_0_id, child_1_id}));
    }
    EXPECT_FALSE(second->reconnect("tenant:runtime", parent_run_id).cancel());

    const auto paused_relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(paused_relations.size(), 2U);
    const auto& paused_child_0 = child_row_of(paused_relations, child_0_id);
    const auto& paused_child_1 = child_row_of(paused_relations, child_1_id);
    EXPECT_EQ(paused_child_0.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(paused_child_0.terminal_result.has_value());
    EXPECT_EQ(paused_child_0.terminal_result->status(), ProgramTerminalStatus::AmbiguousEffect);
    EXPECT_EQ(paused_child_1.state, ProgramChildState::Dispatched);

    const auto child_0_before = h.fixture.journal->load("tenant:runtime", child_0_id);
    const auto child_1_before = h.fixture.journal->load("tenant:runtime", child_1_id);
    ASSERT_TRUE(child_0_before.has_value());
    ASSERT_TRUE(child_1_before.has_value());
    const auto child_0_fence = child_0_before->continuation().fence;
    const auto child_1_fence = child_1_before->continuation().fence;
    EXPECT_EQ(item_effect_asks.load(), 1);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 0);

    EXPECT_EQ(recovered_statuses(second->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_0_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_1_id, ProgramTerminalStatus::Interrupted}}));

    auto third = h.second_runtime(shared_transitions);
    EXPECT_EQ(recovered_statuses(third->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_0_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_1_id, ProgramTerminalStatus::Interrupted}}));

    EXPECT_EQ(item_effect_asks.load(), 1);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 0);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
    const auto child_0_after = h.fixture.journal->load("tenant:runtime", child_0_id);
    const auto child_1_after = h.fixture.journal->load("tenant:runtime", child_1_id);
    ASSERT_TRUE(child_0_after.has_value());
    ASSERT_TRUE(child_1_after.has_value());
    EXPECT_EQ(child_0_after->continuation().attempt, 1U);
    EXPECT_EQ(child_0_after->continuation().fence, child_0_fence);
    EXPECT_EQ(child_1_after->continuation().attempt, 1U);
    EXPECT_EQ(child_1_after->continuation().fence, child_1_fence);

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    const auto            item_1_resumed = answer(*second, paused_child_1, json{{"decision", "settled"}});
    ASSERT_EQ(item_1_resumed.status(), ProgramTerminalStatus::Completed)
        << item_1_resumed.serialize_canonical();
    ASSERT_TRUE(wakes.wait_for(
        parent_run_id, neograph::program::detail::WakePausedParentReason::ChildNotFinal))
        << wakes.describe(h.fixture, parent_run_id);
    const auto parent_still_waiting = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_still_waiting.status(), ProgramTerminalStatus::Interrupted)
        << parent_still_waiting.serialize_canonical();
    EXPECT_FALSE(second->reconnect("tenant:runtime", parent_run_id).cancel());

    EXPECT_EQ(recovered_statuses(third->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_0_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_1_id, ProgramTerminalStatus::Completed}}));
    EXPECT_EQ(item_effect_asks.load(), 1);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);

    const auto child_0_completed =
        third
            ->reconcile("tenant:runtime", child_0_id,
                        ProgramEffectResolution{
                            call_id_0, ProgramEffectReconciliation::Completed,
                            json{{"channels", json{{"value", json{{"value", "settled"}}}}}},
                            "trace-reconcile-0"})
            .wait();
    ASSERT_EQ(child_0_completed.status(), ProgramTerminalStatus::Completed)
        << child_0_completed.serialize_canonical();
    const auto parent_completed =
        wait_until_continued(h.fixture, *third, wakes, finished, parent_run_id);
    ASSERT_EQ(parent_completed.status(), ProgramTerminalStatus::Completed)
        << parent_completed.serialize_canonical();
    EXPECT_EQ(item_effect_asks.load(), 1);
    EXPECT_EQ(item_reconcile_asks.load(), 1);
    EXPECT_EQ(item_reconcile_settles.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
}

TEST(TaskGraphExpansionPause,
     RecoverChildrenOnPausedParentHandlesAmbiguousChildWithoutRelationResult) {
    auto shared_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss_view          = std::make_shared<ProcessLossView>(shared_transitions);
    ExpansionHarness h({}, loss_view);
    h.reset_observations();

    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto         run =
            h.run(proposal_of({task("a", "effect/v1"), task("b", "reconcile/v1")}),
                  RunOptions{.concurrency = 2, .failure_policy = "collect"});
        parent_run_id = run.result.run_id();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared_transitions);

    const auto fragment_before =
        h.fixture.task_graph_fragments->find_published_lineage("tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(fragment_before.has_value());
    const auto& task_a = task_record(*fragment_before, "a");
    const auto& task_b = task_record(*fragment_before, "b");
    ASSERT_TRUE(task_a.child_run_id.has_value());
    ASSERT_TRUE(task_b.child_run_id.has_value());
    const std::string child_a_id = *task_a.child_run_id;
    const std::string child_b_id = *task_b.child_run_id;

    const auto initial_relations = child_relations_of(h.fixture, parent_run_id);
    const auto& initial_child_a  = child_row_of(initial_relations, child_a_id);
    ASSERT_TRUE(initial_child_a.terminal_result.has_value());
    ASSERT_TRUE(initial_child_a.terminal_result->interrupt().has_value());
    ASSERT_TRUE(initial_child_a.terminal_result->interrupt()->pending_effect.has_value());
    const auto call_id_a = initial_child_a.terminal_result->interrupt()->pending_effect->call_id();

    auto stripping_store = std::make_shared<StrippedAmbiguousRelationView>(shared_transitions, child_a_id);
    auto second          = h.second_runtime(stripping_store);
    const auto child_ambiguous =
        second
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ambiguous-stripped"})
            .wait();
    ASSERT_EQ(child_ambiguous.status(), ProgramTerminalStatus::AmbiguousEffect)
        << child_ambiguous.serialize_canonical();

    const auto parent_paused = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_paused.status(), ProgramTerminalStatus::Interrupted)
        << parent_paused.serialize_canonical();

    const auto stripped_relations = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(stripped_relations.size(), 2U);
    const auto& stripped_child_a = child_row_of(stripped_relations, child_a_id);
    EXPECT_EQ(stripped_child_a.state, ProgramChildState::Dispatched);
    EXPECT_FALSE(stripped_child_a.terminal_result.has_value());

    const auto child_a_stored = h.fixture.journal->load("tenant:runtime", child_a_id);
    ASSERT_TRUE(child_a_stored.has_value());
    EXPECT_EQ(child_a_stored->continuation().state, ContinuationState::AmbiguousEffect);
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);

    EXPECT_EQ(recovered_statuses(second->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_a_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_b_id, ProgramTerminalStatus::Interrupted}}));

    auto third = h.second_runtime(shared_transitions);
    EXPECT_EQ(recovered_statuses(third->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_a_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_b_id, ProgramTerminalStatus::Interrupted}}));
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(reconcile_asks.load(), 1);
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
}

namespace {

ProgramHandle start_repeating_expansion(ExpansionHarness&               h,
                                        json                            root,
                                        json                            input,
                                        std::uint64_t                   max_operations,
                                        std::uint64_t                   max_dynamic_compiles,
                                        std::uint64_t                   max_total_children,
                                        std::uint32_t                   max_depth = 2,
                                        std::uint32_t                   concurrency = 1,
                                        std::optional<std::uint64_t>    declared_dynamic_compiles =
                                            std::nullopt) {
    auto document                                          = program_document("exp-echo");
    document["program_schema_version"]                     = PROGRAM_SCHEMA_VERSION_V4;
    document["declared_budget_requirements"][3]["maximum"] = concurrency;
    document["declared_budget_requirements"][4]["minimum"] = 1;
    document["declared_budget_requirements"][4]["maximum"] = max_operations;
    document["declared_budget_requirements"][6]["minimum"] = 1;
    document["declared_budget_requirements"][6]["maximum"] =
        declared_dynamic_compiles.value_or(max_dynamic_compiles);
    document["declared_budget_requirements"][7]["minimum"] = 1;
    document["declared_budget_requirements"][7]["maximum"] = max_depth;
    document["declared_budget_requirements"][8]["minimum"] = 1;
    document["declared_budget_requirements"][8]["maximum"] = max_total_children;
    root["name"]                                           = "main";
    root["definition"]                                     = document["root"]["definition"];
    document["root"]                                       = std::move(root);

    const auto parent = h.fixture.admit_document(std::move(document));
    const auto small_child = [](const char* node_type) {
        auto doc                                          = child_document(node_type);
        doc["declared_budget_requirements"][0]["maximum"] = 2000;
        doc["declared_budget_requirements"][1]["maximum"] = 100;
        doc["declared_budget_requirements"][2]["maximum"] = 100;
        doc["declared_budget_requirements"][5]["maximum"] = 2;
        return doc;
    };
    link_children(h.fixture, parent,
                  {{"ok", h.fixture.admit_document(small_child("exp-echo"))},
                   {"flaky", h.fixture.admit_document(small_child("exp-flaky"))},
                   {"ask", h.fixture.admit_document(small_child("exp-ask"))}},
                  BudgetLimits{2000, 100, 100, 1, 1, 2, 0, 0, 0});
    return h.fixture.runtime->start(
        "tenant:runtime", parent,
        ProgramInvocation{std::move(input),
                          RunBudget{10000, 1000, 1000, concurrency, max_operations, 20,
                                    max_dynamic_compiles, max_depth, max_total_children},
                          "trace-repeating-expansion", {}});
}

json expand_node_from_input(std::string   failure_policy = "collect",
                            std::uint64_t max_tasks      = 1) {
    return json{{"op", "expand_task_graph"},
                {"proposal_source", json{{"artifact", "input"}, {"field", "/proposal"}}},
                {"max_tasks", max_tasks},
                {"max_edges", 2},
                {"max_depth", 2},
                {"max_dynamic_compiles", 1},
                {"max_total_children", max_tasks},
                {"max_concurrency", 1},
                {"failure_policy", std::move(failure_policy)}};
}

json inline_expand_node(json proposal, std::string failure_policy = "collect") {
    return json{{"op", "expand_task_graph"},
                {"proposal_source", json{{"inline", std::move(proposal)}}},
                {"max_tasks", 1},
                {"max_edges", 2},
                {"max_depth", 2},
                {"max_dynamic_compiles", 1},
                {"max_total_children", 1},
                {"max_concurrency", 1},
                {"failure_policy", std::move(failure_policy)}};
}

}  // namespace

TEST(TaskGraphExpansionRepeating, MapRunsIndependentExpansionFragmentPerIteration) {
    ExpansionHarness h;
    h.reset_observations();

    const json p0 = proposal_of({task("first", "ok/v1")});
    const json p1 = proposal_of({task("second", "ok/v1")});
    const json root{
        {"op", "map"},
        {"items", json::array({json{{"proposal", p0}, {"item", "v0"}},
                               json{{"proposal", p1}, {"item", "v1"}}})},
        {"body", expand_node_from_input()}};

    const auto result =
        start_repeating_expansion(h, root, json::object(), 10, 2, 2).wait();
    ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed) << result.serialize_canonical();
    ASSERT_TRUE(result.output().is_array());
    ASSERT_EQ(result.output().size(), 2U);

    const auto frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", result.run_id(), "root.0:0");
    const auto frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", result.run_id(), "root.0:1");
    ASSERT_TRUE(frag_0.has_value());
    ASSERT_TRUE(frag_1.has_value());
    EXPECT_NE(frag_0->fragment.fragment_id(), frag_1->fragment.fragment_id());
    EXPECT_EQ(frag_0->fragment.expansion_operation_id(), "root.0:0");
    EXPECT_EQ(frag_1->fragment.expansion_operation_id(), "root.0:1");

    EXPECT_EQ(result.output()[0]["fragment_id"], frag_0->fragment.fragment_id());
    EXPECT_EQ(result.output()[1]["fragment_id"], frag_1->fragment.fragment_id());
    EXPECT_EQ(result.output()[0]["tasks"][0]["task_id"], "first");
    EXPECT_EQ(result.output()[1]["tasks"][0]["task_id"], "second");
    EXPECT_EQ(result.output()[0]["tasks"][0]["output"]["channels"]["value"]["value"], "v0");
    EXPECT_EQ(result.output()[1]["tasks"][0]["output"]["channels"]["value"]["value"], "v1");
    EXPECT_EQ(result.remaining_budget().max_dynamic_compiles, 0U);
}

TEST(TaskGraphExpansionRepeating, LoopAndRetryRunIndependentExpansionFragmentsPerIteration) {
    // Subcase A: loop runs 2 independent expansion fragments and records each lineage cleanly.
    {
        ExpansionHarness h;
        h.reset_observations();

        const json root{{"op", "loop"},
                        {"condition", json{{"path", "/never"}, {"exists", false}}},
                        {"max_iterations", 2},
                        {"body", inline_expand_node(proposal_of({task("t", "ok/v1")}))}};
        const auto result =
            start_repeating_expansion(h, root, json{{"item", "loop-seed"}}, 10, 2, 2).wait();
        ASSERT_EQ(result.status(), ProgramTerminalStatus::BudgetExhausted)
            << result.serialize_canonical();
        ASSERT_TRUE(result.failure().has_value());
        EXPECT_EQ(result.failure()->code, "P_LOOP_BOUND");

        const auto frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", result.run_id(), "root.0:0");
        const auto frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", result.run_id(), "root.0:1");
        ASSERT_TRUE(frag_0.has_value());
        ASSERT_TRUE(frag_1.has_value());
        EXPECT_NE(frag_0->fragment.fragment_id(), frag_1->fragment.fragment_id());
        EXPECT_EQ(task_record(*frag_0, "t").state, TaskGraphTaskState::Completed);
        EXPECT_EQ(task_record(*frag_1, "t").state, TaskGraphTaskState::Completed);
        EXPECT_EQ(result.remaining_budget().max_dynamic_compiles, 0U);
    }

    // Subcase B: retry whose attempt 0 fragment fails compiles a fresh fragment on attempt 1 and succeeds.
    {
        ExpansionHarness h;
        h.reset_observations();
        flaky_failures_left.store(1);

        const json root{{"op", "retry"},
                        {"max_attempts", 2},
                        {"body", inline_expand_node(proposal_of({task("t", "flaky/v1")}))}};
        const auto result =
            start_repeating_expansion(h, root, json{{"item", "retry-seed"}}, 10, 2, 2).wait();
        ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed)
            << result.serialize_canonical();

        const auto frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", result.run_id(), "root.0:0");
        const auto frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", result.run_id(), "root.0:1");
        ASSERT_TRUE(frag_0.has_value());
        ASSERT_TRUE(frag_1.has_value());
        EXPECT_NE(frag_0->fragment.fragment_id(), frag_1->fragment.fragment_id());
        EXPECT_EQ(task_record(*frag_0, "t").state, TaskGraphTaskState::Failed);
        EXPECT_EQ(task_record(*frag_1, "t").state, TaskGraphTaskState::Completed);
        EXPECT_EQ(result.output()["fragment_id"], frag_1->fragment.fragment_id());
        EXPECT_EQ(flaky_calls.load(), 2);
        EXPECT_EQ(result.remaining_budget().max_dynamic_compiles, 0U);
    }
}

TEST(TaskGraphExpansionRepeating, MapExpansionPausedAtLaterIterationRejoinsOwnFragmentAndRunsFollowingIteration) {
    ExpansionHarness h;
    h.reset_observations();
    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;

    const json p0 = proposal_of({task("t0", "ok/v1")});
    const json p1 = proposal_of({task("t1", "ask/v1")});
    const json p2 = proposal_of({task("t2", "ok/v1")});
    const json root{
        {"op", "map"},
        {"items", json::array({json{{"proposal", p0}, {"item", "v0"}},
                               json{{"proposal", p1}, {"item", "v1"}},
                               json{{"proposal", p2}, {"item", "v2"}}})},
        {"body", expand_node_from_input("fail_fast", 1)}};

    auto       handle = start_repeating_expansion(h, root, json::object(), 16, 3, 3);
    const auto paused = handle.wait();
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted) << paused.serialize_canonical();
    wait_for_pause_wake(wakes, h.fixture, paused.run_id());

    const auto frag_1_paused = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", paused.run_id(), "root.0:1");
    ASSERT_TRUE(frag_1_paused.has_value());
    const auto& paused_task = task_record(*frag_1_paused, "t1");
    ASSERT_TRUE(paused_task.child_run_id.has_value());

    ASSERT_TRUE(paused.interrupt().has_value());
    ASSERT_TRUE(paused.interrupt()->pending_input.has_value());
    try {
        (void)h.fixture.runtime->resume(
            "tenant:runtime", paused.run_id(),
            ProgramResume{json{{"decision", "approved-1"}}, "trace-parent-resume-refused", {},
                          paused.interrupt()->pending_input->call_id()});
        FAIL() << "Expected P_CHILD_INTERRUPTED";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness),
                  (std::set<std::string>{*paused_task.child_run_id}));
    }

    const auto relations_paused = child_relations_of(h.fixture, paused.run_id());
    const auto& child_1 = child_row_of(relations_paused, *paused_task.child_run_id);
    EXPECT_EQ(answer(h.fixture, child_1, json{{"decision", "approved-1"}}).status(),
              ProgramTerminalStatus::Completed);

    const auto completed = wait_until_continued(h.fixture, wakes, finished, paused.run_id());
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    ASSERT_TRUE(completed.output().is_array());
    ASSERT_EQ(completed.output().size(), 3U);

    const auto frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", paused.run_id(), "root.0:0");
    const auto frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", paused.run_id(), "root.0:1");
    const auto frag_2 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", paused.run_id(), "root.0:2");
    ASSERT_TRUE(frag_0.has_value());
    ASSERT_TRUE(frag_1.has_value());
    ASSERT_TRUE(frag_2.has_value());
    EXPECT_TRUE(frag_0->terminal);
    EXPECT_TRUE(frag_1->terminal);
    EXPECT_TRUE(frag_2->terminal);

    EXPECT_EQ(completed.output()[0]["tasks"][0]["output"]["channels"]["value"]["value"], "v0");
    EXPECT_EQ(completed.output()[1]["tasks"][0]["output"]["channels"]["value"]["value"], "approved-1");
    EXPECT_EQ(completed.output()[2]["tasks"][0]["output"]["channels"]["value"]["value"], "v2");
    EXPECT_EQ(child_relations_of(h.fixture, paused.run_id()).size(), 3U);
    EXPECT_EQ(completed.remaining_budget().max_dynamic_compiles, 0U);
}

TEST(TaskGraphExpansionRepeating, MapWithIdenticalProposalsProducesDistinctFragmentsAndChildren) {
    ExpansionHarness h;
    h.reset_observations();

    const json proposal = proposal_of({task("same", "ok/v1")});
    const json root{
        {"op", "map"},
        {"items", json::array({json{{"proposal", proposal}, {"item", "val"}},
                               json{{"proposal", proposal}, {"item", "val"}}})},
        {"body", expand_node_from_input()}};

    const auto result =
        start_repeating_expansion(h, root, json::object(), 10, 2, 2).wait();
    ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed) << result.serialize_canonical();

    const auto frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", result.run_id(), "root.0:0");
    const auto frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", result.run_id(), "root.0:1");
    ASSERT_TRUE(frag_0.has_value());
    ASSERT_TRUE(frag_1.has_value());
    EXPECT_NE(frag_0->fragment.fragment_id(), frag_1->fragment.fragment_id());

    const auto relations = child_relations_of(h.fixture, result.run_id());
    ASSERT_EQ(relations.size(), 2U);
    EXPECT_NE(relations[0].child_run_id(), relations[1].child_run_id());
}

TEST(TaskGraphExpansionRepeating, NonRepeatingExpansionPreservesBareOperationId) {
    ExpansionHarness h;
    h.reset_observations();
    const auto run = h.run(proposal_of({task("only", "ok/v1")}), RunOptions{.max_tasks = 1});

    ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Completed)
        << run.result.serialize_canonical();
    ASSERT_TRUE(run.record.has_value());
    EXPECT_EQ(run.record->fragment.expansion_operation_id(), "root");
    const auto loaded = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", run.result.run_id(), "root");
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(loaded->fragment.fragment_id(), run.fragment_id);
}

namespace {

class CrashFreezeTransitionStore final : public SyncProgramTransitionStore {
public:
    explicit CrashFreezeTransitionStore(std::shared_ptr<ProgramTransitionStore> inner)
        : raw_inner_(inner)
        , inner_(std::make_shared<BlockingProgramTransitionStore>(std::move(inner))) {}

    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner, std::string_view parent) const override {
        return inner_->load_child_relation_head(owner, parent);
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner, std::string_view parent, std::string_view child) const override {
        return inner_->load_child_relation(owner, parent, child);
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view owner,
                                                                std::string_view parent,
                                                                bool open_only) const override {
        return inner_->load_child_relations(owner, parent, open_only);
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view   owner,
                                                           std::string_view   parent,
                                                           std::uint64_t      fence,
                                                           ProgramChildRecord child) override {
        require_unfrozen();
        return inner_->insert_child_relation(owner, parent, fence, std::move(child));
    }
    ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view owner, std::string_view parent, std::uint64_t fence,
        std::optional<std::uint64_t> version, ProgramChildRecord next) override {
        require_unfrozen();
        return inner_->update_child_relation(owner, parent, fence, version, std::move(next));
    }

    void freeze() noexcept { frozen_.store(true, std::memory_order_release); }
    void thaw() noexcept { frozen_.store(false, std::memory_order_release); }

    std::shared_ptr<ProgramTransitionStore> raw_backend() const { return raw_inner_; }

    std::optional<ProgramRunRecord> load_sync(std::string_view owner,
                                              std::string_view run) const override {
        return inner_->load(owner, run);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner,
                                                    std::string_view run) const override {
        return inner_->latest(owner, run);
    }
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_run_publication_head(owner, run);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run,
                                               std::uint64_t after) const override {
        auto events = inner_->load_events(owner, run, after);
        if (on_load_events) on_load_events(events);
        return events;
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner,
                                                            std::string_view run,
                                                            std::uint64_t after) const override {
        return inner_->load_effects(owner, run, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_javascript_commands(owner, run, after);
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_command_publication_head(owner, run);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_context_publications(owner, run, after);
    }
    std::vector<neograph::HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_hook_outbox_entries(owner, run);
    }
    void verify_stored_history_sync(std::string_view owner, std::string_view run) const override {
        inner_->verify_stored_history(owner, run);
    }
    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_effective_runtime_state(owner, run);
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_child_syntheses(owner, run);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner,
                                                          std::string_view run) const override {
        return inner_->load_migration_plan(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner,
                                                       std::string_view lineage) const override {
        return inner_->load_lineage(owner, lineage);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner,
                                                           std::string_view run) const override {
        return inner_->load_run_lineage(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner,
                                                            std::string_view lineage,
                                                            std::string_view head) const override {
        return inner_->load_lineage_head(owner, lineage, head);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation(owner, lineage, generation);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation_initial_publication(owner, lineage, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view source, std::string_view head) const override {
        return inner_->load_graph_migration_capsule(owner, source, head);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_execution_lease(owner, run);
    }
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication) override {
        require_unfrozen();
        return inner_->compare_publish(owner, head, expected_fence, std::move(publication));
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication        publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) override {
        require_unfrozen();
        return inner_->compare_publish_execution(owner, head, expected_fence,
                                                 std::move(publication), std::move(expected_lease),
                                                 std::move(next_lease));
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule, const ProgramExecutionLease& lease) override {
        require_unfrozen();
        return inner_->compare_publish_graph_safe_point(owner, head, expected_fence,
                                                        std::move(publication), evidence, capsule,
                                                        lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence) override {
        require_unfrozen();
        return inner_->compare_publish_takeover(owner, run_id, head, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        require_unfrozen();
        return inner_->compare_publish_takeover_execution(owner, run_id, head, expected_fence,
                                                          std::move(expected_lease));
    }

    std::function<void(std::vector<ProgramEvent>&)> on_load_events;

private:
    void require_unfrozen() const {
        if (frozen_.load(std::memory_order_acquire))
            throw std::runtime_error("simulated process loss before fragment publish");
    }

    std::shared_ptr<ProgramTransitionStore>         raw_inner_;
    std::shared_ptr<BlockingProgramTransitionStore> inner_;
    std::atomic<bool>                               frozen_{false};
};

class FreezeOnNthPublishFragmentStore final : public SyncTaskGraphFragmentStore {
public:
    FreezeOnNthPublishFragmentStore(std::shared_ptr<TaskGraphFragmentStore>   inner,
                                    std::shared_ptr<CrashFreezeTransitionStore> transition_freeze,
                                    std::size_t                                 fail_on_publish_index = 1)
        : inner_(std::make_shared<BlockingTaskGraphFragmentStore>(std::move(inner)))
        , transition_freeze_(std::move(transition_freeze))
        , fail_on_publish_index_(fail_on_publish_index) {}

    TaskGraphPublishResult publish_sync(const TaskGraphFragmentRecord& record) override {
        const auto index = publish_calls_.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (index == fail_on_publish_index_) {
            transition_freeze_->freeze();
            throw std::runtime_error("simulated stop after dynamic compile reservation before publish");
        }
        return inner_->publish(record);
    }
    std::optional<TaskGraphFragmentRecord> load_sync(std::string_view id) const override {
        return inner_->load(id);
    }
    std::optional<TaskGraphFragmentRecord> find_published_lineage_sync(
        std::string_view owner, std::string_view parent, std::string_view operation) const override {
        return inner_->find_published_lineage(owner, parent, operation);
    }
    std::optional<TaskGraphFragmentRecord> find_published_sync(
        std::string_view owner, std::string_view parent, std::string_view operation,
        std::string_view proposal) const override {
        return inner_->find_published(owner, parent, operation, proposal);
    }
    TaskGraphPublishResult compare_update_sync(std::string_view id, std::uint64_t revision,
                                         const TaskGraphFragmentRecord& record) override {
        return inner_->compare_update(id, revision, record);
    }

    std::size_t publish_calls() const noexcept {
        return publish_calls_.load(std::memory_order_acquire);
    }

private:
    std::shared_ptr<BlockingTaskGraphFragmentStore> inner_;
    std::shared_ptr<CrashFreezeTransitionStore>     transition_freeze_;
    std::size_t                                     fail_on_publish_index_;
    std::atomic<std::size_t>                        publish_calls_{0};
};


std::shared_ptr<ProgramTransitionStore> make_expansion_transition_backend(const std::string& backend,
                                                                          const std::string& database) {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    if (backend == "SQLite") return std::make_shared<SQLiteProgramTransitionStore>(database);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    if (backend == "PostgreSQL") {
        const char* url = expansion_postgres_test_url();
        if (!url) throw std::runtime_error("NEOGRAPH_TEST_POSTGRES_URL is not set");
        return std::make_shared<PostgreSQLProgramTransitionStore>(url);
    }
#endif
    return std::make_shared<InMemoryProgramTransitionStore>();
}

std::shared_ptr<CheckpointStore> make_expansion_checkpoint_backend(const std::string& backend,
                                                                   const std::string& database) {
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE_CHECKPOINT
    if (backend == "SQLite") return std::make_shared<neograph::graph::SqliteCheckpointStore>(database);
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES_CHECKPOINT
    if (backend == "PostgreSQL") {
        const char* url = expansion_postgres_test_url();
        if (!url) throw std::runtime_error("NEOGRAPH_TEST_POSTGRES_URL is not set");
        return std::make_shared<neograph::graph::PostgresCheckpointStore>(url, 2);
    }
#endif
    return std::make_shared<InMemoryCheckpointStore>();
}

std::vector<std::string> expansion_reservation_backends() {
    std::vector<std::string> backends{"Memory"};
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    backends.push_back("SQLite");
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
    backends.push_back("PostgreSQL");
#endif
    return backends;
}

}  // namespace

class TaskGraphExpansionCompileReservationRecovery
    : public ::testing::TestWithParam<std::string> {
protected:
    std::string database;
    void        SetUp() override {
        if (GetParam() == "PostgreSQL" && !expansion_postgres_test_url())
            GTEST_SKIP() << "PostgreSQL test URL is required";
        database =
            neograph::graph::test_support::unique_temp_path("neograph-compile-res-", ".db")
                .string();
    }
};

TEST_P(TaskGraphExpansionCompileReservationRecovery,
       ExpandTaskGraphRecoversAfterDynamicCompileReservationBeforeFragmentPublish) {
    const auto raw_transitions = make_expansion_transition_backend(GetParam(), database);
    const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);
    const auto checkpoints     = make_expansion_checkpoint_backend(GetParam(), database);

    ExpansionHarness h(checkpoints, frozen_store);
    h.reset_observations();
    auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
        h.fixture.task_graph_fragments, frozen_store, 1);
    h.fixture.fragment_store_override = fault_fragments;
    h.fixture.runtime                 = h.fixture.make_runtime();

    const json proposal = proposal_of({task("ask_task", "ask/v1"), task("dep_task", "ok/v1", {"ask_task"})});
    auto       document = expand_task_graph_document(proposal, 4, 8, 4, 1);
    document["declared_budget_requirements"][0]["maximum"] = 10000;
    document["root"]["failure_policy"]                     = "collect";

    const auto parent = h.fixture.admit_document(std::move(document));
    link_children(h.fixture, parent,
                  {{"ok", h.fixture.admit_document(child_document("exp-echo"))},
                   {"ask", h.fixture.admit_document(child_document("exp-ask"))}},
                  BudgetLimits{3333, 333, 333, 1, 1, 3, 0, 0, 0});

    auto handle = h.fixture.runtime->start(
        "tenant:runtime", parent,
        ProgramInvocation{json{{"item", "seed"}},
                          RunBudget{10000, 1000, 1000, 1, 5, 20, 1, 4, 4},
                          "trace-compile-res-recovery",
                          {}});
    const std::string root_run_id = handle.run_id();
    (void)handle.wait();
    ASSERT_EQ(fault_fragments->publish_calls(), 1U);

    // Tear down first runtime before thawing so teardown cannot overwrite the Running seq 2 snapshot.
    h.fixture.runtime.reset();
    frozen_store->thaw();

    const TransitionStoreHandle raw_view(raw_transitions);
    const auto before_recovery = raw_view->load("tenant:runtime", root_run_id);
    ASSERT_TRUE(before_recovery.has_value());
    EXPECT_EQ(before_recovery->continuation().state, ContinuationState::Running);
    EXPECT_EQ(before_recovery->remaining_budget().max_dynamic_compiles, 0U);
    EXPECT_FALSE(h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", root_run_id, "root").has_value());

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    h.fixture.fragment_store_override = h.store;
    auto second                       = h.second_runtime(raw_transitions);

    auto recovered = second->reconnect("tenant:runtime", root_run_id);
    const auto paused = recovered.wait();
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted) << paused.serialize_canonical();
    wait_for_pause_wake(wakes, h.fixture, root_run_id);

    const auto frag_paused = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", root_run_id, "root");
    ASSERT_TRUE(frag_paused.has_value());
    const auto& ask_rec = task_record(*frag_paused, "ask_task");
    ASSERT_TRUE(ask_rec.child_run_id.has_value());

    const auto paused_relations = raw_view->load_child_relations("tenant:runtime", root_run_id, false);
    const auto& ask_child       = child_row_of(paused_relations, *ask_rec.child_run_id);
    ASSERT_EQ(answer(*second, ask_child, json{{"decision", "expanded-answer"}}).status(),
              ProgramTerminalStatus::Completed);

    const auto completed = wait_until_continued(h.fixture, *second, wakes, finished, root_run_id);
    ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
        << completed.serialize_canonical();
    EXPECT_EQ(completed.remaining_budget().max_dynamic_compiles, 0U);
    EXPECT_EQ(completed.output()["tasks"][0]["output"]["channels"]["value"]["value"],
              json("expanded-answer"));
    EXPECT_EQ(completed.output()["tasks"][1]["output"]["channels"]["value"]["value"],
              json("expanded-answer"));
    EXPECT_EQ(raw_view->load_child_relations("tenant:runtime", root_run_id, false).size(),
              2U);
    EXPECT_TRUE(raw_view->load_effects("tenant:runtime", root_run_id, 0).empty());
}

INSTANTIATE_TEST_SUITE_P(Backends, TaskGraphExpansionCompileReservationRecovery,
                         ::testing::ValuesIn(expansion_reservation_backends()));

TEST(TaskGraphExpansionCompileReservation,
     ReservationRecoveryNeitherResetsNorDoubleChargesRemainingBudget) {
    const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

    ExpansionHarness h({}, frozen_store);
    h.reset_observations();
    auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
        h.fixture.task_graph_fragments, frozen_store, 1);
    h.fixture.fragment_store_override = fault_fragments;
    h.fixture.runtime                 = h.fixture.make_runtime();

    auto document = expand_task_graph_document(proposal_of({task("only", "ok/v1")}), 2, 4, 2, 1);
    document["declared_budget_requirements"][4]["maximum"] = 4;
    document["declared_budget_requirements"][6]["maximum"] = 2;
    const auto parent = h.fixture.admit_document(std::move(document));
    link_children(h.fixture, parent,
                  {{"ok", h.fixture.admit_document(child_document("exp-echo"))}},
                  BudgetLimits{3333, 333, 333, 1, 1, 3, 0, 0, 0});

    auto handle = h.fixture.runtime->start(
        "tenant:runtime", parent,
        ProgramInvocation{json{{"item", "seed"}},
                          RunBudget{10000, 1000, 1000, 1, 3, 20, 2, 2, 2},
                          "trace-compile-res-no-double-charge",
                          {}});
    const std::string root_run_id = handle.run_id();
    (void)handle.wait();
    ASSERT_EQ(fault_fragments->publish_calls(), 1U);

    h.fixture.runtime.reset();
    frozen_store->thaw();

    h.fixture.fragment_store_override = h.store;
    auto       second                 = h.second_runtime(raw_transitions);
    const auto result                 = second->reconnect("tenant:runtime", root_run_id).wait();
    ASSERT_EQ(result.status(), ProgramTerminalStatus::Completed) << result.serialize_canonical();
    EXPECT_EQ(result.remaining_budget().max_dynamic_compiles, 1U);
}

TEST(TaskGraphExpansionCompileReservation,
     ReservationRecoveryAllowsSecondIterationAndDeniesWhenBudgetExhausted) {
    const json p0 = proposal_of({task("t0", "ok/v1")});
    const json p1 = proposal_of({task("t1", "ok/v1")});
    const json p2 = proposal_of({task("t2", "ok/v1")});

    // Subcase A: map with 2 expansions and budget 2 stops after iteration 1 reserves and before publish -> recovers cleanly.
    {
        const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
        const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

        ExpansionHarness h({}, frozen_store);
        h.reset_observations();
        auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
            h.fixture.task_graph_fragments, frozen_store, 2);
        h.fixture.fragment_store_override = fault_fragments;
        h.fixture.runtime                 = h.fixture.make_runtime();

        const json root{{"op", "map"},
                        {"items", json::array({json{{"proposal", p0}, {"item", "v0"}},
                                               json{{"proposal", p1}, {"item", "v1"}}})},
                        {"body", expand_node_from_input()}};
        auto       handle = start_repeating_expansion(h, root, json::object(), 10, 2, 2);
        const auto root_run_id = handle.run_id();
        (void)handle.wait();
        ASSERT_EQ(fault_fragments->publish_calls(), 2U);

        h.fixture.runtime.reset();
        frozen_store->thaw();

        const auto mid_frag_0 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", root_run_id, "root.0:0");
        const auto mid_frag_1 = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", root_run_id, "root.0:1");
        EXPECT_TRUE(mid_frag_0.has_value());
        EXPECT_FALSE(mid_frag_1.has_value());

        h.fixture.fragment_store_override = h.store;
        auto       second                 = h.second_runtime(raw_transitions);
        const auto final                  = second->reconnect("tenant:runtime", root_run_id).wait();
        ASSERT_EQ(final.status(), ProgramTerminalStatus::Completed) << final.serialize_canonical();
        EXPECT_EQ(final.remaining_budget().max_dynamic_compiles, 0U);
        EXPECT_EQ(final.output()[0]["tasks"][0]["output"]["channels"]["value"]["value"], json("v0"));
        EXPECT_EQ(final.output()[1]["tasks"][0]["output"]["channels"]["value"]["value"], json("v1"));
    }

    // Subcase B: map with 3 expansions and budget 2 stops before iteration 1 publish -> iteration 2 has no budget and fails.
    {
        const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
        const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

        ExpansionHarness h({}, frozen_store);
        h.reset_observations();
        auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
            h.fixture.task_graph_fragments, frozen_store, 2);
        h.fixture.fragment_store_override = fault_fragments;
        h.fixture.runtime                 = h.fixture.make_runtime();

        const json root{{"op", "map"},
                        {"items", json::array({json{{"proposal", p0}, {"item", "v0"}},
                                               json{{"proposal", p1}, {"item", "v1"}},
                                               json{{"proposal", p2}, {"item", "v2"}}})},
                        {"body", expand_node_from_input()}};
        auto       handle = start_repeating_expansion(h, root, json::object(), 16, 2, 3, 2, 1, 3);
        const auto root_run_id = handle.run_id();
        (void)handle.wait();
        ASSERT_EQ(fault_fragments->publish_calls(), 2U);

        h.fixture.runtime.reset();
        frozen_store->thaw();

        h.fixture.fragment_store_override = h.store;
        auto       second                 = h.second_runtime(raw_transitions);
        const auto final                  = second->reconnect("tenant:runtime", root_run_id).wait();
        EXPECT_EQ(final.status(), ProgramTerminalStatus::BudgetExhausted)
            << final.serialize_canonical();
        ASSERT_TRUE(final.failure().has_value());
        EXPECT_EQ(final.failure()->code, "P_DYNAMIC_COMPILE_BUDGET");
        EXPECT_EQ(final.remaining_budget().max_dynamic_compiles, 0U);
    }
}

TEST(TaskGraphExpansionCompileReservation,
     ReservationDoesNotTransferAcrossDifferentLineageOrProposalHash) {
    // Subcase A: Sequence([expand(p0), expand(p1)]) with budget 1 stops after root.0 reserves -> root.0 succeeds, root.1 fails.
    {
        const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
        const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

        ExpansionHarness h({}, frozen_store);
        h.reset_observations();
        auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
            h.fixture.task_graph_fragments, frozen_store, 1);
        h.fixture.fragment_store_override = fault_fragments;
        h.fixture.runtime                 = h.fixture.make_runtime();

        const json p0 = proposal_of({task("t0", "ok/v1")});
        const json p1 = proposal_of({task("t1", "ok/v1")});
        auto       document                                    = program_document("exp-echo");
        document["program_schema_version"]                     = PROGRAM_SCHEMA_VERSION_V4;
        document["declared_budget_requirements"][4]["minimum"] = 1;
        document["declared_budget_requirements"][4]["maximum"] = 8;
        document["declared_budget_requirements"][6]["minimum"] = 1;
        document["declared_budget_requirements"][6]["maximum"] = 2;
        document["declared_budget_requirements"][7]["minimum"] = 1;
        document["declared_budget_requirements"][7]["maximum"] = 2;
        document["declared_budget_requirements"][8]["minimum"] = 1;
        document["declared_budget_requirements"][8]["maximum"] = 2;
        document["root"] = json{{"op", "sequence"},
                                {"name", "main"},
                                {"definition", document["root"]["definition"]},
                                {"children", json::array({inline_expand_node(p0), inline_expand_node(p1)})}};
        const auto parent = h.fixture.admit_document(std::move(document));
        auto       ok_doc = child_document("exp-echo");
        ok_doc["declared_budget_requirements"][0]["maximum"] = 2000;
        ok_doc["declared_budget_requirements"][1]["maximum"] = 100;
        ok_doc["declared_budget_requirements"][2]["maximum"] = 100;
        ok_doc["declared_budget_requirements"][5]["maximum"] = 2;
        link_children(h.fixture, parent, {{"ok", h.fixture.admit_document(std::move(ok_doc))}},
                      BudgetLimits{2000, 100, 100, 1, 1, 2, 0, 0, 0});
        auto       handle = h.fixture.runtime->start(
            "tenant:runtime", parent,
            ProgramInvocation{json{{"item", "seq-seed"}},
                              RunBudget{10000, 1000, 1000, 1, 8, 20, 1, 2, 2},
                              "trace-compile-res-seq",
                              {}});
        const auto root_run_id = handle.run_id();
        (void)handle.wait();
        ASSERT_EQ(fault_fragments->publish_calls(), 1U);

        h.fixture.runtime.reset();
        frozen_store->thaw();

        h.fixture.fragment_store_override = h.store;
        auto       second                 = h.second_runtime(raw_transitions);
        const auto final                  = second->reconnect("tenant:runtime", root_run_id).wait();
        EXPECT_EQ(final.status(), ProgramTerminalStatus::BudgetExhausted)
            << final.serialize_canonical();
        ASSERT_TRUE(final.failure().has_value());
        EXPECT_EQ(final.failure()->code, "P_DYNAMIC_COMPILE_BUDGET");
        EXPECT_EQ(final.failure()->operation_id, "root.1");
        EXPECT_TRUE(h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", root_run_id, "root.0").has_value());
        EXPECT_FALSE(h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", root_run_id, "root.1").has_value());
    }

    // Subcase B & C: Reservation on the same lineage must not match a different proposal hash or an
    // aborted reservation placeholder marker even when the rest of the payload/hash matches.
    auto run_with_rewritten_reservation = [](bool mismatch_hash, const std::string& rewritten_kind) {
        const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
        const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

        ExpansionHarness h({}, frozen_store);
        h.reset_observations();
        auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
            h.fixture.task_graph_fragments, frozen_store, 1);
        h.fixture.fragment_store_override = fault_fragments;
        h.fixture.runtime                 = h.fixture.make_runtime();

        auto document =
            expand_task_graph_document(proposal_of({task("first_proposal", "ok/v1")}), 2, 4, 2, 1);
        const auto parent = h.fixture.admit_document(std::move(document));
        link_children(h.fixture, parent,
                      {{"ok", h.fixture.admit_document(child_document("exp-echo"))}},
                      BudgetLimits{3333, 333, 333, 1, 1, 3, 0, 0, 0});

        auto handle = h.fixture.runtime->start(
            "tenant:runtime", parent,
            ProgramInvocation{json{{"item", "dyn-prop-seed"}},
                              RunBudget{10000, 1000, 1000, 1, 3, 20, 1, 2, 2},
                              "trace-compile-res-proposal-hash",
                              {}});
        const std::string root_run_id = handle.run_id();
        (void)handle.wait();
        ASSERT_EQ(fault_fragments->publish_calls(), 1U);

        h.fixture.runtime.reset();
        frozen_store->thaw();

        const TransitionStoreHandle raw_view(raw_transitions);
        const auto                  stored_events =
            raw_view->load_events("tenant:runtime", root_run_id, 0);
        std::optional<std::string> reserved_digest;
        for (const auto& ev : stored_events) {
            if (ev.kind != ProgramEventKind::OperationStarted || ev.operation_id != "root") continue;
            const auto& op_ev = std::get<ProgramOperationEvent>(ev.payload);
            if (op_ev.operation_kind == "expand_compile_reserved") {
                reserved_digest = op_ev.input_digest;
                break;
            }
        }
        ASSERT_TRUE(reserved_digest.has_value());

        std::string target_digest = *reserved_digest;
        if (mismatch_hash) {
            const std::string alt_f = digest('f');
            const std::string alt_e = digest('e');
            target_digest           = (*reserved_digest != alt_f) ? alt_f : alt_e;
        }

        frozen_store->on_load_events =
            [rewritten_kind, target_digest](std::vector<ProgramEvent>& events) {
                for (auto& ev : events) {
                    if (ev.kind != ProgramEventKind::OperationStarted || ev.operation_id != "root") {
                        continue;
                    }
                    const auto& op_ev = std::get<ProgramOperationEvent>(ev.payload);
                    if (op_ev.operation_kind == "expand_compile_reserved") {
                        ev.id.clear();
                        ev.payload = ProgramOperationEvent{rewritten_kind, target_digest};
                        ev         = ProgramEvent::create(std::move(ev));
                    }
                }
            };

        h.fixture.fragment_store_override = h.store;
        auto       second                 = h.second_runtime(frozen_store);
        const auto final                  = second->reconnect("tenant:runtime", root_run_id).wait();
        EXPECT_EQ(final.status(), ProgramTerminalStatus::BudgetExhausted)
            << final.serialize_canonical();
        ASSERT_TRUE(final.failure().has_value());
        EXPECT_EQ(final.failure()->code, "P_DYNAMIC_COMPILE_BUDGET");
        EXPECT_EQ(final.failure()->operation_id, "root");
        EXPECT_EQ(final.remaining_budget().max_dynamic_compiles, 0U);
        EXPECT_FALSE(h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", root_run_id, "root").has_value());
    };

    run_with_rewritten_reservation(true, "expand_compile_reserved");
    run_with_rewritten_reservation(false, "expand_compile_aborted");
}

TEST(TaskGraphExpansionCompileReservation,
     ExpandTaskGraphAfterCallCoreRecoversAfterCompileReservation) {
    const auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    const auto frozen_store    = std::make_shared<CrashFreezeTransitionStore>(raw_transitions);

    ExpansionHarness h({}, frozen_store);
    h.reset_observations();
    auto fault_fragments = std::make_shared<FreezeOnNthPublishFragmentStore>(
        h.fixture.task_graph_fragments, frozen_store, 1);
    h.fixture.fragment_store_override = fault_fragments;
    h.fixture.runtime                 = h.fixture.make_runtime();

    const json call_op{{"op", "call_core"}};
    const json p0   = proposal_of({task("t0", "ok/v1")});
    const json root{{"op", "sequence"}, {"children", json::array({call_op, inline_expand_node(p0)})}};
    auto       handle = start_repeating_expansion(h, root, json{{"item", "after-core"}}, 8, 1, 1);
    const auto root_run_id = handle.run_id();
    (void)handle.wait();
    ASSERT_EQ(fault_fragments->publish_calls(), 1U);

    h.fixture.runtime.reset();
    frozen_store->thaw();

    h.fixture.fragment_store_override = h.store;
    auto       second                 = h.second_runtime(raw_transitions);
    const auto final                  = second->reconnect("tenant:runtime", root_run_id).wait();
    ASSERT_EQ(final.status(), ProgramTerminalStatus::Completed) << final.serialize_canonical();
    EXPECT_EQ(final.remaining_budget().max_dynamic_compiles, 0U);
    EXPECT_EQ(final.output()["tasks"][0]["state"], json("completed"));
}

namespace {

class InterceptingExpandTransitionStore final : public SyncProgramTransitionStore {
public:
    explicit InterceptingExpandTransitionStore(std::shared_ptr<ProgramTransitionStore> inner)
        : raw_(std::move(inner)), inner_(std::make_shared<BlockingProgramTransitionStore>(raw_)) {}

    std::function<void(const ProgramTransitionPublication&)>               before_publish;
    std::function<void(std::string_view, const ProgramChildRecord&, bool)> after_relation_write;
    bool                                                                   offload_calls = false;

    bool offloads() const noexcept override { return offload_calls; }

    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner, std::string_view parent) const override {
        return inner_->load_child_relation_head(owner, parent);
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner, std::string_view parent, std::string_view child) const override {
        return inner_->load_child_relation(owner, parent, child);
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view owner,
                                                                std::string_view parent,
                                                                bool open_only) const override {
        return inner_->load_child_relations(owner, parent, open_only);
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view   owner,
                                                           std::string_view   parent,
                                                           std::uint64_t      fence,
                                                           ProgramChildRecord child) override {
        auto out = inner_->insert_child_relation(owner, parent, fence, std::move(child));
        if (after_relation_write && out.status == ProgramChildRelationStatus::Applied && out.relation)
            after_relation_write(parent, out.relation->child(), true);
        return out;
    }
    ProgramChildRelationOutcome update_child_relation_sync(std::string_view owner,
                                                           std::string_view parent,
                                                           std::uint64_t    fence,
                                                           std::optional<std::uint64_t> version,
                                                           ProgramChildRecord next) override {
        auto out = inner_->update_child_relation(owner, parent, fence, version, std::move(next));
        if (after_relation_write && out.status == ProgramChildRelationStatus::Applied && out.relation)
            after_relation_write(parent, out.relation->child(), false);
        return out;
    }
    std::optional<ProgramRunRecord> load_sync(std::string_view owner,
                                              std::string_view run_id) const override {
        return inner_->load(owner, run_id);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner,
                                                    std::string_view run_id) const override {
        return inner_->latest(owner, run_id);
    }
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_run_publication_head(owner, run_id);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run_id,
                                               std::uint64_t after) const override {
        return inner_->load_events(owner, run_id, after);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner,
                                                            std::string_view run_id,
                                                            std::uint64_t after) const override {
        return inner_->load_effects(owner, run_id, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run_id, std::uint64_t after) const override {
        return inner_->load_javascript_commands(owner, run_id, after);
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_command_publication_head(owner, run_id);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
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
    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_effective_runtime_state(owner, run_id);
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_child_syntheses(owner, run_id);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner,
                                                          std::string_view run_id) const override {
        return inner_->load_migration_plan(owner, run_id);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner,
                                                       std::string_view lineage) const override {
        return inner_->load_lineage(owner, lineage);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner,
                                                           std::string_view run_id) const override {
        return inner_->load_run_lineage(owner, run_id);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner,
                                                            std::string_view lineage,
                                                            std::string_view head) const override {
        return inner_->load_lineage_head(owner, lineage, head);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view owner,
                                                             std::string_view lineage,
                                                             std::uint64_t gen) const override {
        return inner_->load_generation(owner, lineage, gen);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation_initial_publication(owner, lineage, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view source, std::string_view head) const override {
        return inner_->load_graph_migration_capsule(owner, source, head);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner, std::string_view run_id) const override {
        return inner_->load_execution_lease(owner, run_id);
    }
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view expected_head, std::uint64_t expected_fence,
        ProgramTransitionPublication pub) override {
        if (before_publish) before_publish(pub);
        return inner_->compare_publish(owner, expected_head, expected_fence, std::move(pub));
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view expected_head, std::uint64_t expected_fence,
        ProgramTransitionPublication pub, std::optional<ProgramExecutionLease> lease,
        std::optional<ProgramExecutionLease> next_lease) override {
        if (before_publish) before_publish(pub);
        return inner_->compare_publish_execution(owner, expected_head, expected_fence,
                                                 std::move(pub), std::move(lease),
                                                 std::move(next_lease));
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view expected_head, std::uint64_t expected_fence,
        ProgramTransitionPublication pub, const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule, const ProgramExecutionLease& lease) override {
        if (before_publish) before_publish(pub);
        return inner_->compare_publish_graph_safe_point(owner, expected_head, expected_fence,
                                                        std::move(pub), evidence, capsule, lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner, std::string_view run_id, std::string_view expected_head,
        std::uint64_t expected_fence) override {
        return inner_->compare_publish_takeover(owner, run_id, expected_head, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner, std::string_view run_id, std::string_view expected_head,
        std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        return inner_->compare_publish_takeover_execution(owner, run_id, expected_head,
                                                          expected_fence,
                                                          std::move(expected_lease));
    }

private:
    std::shared_ptr<ProgramTransitionStore>         raw_;
    std::shared_ptr<BlockingProgramTransitionStore> inner_;
};

class FaultyCompareUpdateFragmentStore final : public SyncTaskGraphFragmentStore {
public:
    explicit FaultyCompareUpdateFragmentStore(std::shared_ptr<TaskGraphFragmentStore> inner)
        : inner_(std::make_shared<BlockingTaskGraphFragmentStore>(std::move(inner))) {}

    std::function<std::optional<TaskGraphPublishResult>(std::string_view, std::uint64_t,
                                                        const TaskGraphFragmentRecord&)>
        on_compare_update;

    TaskGraphPublishResult publish_sync(const TaskGraphFragmentRecord& record) override {
        return inner_->publish(record);
    }
    std::optional<TaskGraphFragmentRecord> load_sync(std::string_view id) const override {
        return inner_->load(id);
    }
    std::optional<TaskGraphFragmentRecord> find_published_lineage_sync(
        std::string_view owner, std::string_view parent, std::string_view operation) const override {
        return inner_->find_published_lineage(owner, parent, operation);
    }
    std::optional<TaskGraphFragmentRecord> find_published_sync(
        std::string_view owner, std::string_view parent, std::string_view operation,
        std::string_view proposal) const override {
        return inner_->find_published(owner, parent, operation, proposal);
    }
    TaskGraphPublishResult compare_update_sync(std::string_view id, std::uint64_t expected_rev,
                                               const TaskGraphFragmentRecord& record) override {
        if (on_compare_update) {
            if (auto custom = on_compare_update(id, expected_rev, record)) return *custom;
        }
        return inner_->compare_update(id, expected_rev, record);
    }

private:
    std::shared_ptr<BlockingTaskGraphFragmentStore> inner_;
};

class ExpandPauseFenceConflictCheckpointStore final : public CheckpointStore {
public:
    explicit ExpandPauseFenceConflictCheckpointStore(std::shared_ptr<CheckpointStore> inner)
        : inner_(std::move(inner)) {}

    std::function<bool(const Checkpoint&, const CheckpointWriteFence&)> should_conflict;
    std::atomic<bool> armed{false};
    std::atomic<int>  conflicts_injected{0};

    bool supports_write_fence() const override { return inner_->supports_write_fence(); }

    void save(const Checkpoint& checkpoint) override { inner_->save(checkpoint); }
    void save(const Checkpoint& checkpoint, const CheckpointWriteFence& fence) override {
        if (fence.active() && should_conflict && should_conflict(checkpoint, fence) &&
            armed.exchange(false, std::memory_order_acq_rel)) {
            conflicts_injected.fetch_add(1, std::memory_order_acq_rel);
            throw CheckpointWriteFenceError(
                CheckpointWriteFenceRefusal{fence.owner_scope, fence.run_id, fence.fence, fence.fence + 1});
        }
        inner_->save(checkpoint, fence);
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint& checkpoint) override {
        inner_->publish_managed_budget_checkpoint(lease, checkpoint);
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint& checkpoint,
                                           const CheckpointWriteFence& fence) override {
        inner_->publish_managed_budget_checkpoint(lease, checkpoint, fence);
    }
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override {
        inner_->put_writes(thread_id, parent_checkpoint_id, write);
    }
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override {
        inner_->put_writes(thread_id, parent_checkpoint_id, write, fence);
    }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        return inner_->load_latest(thread_id);
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        return inner_->load_by_id(id);
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        return inner_->list(thread_id, limit);
    }
    void delete_thread(const std::string& thread_id) override { inner_->delete_thread(thread_id); }
    void delete_thread(const std::string& thread_id, const CheckpointWriteFence& fence) override {
        inner_->delete_thread(thread_id, fence);
    }
    std::vector<PendingWrite> get_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id) override {
        return inner_->get_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        inner_->clear_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override {
        inner_->clear_writes(thread_id, parent_checkpoint_id, fence);
    }
    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t      min_fence) override {
        return inner_->raise_fence(owner_scope, run_id, min_fence);
    }
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override {
        return inner_->load_fence(owner_scope, run_id);
    }
    bool commits_step_atomically() const noexcept override {
        return inner_->commits_step_atomically();
    }
    CheckpointDurability durability() const noexcept override { return inner_->durability(); }
    bool requires_managed_budget(const std::string& thread_id) override {
        return inner_->requires_managed_budget(thread_id);
    }
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope,
        const std::string&             expected_checkpoint_id,
        const std::string&             expected_checkpoint_commitment) override {
        return inner_->acquire_managed_budget_lease(scope, expected_checkpoint_id,
                                                    expected_checkpoint_commitment);
    }
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope,
        const std::string&             expected_checkpoint_id,
        const std::string&             expected_checkpoint_commitment,
        const CheckpointWriteFence&    fence) override {
        return inner_->acquire_managed_budget_lease(scope, expected_checkpoint_id,
                                                    expected_checkpoint_commitment, fence);
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string&                              effect_id,
        std::uint64_t                                   exact_claim_amount,
        const std::string&                              prepared_request_digest) override {
        return inner_->begin_managed_budget_effect(lease, effect_id, exact_claim_amount,
                                                   prepared_request_digest);
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string&                              effect_id,
        std::uint64_t                                   exact_claim_amount,
        const std::string&                              prepared_request_digest,
        const CheckpointWriteFence&                     fence) override {
        return inner_->begin_managed_budget_effect(lease, effect_id, exact_claim_amount,
                                                   prepared_request_digest, fence);
    }
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                      const ManagedBudgetEffectReceipt&               effect,
                                      sp::runtime::Result                             genuine_outcome,
                                      const neograph::UsageAccumulator::AuthoritySnapshot& authority) override {
        inner_->settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority);
    }
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                      const ManagedBudgetEffectReceipt&               effect,
                                      sp::runtime::Result                             genuine_outcome,
                                      const neograph::UsageAccumulator::AuthoritySnapshot& authority,
                                      const CheckpointWriteFence&                     fence) override {
        inner_->settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority,
                                             fence);
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override {
        inner_->release_managed_budget_lease(lease);
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                      const CheckpointWriteFence&                     fence) override {
        inner_->release_managed_budget_lease(lease, fence);
    }
    bool retains_native_checkpoint() const noexcept override {
        return inner_->retains_native_checkpoint();
    }
    void publish_managed_budget_fork(const Checkpoint& authenticated_source,
                                     const Checkpoint& genuine_shared_bank_fork) override {
        inner_->publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork);
    }
    void publish_managed_budget_fork(const Checkpoint&           authenticated_source,
                                     const Checkpoint&           genuine_shared_bank_fork,
                                     const CheckpointWriteFence& fence) override {
        inner_->publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork, fence);
    }

private:
    std::shared_ptr<CheckpointStore> inner_;
};

std::vector<std::string> retain_paused_child_backends() {
    std::vector<std::string> backends{"Memory"};
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
    backends.push_back("SQLite");
#endif
    return backends;
}

}  // namespace

TEST(TaskGraphExpansionPause,
     ExpandTaskGraphRetainsPausedChildWhenParentPausePublicationFails) {
    for (const auto& backend : retain_paused_child_backends()) {
        SCOPED_TRACE(backend);
        const auto db = neograph::graph::test_support::unique_temp_path(
                            "neograph-expand-pause-pub-fail-", ".db")
                            .string();
        auto raw_transitions = make_expansion_transition_backend(backend, db);
        const TransitionStoreHandle raw_handle(raw_transitions);
        auto intercept       = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);

        ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), intercept);
        h.reset_observations();

        std::atomic<bool> threw{false};
        intercept->before_publish = [&](const ProgramTransitionPublication& pub) {
            if (pub.run_record.child_depth() == 0U &&
                pub.run_record.continuation().state == ContinuationState::Interrupted &&
                !threw.exchange(true, std::memory_order_acq_rel)) {
                throw std::runtime_error("simulated expand parent pause publication failure");
            }
        };

        auto handle = h.start(
            proposal_of({task("ask_task", "ask/v1"), task("dep_task", "ok/v1", {"ask_task"})}),
            RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
        const std::string parent_run_id = handle.run_id();
        const auto first_res = handle.wait();
        ASSERT_TRUE(threw.load(std::memory_order_acquire));
        EXPECT_EQ(first_res.status(), ProgramTerminalStatus::Failed)
            << first_res.serialize_canonical();
        intercept->before_publish = {};

        const auto parent_stored = raw_handle->load("tenant:runtime", parent_run_id);
        ASSERT_TRUE(parent_stored.has_value());
        EXPECT_EQ(parent_stored->continuation().state, ContinuationState::Running);

        const auto relations = child_relations_of(h.fixture, parent_run_id);
        ASSERT_EQ(relations.size(), 1U);
        const auto& child_rel = relations.front().child();
        EXPECT_EQ(child_rel.state, ProgramChildState::Dispatched);
        ASSERT_TRUE(child_rel.terminal_result.has_value());
        EXPECT_EQ(child_rel.terminal_result->status(), ProgramTerminalStatus::Interrupted);

        const auto child_stored = raw_handle->load("tenant:runtime", child_rel.child_run_id);
        ASSERT_TRUE(child_stored.has_value());
        EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);

        h.fixture.runtime.reset();
        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        auto                  second      = h.second_runtime(raw_transitions);
        const auto            reconnected = second->reconnect("tenant:runtime", parent_run_id).wait();
        ASSERT_EQ(reconnected.status(), ProgramTerminalStatus::Interrupted)
            << reconnected.serialize_canonical();
        wait_for_pause_wake(wakes, h.fixture, parent_run_id);
        EXPECT_EQ(answer(*second, child_rel, json{{"decision", "approved"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed =
            wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
            << completed.serialize_canonical();
    }
}

TEST(TaskGraphExpansionPause,
     ExpandTaskGraphRetainsPausedChildWhenActiveTaskFragmentUpdateFails) {
    for (const auto& backend : retain_paused_child_backends()) {
        SCOPED_TRACE(backend);
        // Subcase A: post-batch Active update with child_run_id throws (covers both ask and reconcile child).
        for (const char* tmpl : {"ask/v1", "reconcile/v1"}) {
            SCOPED_TRACE(tmpl);
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-frag-post-", ".db")
                                .string();
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);
            ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), raw_transitions);
            h.reset_observations();

            auto faulty_fragments =
                std::make_shared<FaultyCompareUpdateFragmentStore>(h.fixture.task_graph_fragments);
            std::atomic<bool> threw{false};
            faulty_fragments->on_compare_update =
                [&](std::string_view, std::uint64_t, const TaskGraphFragmentRecord& rec)
                -> std::optional<TaskGraphPublishResult> {
                const auto& t = task_record(rec, "ask_task");
                if (t.state == TaskGraphTaskState::Active && t.child_run_id.has_value() &&
                    !threw.exchange(true, std::memory_order_acq_rel)) {
                    throw std::runtime_error("simulated fragment compare_update failure");
                }
                return std::nullopt;
            };
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            auto handle = h.start(
                proposal_of({task("ask_task", tmpl), task("dep_task", "ok/v1", {"ask_task"})}),
                RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
            const auto result = handle.wait();
            ASSERT_TRUE(threw.load(std::memory_order_acquire));
            EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();

            const auto relations = child_relations_of(h.fixture, handle.run_id());
            ASSERT_EQ(relations.size(), 1U);
            const auto& child_rel = relations.front().child();
            EXPECT_EQ(child_rel.state, ProgramChildState::Dispatched);
            ASSERT_TRUE(child_rel.terminal_result.has_value());
            EXPECT_EQ(child_rel.terminal_result->status(), ProgramTerminalStatus::Interrupted);

            const auto child_stored =
                raw_handle->load("tenant:runtime", child_rel.child_run_id);
            ASSERT_TRUE(child_stored.has_value());
            EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);
            EXPECT_TRUE(child_stored->pending_input().has_value());

            EXPECT_TRUE(h.fixture.runtime->reconnect("tenant:runtime", child_rel.child_run_id).cancel());
            const auto child_cancelled =
                raw_handle->load("tenant:runtime", child_rel.child_run_id);
            ASSERT_TRUE(child_cancelled.has_value());
            EXPECT_EQ(child_cancelled->continuation().state, ContinuationState::Cancelled);
        }

        // Subcase B: post-batch Active update returns Conflict (P_EXPAND_CAS).
        {
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-frag-cas-", ".db")
                                .string();
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);
            ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), raw_transitions);
            h.reset_observations();

            auto faulty_fragments =
                std::make_shared<FaultyCompareUpdateFragmentStore>(h.fixture.task_graph_fragments);
            std::atomic<bool> conflicted{false};
            faulty_fragments->on_compare_update =
                [&](std::string_view, std::uint64_t, const TaskGraphFragmentRecord& rec)
                -> std::optional<TaskGraphPublishResult> {
                const auto& t = task_record(rec, "ask_task");
                if (t.state == TaskGraphTaskState::Active && t.child_run_id.has_value() &&
                    !conflicted.exchange(true, std::memory_order_acq_rel)) {
                    return TaskGraphPublishResult::Conflict;
                }
                return std::nullopt;
            };
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            auto handle = h.start(
                proposal_of({task("ask_task", "ask/v1"), task("dep_task", "ok/v1", {"ask_task"})}),
                RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
            const auto result = handle.wait();
            ASSERT_TRUE(conflicted.load(std::memory_order_acquire));
            EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();
            ASSERT_TRUE(result.failure().has_value());
            EXPECT_EQ(result.failure()->code, "P_EXPAND_CAS");

            const auto relations = child_relations_of(h.fixture, handle.run_id());
            ASSERT_EQ(relations.size(), 1U);
            const auto& child_rel = relations.front().child();
            EXPECT_EQ(child_rel.state, ProgramChildState::Dispatched);
            ASSERT_TRUE(child_rel.terminal_result.has_value());
            EXPECT_EQ(child_rel.terminal_result->status(), ProgramTerminalStatus::Interrupted);

            const auto child_stored =
                raw_handle->load("tenant:runtime", child_rel.child_run_id);
            ASSERT_TRUE(child_stored.has_value());
            EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);
        }

        // Subcase C: mid-batch dispatch throws while a sibling ready task has already paused.
        {
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-frag-midbatch-", ".db")
                                .string();
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);
            auto intercept       = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);
            ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), intercept);
            h.reset_observations();

            std::mutex              ask_paused_mutex;
            std::condition_variable ask_paused_cv;
            bool                    ask_child_paused = false;
            std::string             paused_child_id;
            intercept->after_relation_write = [&](std::string_view, const ProgramChildRecord& rec, bool) {
                if (rec.terminal_result &&
                    rec.terminal_result->status() == ProgramTerminalStatus::Interrupted) {
                    std::lock_guard lock(ask_paused_mutex);
                    paused_child_id  = rec.child_run_id;
                    ask_child_paused = true;
                    ask_paused_cv.notify_all();
                }
            };

            auto faulty_fragments =
                std::make_shared<FaultyCompareUpdateFragmentStore>(h.fixture.task_graph_fragments);
            std::atomic<bool> threw{false};
            faulty_fragments->on_compare_update =
                [&](std::string_view, std::uint64_t, const TaskGraphFragmentRecord& rec)
                -> std::optional<TaskGraphPublishResult> {
                const auto& tb = task_record(rec, "ok_b");
                if (tb.state == TaskGraphTaskState::Active && !tb.child_run_id.has_value() &&
                    !threw.exchange(true, std::memory_order_acq_rel)) {
                    std::unique_lock lock(ask_paused_mutex);
                    ask_paused_cv.wait_for(lock, std::chrono::seconds(10),
                                           [&] { return ask_child_paused; });
                    throw std::runtime_error("simulated mid-batch fragment compare_update failure");
                }
                return std::nullopt;
            };
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            auto handle = h.start(
                proposal_of({task("ask_a", "ask/v1"), task("ok_b", "ok/v1")}),
                RunOptions{.concurrency = 2, .failure_policy = "collect", .max_operations = 4});
            const std::string parent_run_id = handle.run_id();
            const auto result = handle.wait();
            ASSERT_TRUE(threw.load(std::memory_order_acquire));
            EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();
            ASSERT_FALSE(paused_child_id.empty());

            const auto child_stored = raw_handle->load("tenant:runtime", paused_child_id);
            ASSERT_TRUE(child_stored.has_value());
            EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);

            const auto relations = child_relations_of(h.fixture, parent_run_id);
            const auto& row      = child_row_of(relations, paused_child_id);
            EXPECT_EQ(row.state, ProgramChildState::Dispatched);
            ASSERT_TRUE(row.terminal_result.has_value());
            EXPECT_EQ(row.terminal_result->status(), ProgramTerminalStatus::Interrupted);

            EXPECT_TRUE(h.fixture.runtime->reconnect("tenant:runtime", paused_child_id).cancel());
            const auto cancelled = raw_handle->load("tenant:runtime", paused_child_id);
            ASSERT_TRUE(cancelled.has_value());
            EXPECT_EQ(cancelled->continuation().state, ContinuationState::Cancelled);
        }
    }
}

TEST(TaskGraphExpansionPause,
     ExpandTaskGraphRetainsPausedChildWhenParentPauseCheckpointFenceConflicts) {
    for (const auto& backend : retain_paused_child_backends()) {
        SCOPED_TRACE(backend);
        const auto db = neograph::graph::test_support::unique_temp_path(
                            "neograph-expand-pause-fence-", ".db")
                            .string();
        auto checkpoints = std::make_shared<ExpandPauseFenceConflictCheckpointStore>(
            make_expansion_checkpoint_backend(backend, db));
        auto raw_transitions = make_expansion_transition_backend(backend, db);
        const TransitionStoreHandle raw_handle(raw_transitions);
        auto intercept = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);
        std::mutex  root_id_mutex;
        std::string observed_parent_run_id;
        intercept->before_publish = [&](const ProgramTransitionPublication& pub) {
            if (pub.run_record.child_depth() == 0U) {
                std::lock_guard lock(root_id_mutex);
                if (observed_parent_run_id.empty()) {
                    observed_parent_run_id = pub.run_record.run_id();
                }
            }
        };
        ExpansionHarness h(checkpoints, intercept);
        h.reset_observations();

        checkpoints->should_conflict = [&](const Checkpoint& cp, const CheckpointWriteFence& fence) {
            if (!cp.metadata.is_object() ||
                cp.metadata.value("neograph_program", std::string{}) != "terminal") {
                return false;
            }
            std::lock_guard lock(root_id_mutex);
            return !observed_parent_run_id.empty() && fence.run_id == observed_parent_run_id;
        };
        checkpoints->armed.store(true, std::memory_order_release);

        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        auto handle = h.start(
            proposal_of({task("ask_task", "ask/v1"), task("dep_task", "ok/v1", {"ask_task"})}),
            RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
        const std::string parent_run_id = handle.run_id();
        const auto paused  = handle.wait();
        EXPECT_EQ(checkpoints->conflicts_injected.load(std::memory_order_acquire), 1);
        ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted)
            << paused.serialize_canonical();
        wait_for_pause_wake(wakes, h.fixture, parent_run_id);

        const auto relations = child_relations_of(h.fixture, parent_run_id);
        ASSERT_EQ(relations.size(), 1U);
        const auto& child_rel = relations.front().child();
        EXPECT_EQ(child_rel.state, ProgramChildState::Dispatched);
        ASSERT_TRUE(child_rel.terminal_result.has_value());
        EXPECT_EQ(child_rel.terminal_result->status(), ProgramTerminalStatus::Interrupted);

        const auto child_stored = raw_handle->load("tenant:runtime", child_rel.child_run_id);
        ASSERT_TRUE(child_stored.has_value());
        EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);

        EXPECT_EQ(answer(h.fixture, child_rel, json{{"decision", "recovered"}}).status(),
                  ProgramTerminalStatus::Completed);
        const auto completed = wait_until_continued(h.fixture, wakes, finished, parent_run_id);
        ASSERT_EQ(completed.status(), ProgramTerminalStatus::Completed)
            << completed.serialize_canonical();
    }
}

TEST(ParallelMapPause, ParallelMapRetainsPausedChildWhenSiblingWorkerThrowsStoreError) {
    auto raw_transitions = std::make_shared<InMemoryProgramTransitionStore>();
    const TransitionStoreHandle raw_handle(raw_transitions);
    auto intercept       = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);
    ExpansionHarness h({}, intercept);
    h.reset_observations();

    std::mutex              paused_mutex;
    std::condition_variable paused_cv;
    bool                    item0_paused = false;
    std::string             paused_child_id;
    std::atomic<bool>       threw{false};

    intercept->after_relation_write = [&](std::string_view, const ProgramChildRecord& rec, bool) {
        if (rec.terminal_result &&
            rec.terminal_result->status() == ProgramTerminalStatus::Interrupted) {
            std::lock_guard lock(paused_mutex);
            paused_child_id = rec.child_run_id;
            item0_paused    = true;
            paused_cv.notify_all();
        }
    };
    intercept->before_publish = [&](const ProgramTransitionPublication& pub) {
        if (pub.run_record.child_depth() == 1U &&
            pub.run_record.continuation().state == ContinuationState::Running &&
            pub.run_record.invocation().input.contains("item") &&
            pub.run_record.invocation().input["item"].contains("act") &&
            pub.run_record.invocation().input["item"]["act"] == "ok") {
            std::unique_lock lock(paused_mutex);
            paused_cv.wait_for(lock, std::chrono::seconds(10), [&] { return item0_paused; });
            if (!threw.exchange(true, std::memory_order_acq_rel)) {
                throw std::runtime_error("simulated sibling child publication failure");
            }
        }
    };

    const json items = json::array({json{{"act", "ask"}}, json{{"act", "ok"}}});
    auto       handle =
        h.start_map(items, MapOptions{.failure_policy = "collect", .max_in_flight = 2});
    const std::string parent_run_id = handle.run_id();
    const auto result = handle.wait();
    ASSERT_TRUE(threw.load(std::memory_order_acquire));
    EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();
    ASSERT_FALSE(paused_child_id.empty());

    const auto child_stored = raw_handle->load("tenant:runtime", paused_child_id);
    ASSERT_TRUE(child_stored.has_value());
    EXPECT_EQ(child_stored->continuation().state, ContinuationState::Interrupted);

    const auto relations = child_relations_of(h.fixture, parent_run_id);
    const auto& row      = child_row_of(relations, paused_child_id);
    EXPECT_EQ(row.state, ProgramChildState::Dispatched);
    ASSERT_TRUE(row.terminal_result.has_value());
    EXPECT_EQ(row.terminal_result->status(), ProgramTerminalStatus::Interrupted);

    EXPECT_TRUE(h.fixture.runtime->reconnect("tenant:runtime", paused_child_id).cancel());
    const auto cancelled = raw_handle->load("tenant:runtime", paused_child_id);
    ASSERT_TRUE(cancelled.has_value());
    EXPECT_EQ(cancelled->continuation().state, ContinuationState::Cancelled);
}

namespace {

class ExpansionFaultCheckpointStore final : public CheckpointStore {
public:
    explicit ExpansionFaultCheckpointStore(std::shared_ptr<CheckpointStore> inner)
        : inner_(std::move(inner)) {}

    std::function<void(const Checkpoint&)> before_save;
    std::function<void(const Checkpoint&)> after_save;

    bool supports_write_fence() const override { return inner_->supports_write_fence(); }

    void save(const Checkpoint& checkpoint) override {
        if (before_save) before_save(checkpoint);
        inner_->save(checkpoint);
        if (after_save) after_save(checkpoint);
    }
    void save(const Checkpoint& checkpoint, const CheckpointWriteFence& fence) override {
        if (before_save) before_save(checkpoint);
        inner_->save(checkpoint, fence);
        if (after_save) after_save(checkpoint);
    }
    asio::awaitable<void> save_async(const Checkpoint& checkpoint) override {
        if (before_save) before_save(checkpoint);
        co_await inner_->save_async(checkpoint);
        if (after_save) after_save(checkpoint);
    }
    asio::awaitable<void> save_async(const Checkpoint& checkpoint,
                                     CheckpointWriteFence fence) override {
        if (before_save) before_save(checkpoint);
        co_await inner_->save_async(checkpoint, std::move(fence));
        if (after_save) after_save(checkpoint);
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint& checkpoint) override {
        if (before_save) before_save(checkpoint);
        inner_->publish_managed_budget_checkpoint(lease, checkpoint);
        if (after_save) after_save(checkpoint);
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                           const Checkpoint& checkpoint,
                                           const CheckpointWriteFence& fence) override {
        if (before_save) before_save(checkpoint);
        inner_->publish_managed_budget_checkpoint(lease, checkpoint, fence);
        if (after_save) after_save(checkpoint);
    }
    void commit_step(const Checkpoint& checkpoint,
                     const std::shared_ptr<OwnedManagedBudgetLease>& lease = {},
                     const std::string& clear_writes_parent_id = {}) override {
        if (before_save) before_save(checkpoint);
        inner_->commit_step(checkpoint, lease, clear_writes_parent_id);
        if (after_save) after_save(checkpoint);
    }
    void commit_step(const Checkpoint& checkpoint,
                     const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                     const std::string& clear_writes_parent_id,
                     const CheckpointWriteFence& fence) override {
        if (before_save) before_save(checkpoint);
        inner_->commit_step(checkpoint, lease, clear_writes_parent_id, fence);
        if (after_save) after_save(checkpoint);
    }
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> lease = {},
        std::string clear_writes_parent_id = {}) override {
        const auto copy = checkpoint;
        if (before_save) before_save(copy);
        co_await inner_->commit_step_async(std::move(checkpoint), std::move(lease),
                                           std::move(clear_writes_parent_id));
        if (after_save) after_save(copy);
    }
    asio::awaitable<void> commit_step_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override {
        const auto copy = checkpoint;
        if (before_save) before_save(copy);
        co_await inner_->commit_step_async(std::move(checkpoint), std::move(lease),
                                           std::move(clear_writes_parent_id), std::move(fence));
        if (after_save) after_save(copy);
    }
    void commit_step_interior(const Checkpoint& checkpoint,
                              const std::shared_ptr<OwnedManagedBudgetLease>& lease = {},
                              const std::string& clear_writes_parent_id = {}) override {
        if (before_save) before_save(checkpoint);
        inner_->commit_step_interior(checkpoint, lease, clear_writes_parent_id);
        if (after_save) after_save(checkpoint);
    }
    void commit_step_interior(const Checkpoint& checkpoint,
                              const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                              const std::string& clear_writes_parent_id,
                              const CheckpointWriteFence& fence) override {
        if (before_save) before_save(checkpoint);
        inner_->commit_step_interior(checkpoint, lease, clear_writes_parent_id, fence);
        if (after_save) after_save(checkpoint);
    }
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> lease = {},
        std::string clear_writes_parent_id = {}) override {
        const auto copy = checkpoint;
        if (before_save) before_save(copy);
        co_await inner_->commit_step_interior_async(std::move(checkpoint), std::move(lease),
                                                    std::move(clear_writes_parent_id));
        if (after_save) after_save(copy);
    }
    asio::awaitable<void> commit_step_interior_async(
        Checkpoint checkpoint,
        std::shared_ptr<OwnedManagedBudgetLease> lease,
        std::string clear_writes_parent_id,
        CheckpointWriteFence fence) override {
        const auto copy = checkpoint;
        if (before_save) before_save(copy);
        co_await inner_->commit_step_interior_async(std::move(checkpoint), std::move(lease),
                                                    std::move(clear_writes_parent_id),
                                                    std::move(fence));
        if (after_save) after_save(copy);
    }
    void sync_barrier() override { inner_->sync_barrier(); }
    asio::awaitable<void> sync_barrier_async() override { co_await inner_->sync_barrier_async(); }
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override {
        inner_->put_writes(thread_id, parent_checkpoint_id, write);
    }
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override {
        inner_->put_writes(thread_id, parent_checkpoint_id, write, fence);
    }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        return inner_->load_latest(thread_id);
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        return inner_->load_by_id(id);
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        return inner_->list(thread_id, limit);
    }
    void delete_thread(const std::string& thread_id) override { inner_->delete_thread(thread_id); }
    void delete_thread(const std::string& thread_id, const CheckpointWriteFence& fence) override {
        inner_->delete_thread(thread_id, fence);
    }
    std::vector<PendingWrite> get_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id) override {
        return inner_->get_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        inner_->clear_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override {
        inner_->clear_writes(thread_id, parent_checkpoint_id, fence);
    }
    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t      min_fence) override {
        return inner_->raise_fence(owner_scope, run_id, min_fence);
    }
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override {
        return inner_->load_fence(owner_scope, run_id);
    }
    bool commits_step_atomically() const noexcept override {
        return inner_->commits_step_atomically();
    }
    CheckpointDurability durability() const noexcept override { return inner_->durability(); }
    bool requires_managed_budget(const std::string& thread_id) override {
        return inner_->requires_managed_budget(thread_id);
    }
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope,
        const std::string&             expected_checkpoint_id,
        const std::string&             expected_checkpoint_commitment) override {
        return inner_->acquire_managed_budget_lease(scope, expected_checkpoint_id,
                                                    expected_checkpoint_commitment);
    }
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope,
        const std::string&             expected_checkpoint_id,
        const std::string&             expected_checkpoint_commitment,
        const CheckpointWriteFence&    fence) override {
        return inner_->acquire_managed_budget_lease(scope, expected_checkpoint_id,
                                                    expected_checkpoint_commitment, fence);
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string&                              effect_id,
        std::uint64_t                                   exact_claim_amount,
        const std::string&                              prepared_request_digest) override {
        return inner_->begin_managed_budget_effect(lease, effect_id, exact_claim_amount,
                                                   prepared_request_digest);
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const std::string&                              effect_id,
        std::uint64_t                                   exact_claim_amount,
        const std::string&                              prepared_request_digest,
        const CheckpointWriteFence&                     fence) override {
        return inner_->begin_managed_budget_effect(lease, effect_id, exact_claim_amount,
                                                   prepared_request_digest, fence);
    }
    void settle_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt&               effect,
        sp::runtime::Result                             genuine_outcome,
        const neograph::UsageAccumulator::AuthoritySnapshot& authority) override {
        inner_->settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority);
    }
    void settle_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt&               effect,
        sp::runtime::Result                             genuine_outcome,
        const neograph::UsageAccumulator::AuthoritySnapshot& authority,
        const CheckpointWriteFence&                     fence) override {
        inner_->settle_managed_budget_effect(lease, effect, std::move(genuine_outcome), authority,
                                             fence);
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override {
        inner_->release_managed_budget_lease(lease);
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
                                      const CheckpointWriteFence&                     fence) override {
        inner_->release_managed_budget_lease(lease, fence);
    }
    bool retains_native_checkpoint() const noexcept override {
        return inner_->retains_native_checkpoint();
    }
    void publish_managed_budget_fork(const Checkpoint& authenticated_source,
                                     const Checkpoint& genuine_shared_bank_fork) override {
        inner_->publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork);
    }
    void publish_managed_budget_fork(const Checkpoint&           authenticated_source,
                                     const Checkpoint&           genuine_shared_bank_fork,
                                     const CheckpointWriteFence& fence) override {
        inner_->publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork, fence);
    }

private:
    std::shared_ptr<CheckpointStore> inner_;
};

class ThrowingExpansionFragmentStore final : public SyncTaskGraphFragmentStore {
public:
    explicit ThrowingExpansionFragmentStore(std::shared_ptr<TaskGraphFragmentStore> inner)
        : inner_(std::make_shared<BlockingTaskGraphFragmentStore>(std::move(inner))) {}

    std::function<void(const TaskGraphFragmentRecord&)>                           before_publish;
    std::function<void(std::string_view, std::uint64_t, const TaskGraphFragmentRecord&)>
        before_compare_update;
    std::function<void(std::string_view, std::uint64_t, const TaskGraphFragmentRecord&)>
        after_compare_update;

    TaskGraphPublishResult publish_sync(const TaskGraphFragmentRecord& record) override {
        if (before_publish) before_publish(record);
        return inner_->publish(record);
    }
    std::optional<TaskGraphFragmentRecord> load_sync(std::string_view id) const override {
        return inner_->load(id);
    }
    std::optional<TaskGraphFragmentRecord> find_published_lineage_sync(
        std::string_view owner, std::string_view parent, std::string_view operation) const override {
        return inner_->find_published_lineage(owner, parent, operation);
    }
    std::optional<TaskGraphFragmentRecord> find_published_sync(
        std::string_view owner, std::string_view parent, std::string_view operation,
        std::string_view proposal) const override {
        return inner_->find_published(owner, parent, operation, proposal);
    }
    TaskGraphPublishResult compare_update_sync(std::string_view id, std::uint64_t expected_rev,
                                               const TaskGraphFragmentRecord& record) override {
        if (before_compare_update) before_compare_update(id, expected_rev, record);
        const auto res = inner_->compare_update(id, expected_rev, record);
        if (after_compare_update &&
            (res == TaskGraphPublishResult::Published ||
             res == TaskGraphPublishResult::AlreadyPresent)) {
            after_compare_update(id, expected_rev, record);
        }
        return res;
    }

private:
    std::shared_ptr<BlockingTaskGraphFragmentStore> inner_;
};

void expect_expand_end_not_stored(const ProgramResult& result) {
    EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();
    const auto failure = result.failure();
    ASSERT_TRUE(failure.has_value()) << result.serialize_canonical();
    EXPECT_EQ(failure->code, "P_JOURNAL_CONFLICT") << result.serialize_canonical();
    const auto& witness = failure->witness;
    ASSERT_TRUE(witness.is_object() && witness.contains("end_not_stored")) << witness.dump();
    EXPECT_EQ(witness["end_not_stored"].value("kind", std::string()), "journal") << witness.dump();
    EXPECT_EQ(witness["end_not_stored"].value("code", std::string()), "P_JOURNAL_CONFLICT")
        << witness.dump();
}

}  // namespace

TEST(TaskGraphExpansionPause,
     ExpansionTransientCompareUpdateAndChildCheckpointLeaveRunRecoverable) {
    for (const auto& backend : expansion_reservation_backends()) {
        if (backend == "PostgreSQL" && !expansion_postgres_test_url()) continue;
        SCOPED_TRACE(backend);
        // Subcase A: transient fragment compare_update failure (both before and after mutating).
        for (const bool throw_after_commit : {false, true}) {
            SCOPED_TRACE(throw_after_commit ? "frag_after" : "frag_before");
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-frag-recover-", ".db")
                                .string();
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);
            ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), raw_transitions);
            h.reset_observations();

            auto faulty_fragments =
                std::make_shared<ThrowingExpansionFragmentStore>(h.fixture.task_graph_fragments);
            std::atomic<bool> threw{false};
            auto inject = [&](std::string_view, std::uint64_t, const TaskGraphFragmentRecord& rec) {
                const auto& t = task_record(rec, "t1");
                if (t.state == TaskGraphTaskState::Active &&
                    !threw.exchange(true, std::memory_order_acq_rel)) {
                    throw std::runtime_error("simulated transient fragment compare_update failure");
                }
            };
            if (throw_after_commit)
                faulty_fragments->after_compare_update = inject;
            else
                faulty_fragments->before_compare_update = inject;
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            auto handle = h.start(
                proposal_of({task("t1", "ok/v1")}),
                RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
            const std::string parent_run_id = handle.run_id();
            const auto        first_result  = handle.wait();
            ASSERT_TRUE(threw.load(std::memory_order_acquire));
            expect_expand_end_not_stored(first_result);

            faulty_fragments->before_compare_update = {};
            faulty_fragments->after_compare_update  = {};
            const auto stored = raw_handle->load("tenant:runtime", parent_run_id);
            ASSERT_TRUE(stored.has_value());
            EXPECT_EQ(stored->continuation().state, ContinuationState::Running);

            h.fixture.runtime.reset();
            auto       second    = h.second_runtime(raw_transitions);
            const auto recovered = second->reconnect("tenant:runtime", parent_run_id).wait();
            EXPECT_EQ(recovered.status(), ProgramTerminalStatus::Completed)
                << recovered.serialize_canonical();
        }

        // Subcase B: transient expansion-child initial checkpoint failure (before and after commit).
        for (const bool throw_after_commit : {false, true}) {
            SCOPED_TRACE(throw_after_commit ? "child_ckpt_after" : "child_ckpt_before");
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-child-ckpt-", ".db")
                                .string();
            auto raw_checkpoints = make_expansion_checkpoint_backend(backend, db);
            auto checkpoints = std::make_shared<ExpansionFaultCheckpointStore>(raw_checkpoints);
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);
            auto intercept = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);

            std::mutex            parent_mutex;
            bool                  child_spawned = false;
            std::string           child_run_id;
            std::set<std::string> parent_threads;
            std::atomic<bool>     threw{false};
            intercept->before_publish = [&](const ProgramTransitionPublication& pub) {
                if (pub.run_record.child_depth() == 1U) {
                    std::lock_guard lock(parent_mutex);
                    child_spawned = true;
                    if (child_run_id.empty()) child_run_id = pub.run_record.run_id();
                }
            };

            ExpansionHarness h(checkpoints, intercept);
            h.reset_observations();

            auto inject = [&](const Checkpoint& cp) {
                std::lock_guard lock(parent_mutex);
                if (!child_spawned) {
                    parent_threads.insert(cp.thread_id);
                    return;
                }
                if (parent_threads.count(cp.thread_id) == 0 &&
                    !threw.exchange(true, std::memory_order_acq_rel)) {
                    throw std::runtime_error("simulated expansion child initial checkpoint failure");
                }
            };
            if (throw_after_commit)
                checkpoints->after_save = inject;
            else
                checkpoints->before_save = inject;

            auto handle = h.start(
                proposal_of({task("t1", "ok/v1")}),
                RunOptions{.concurrency = 1, .failure_policy = "collect", .max_operations = 4});
            const std::string root_run_id  = handle.run_id();
            const auto        first_result = handle.wait();
            ASSERT_TRUE(threw.load(std::memory_order_acquire));
            expect_expand_end_not_stored(first_result);

            checkpoints->before_save  = {};
            checkpoints->after_save   = {};
            intercept->before_publish = {};
            const auto stored         = raw_handle->load("tenant:runtime", root_run_id);
            ASSERT_TRUE(stored.has_value());
            EXPECT_EQ(stored->continuation().state, ContinuationState::Running);

            h.fixture.runtime.reset();
            auto second = h.second_runtime(raw_transitions);
            if (throw_after_commit) {
                const auto recovered = second->reconnect("tenant:runtime", root_run_id).wait();
                EXPECT_EQ(recovered.status(), ProgramTerminalStatus::Completed)
                    << recovered.serialize_canonical();
            } else {
                WakePausedParentWatch wakes;
                AttemptFinishWatch    finished;
                const auto            reconnected =
                    second->reconnect("tenant:runtime", root_run_id).wait();
                ASSERT_EQ(reconnected.status(), ProgramTerminalStatus::Interrupted)
                    << reconnected.serialize_canonical();
                wait_for_pause_wake(wakes, h.fixture, root_run_id);
                ASSERT_FALSE(child_run_id.empty());
                const auto child_stored = raw_handle->load("tenant:runtime", child_run_id);
                ASSERT_TRUE(child_stored.has_value());
                ASSERT_TRUE(child_stored->pending_effect().has_value());
                EXPECT_EQ(child_stored->pending_effect()->core_node(), "plan");
                EXPECT_EQ(child_stored->pending_effect()->state(), ProgramPendingState::Awaiting);
                const std::string call_id = child_stored->pending_effect()->call_id();
                EXPECT_EQ(
                    second->reconcile("tenant:runtime", child_run_id,
                                      ProgramEffectResolution{
                                          call_id, ProgramEffectReconciliation::Unknown,
                                          std::nullopt, "trace-expand-child-unknown", {}})
                        .wait()
                        .status(),
                    ProgramTerminalStatus::AmbiguousEffect);
                const auto child_done =
                    second->reconcile(
                              "tenant:runtime", child_run_id,
                              ProgramEffectResolution{
                                  call_id, ProgramEffectReconciliation::Completed,
                                  json{{"channels", json{{"value", json{{"value", "reconciled"}}}}}},
                                  "trace-expand-child-completed", {}})
                        .wait();
                ASSERT_EQ(child_done.status(), ProgramTerminalStatus::Completed)
                    << child_done.serialize_canonical();
                const auto recovered =
                    wait_until_continued(h.fixture, *second, wakes, finished, root_run_id);
                EXPECT_EQ(recovered.status(), ProgramTerminalStatus::Completed)
                    << recovered.serialize_canonical();
            }
        }

        // Subcase C: initial FragmentPublish exception keeps P_EXPAND_PUBLICATION.
        {
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-frag-pub-err-", ".db")
                                .string();
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            ExpansionHarness h(make_expansion_checkpoint_backend(backend, db), raw_transitions);
            h.reset_observations();

            auto faulty_fragments =
                std::make_shared<ThrowingExpansionFragmentStore>(h.fixture.task_graph_fragments);
            faulty_fragments->before_publish = [](const TaskGraphFragmentRecord&) {
                throw std::runtime_error("simulated initial fragment publish failure");
            };
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            const auto result =
                h.start(proposal_of({task("t1", "ok/v1")}),
                        RunOptions{.concurrency = 1, .failure_policy = "collect",
                                   .max_operations = 4})
                    .wait();
            EXPECT_EQ(result.status(), ProgramTerminalStatus::Failed) << result.serialize_canonical();
            ASSERT_TRUE(result.failure().has_value());
            EXPECT_EQ(result.failure()->code, "P_EXPAND_PUBLICATION");
        }

        // Subcase D: sibling store failure alongside expand_task_graph preserves pending tasks and
        // non-terminal fragment so reconnect completes remaining tasks.
        {
            const auto db = neograph::graph::test_support::unique_temp_path(
                                "neograph-expand-sibling-fault-", ".db")
                                .string();
            auto raw_checkpoints = make_expansion_checkpoint_backend(backend, db);
            auto checkpoints = std::make_shared<ExpansionFaultCheckpointStore>(raw_checkpoints);
            auto raw_transitions = make_expansion_transition_backend(backend, db);
            const TransitionStoreHandle raw_handle(raw_transitions);

            std::mutex              sync_mu;
            std::condition_variable sync_cv;
            bool                    t1_active   = false;
            std::string             fragment_id;
            std::atomic<bool>       threw{false};

            ExpansionHarness h(checkpoints, raw_transitions);
            h.reset_observations();
            auto faulty_fragments =
                std::make_shared<ThrowingExpansionFragmentStore>(h.fixture.task_graph_fragments);
            faulty_fragments->after_compare_update =
                [&](std::string_view id, std::uint64_t, const TaskGraphFragmentRecord& rec) {
                    for (const auto& t : rec.tasks) {
                        if (t.task_id == "t1" && t.state == TaskGraphTaskState::Active) {
                            {
                                std::lock_guard lock(sync_mu);
                                t1_active   = true;
                                fragment_id = std::string(id);
                            }
                            sync_cv.notify_all();
                        }
                    }
                };
            checkpoints->before_save = [&](const Checkpoint& cp) {
                if (cp.interrupt_phase == CheckpointPhase::Completed &&
                    !threw.exchange(true, std::memory_order_acq_rel)) {
                    {
                        std::unique_lock lock(sync_mu);
                        sync_cv.wait_for(lock, std::chrono::seconds(10),
                                         [&] { return t1_active; });
                    }
                    throw std::runtime_error("simulated sibling branch checkpoint failure");
                }
            };
            h.fixture.fragment_store_override = faulty_fragments;
            h.fixture.runtime                 = h.fixture.make_runtime();

            gate_target.store(2);
            gate_arrived.store(0);

            auto parallel_doc = expand_task_graph_document(
                proposal_of({task("t1", "gate/v1"), task("t2", "ok/v1", {"t1"})}), 2, 4, 2, 1);
            auto expand_op = parallel_doc["root"];
            const auto def = expand_op["definition"];
            expand_op.erase("definition");
            expand_op.erase("name");
            parallel_doc["root"] = json{
                {"op", "parallel"},
                {"name", "main"},
                {"definition", def},
                {"branches", json::array({std::move(expand_op), json{{"op", "call_core"}}})}};
            parallel_doc["declared_budget_requirements"][3]["maximum"] = 2;
            parallel_doc["declared_budget_requirements"][4]["minimum"] = 2;
            parallel_doc["declared_budget_requirements"][4]["maximum"] = 8;

            auto handle = h.start_program(
                std::move(parallel_doc), json{{"item", "seed"}},
                RunOptions{.max_tasks = 2, .max_depth = 2, .concurrency = 2,
                           .failure_policy = "collect", .max_operations = 8});
            const std::string root_run_id  = handle.run_id();
            const auto        first_result = handle.wait();
            ASSERT_TRUE(threw.load(std::memory_order_acquire));
            expect_expand_end_not_stored(first_result);

            ASSERT_FALSE(fragment_id.empty());
            const auto mid_frag = h.fixture.task_graph_fragments->load(fragment_id);
            ASSERT_TRUE(mid_frag.has_value());
            EXPECT_FALSE(mid_frag->terminal);
            for (const auto& t : mid_frag->tasks) {
                if (t.task_id == "t2") {
                    EXPECT_EQ(t.state, TaskGraphTaskState::Pending);
                }
            }

            checkpoints->before_save               = {};
            faulty_fragments->after_compare_update = {};
            gate_target.store(1);

            h.fixture.runtime.reset();
            auto       second    = h.second_runtime(raw_transitions);
            WakePausedParentWatch wakes;
            AttemptFinishWatch    finished;
            auto                  recovered = second->reconnect("tenant:runtime", root_run_id).wait();
            for (int reconcile_round = 0;
                 reconcile_round < 2 && recovered.status() == ProgramTerminalStatus::Interrupted;
                 ++reconcile_round) {
                const auto mid_tasks = h.fixture.task_graph_fragments->load(fragment_id);
                ASSERT_TRUE(mid_tasks.has_value());
                std::vector<std::string> paused_children;
                for (const auto& t : mid_tasks->tasks) {
                    if (t.state == TaskGraphTaskState::Active && t.child_run_id) {
                        const auto cs = raw_handle->load("tenant:runtime", *t.child_run_id);
                        if (cs && cs->pending_effect()) paused_children.push_back(*t.child_run_id);
                    }
                }
                if (!paused_children.empty()) {
                    wait_for_pause_wake(wakes, h.fixture, root_run_id);
                    for (const auto& cid_run : paused_children) {
                        const auto cs = raw_handle->load("tenant:runtime", cid_run);
                        ASSERT_TRUE(cs.has_value());
                        ASSERT_TRUE(cs->pending_effect().has_value());
                        const std::string cid = cs->pending_effect()->call_id();
                        EXPECT_EQ(
                            second->reconcile("tenant:runtime", cid_run,
                                              ProgramEffectResolution{
                                                  cid, ProgramEffectReconciliation::Unknown,
                                                  std::nullopt, "trace-expand-sib-unknown", {}})
                                .wait()
                                .status(),
                            ProgramTerminalStatus::AmbiguousEffect);
                        EXPECT_EQ(
                            second->reconcile("tenant:runtime", cid_run,
                                              ProgramEffectResolution{
                                                  cid, ProgramEffectReconciliation::Completed,
                                                  json{{"channels", json{{"value", json{{"value", "ok"}}}}}},
                                                  "trace-expand-sib-done", {}})
                                .wait()
                                .status(),
                            ProgramTerminalStatus::Completed);
                    }
                    recovered = wait_until_continued(h.fixture, *second, wakes, finished, root_run_id);
                } else {
                    const auto root_stored = raw_handle->load("tenant:runtime", root_run_id);
                    ASSERT_TRUE(root_stored.has_value());
                    ASSERT_TRUE(root_stored->pending_effect().has_value())
                        << recovered.serialize_canonical();
                    EXPECT_EQ(root_stored->pending_effect()->core_node(), "plan");
                    const std::string cid = root_stored->pending_effect()->call_id();
                    EXPECT_EQ(
                        second->reconcile("tenant:runtime", root_run_id,
                                          ProgramEffectResolution{
                                              cid, ProgramEffectReconciliation::Unknown,
                                              std::nullopt, "trace-expand-root-unknown", {}})
                            .wait()
                            .status(),
                        ProgramTerminalStatus::AmbiguousEffect);
                    recovered =
                        second->reconcile("tenant:runtime", root_run_id,
                                          ProgramEffectResolution{
                                              cid, ProgramEffectReconciliation::Completed,
                                              json{{"channels", json{{"value", json{{"value", "completed"}}}}}},
                                              "trace-expand-root-done", {}})
                            .wait();
                }
            }
            EXPECT_EQ(recovered.status(), ProgramTerminalStatus::Completed)
                << recovered.serialize_canonical();
            const auto final_frag = h.fixture.task_graph_fragments->load(fragment_id);
            ASSERT_TRUE(final_frag.has_value());
            EXPECT_TRUE(final_frag->terminal);
            for (const auto& t : final_frag->tasks) {
                EXPECT_EQ(t.state, TaskGraphTaskState::Completed);
            }
            gate_target.store(1);
        }
    }
}

TEST(TaskGraphExpansionPause, SiblingStoreFailureBeforeChildPublishReconcilesRootPlanEffect) {
    const auto db = neograph::graph::test_support::unique_temp_path(
                        "neograph-expand-sibling-prechild-", ".db")
                        .string();
    auto raw_checkpoints = make_expansion_checkpoint_backend("Memory", db);
    auto checkpoints     = std::make_shared<ExpansionFaultCheckpointStore>(raw_checkpoints);
    auto raw_transitions = make_expansion_transition_backend("Memory", db);
    const TransitionStoreHandle raw_handle(raw_transitions);
    auto intercept       = std::make_shared<InterceptingExpandTransitionStore>(raw_transitions);
    intercept->offload_calls = true;

    std::mutex              sync_mu;
    std::condition_variable sync_cv;
    bool                    t1_active     = false;
    bool                    branch1_threw = false;
    std::string             fragment_id;

    ExpansionHarness h(checkpoints, intercept);
    h.reset_observations();
    auto faulty_fragments =
        std::make_shared<ThrowingExpansionFragmentStore>(h.fixture.task_graph_fragments);
    faulty_fragments->after_compare_update =
        [&](std::string_view id, std::uint64_t, const TaskGraphFragmentRecord& rec) {
            for (const auto& t : rec.tasks) {
                if (t.task_id == "t1" && t.state == TaskGraphTaskState::Active) {
                    {
                        std::lock_guard lock(sync_mu);
                        t1_active   = true;
                        fragment_id = std::string(id);
                    }
                    sync_cv.notify_all();
                }
            }
        };
    checkpoints->before_save = [&](const Checkpoint& cp) {
        if (cp.interrupt_phase == CheckpointPhase::Completed) {
            bool should_throw = false;
            {
                std::unique_lock lock(sync_mu);
                if (!branch1_threw) {
                    sync_cv.wait_for(lock, std::chrono::seconds(10), [&] { return t1_active; });
                    branch1_threw = true;
                    should_throw  = true;
                }
            }
            if (should_throw) {
                sync_cv.notify_all();
                throw std::runtime_error("simulated sibling branch checkpoint failure");
            }
        }
    };
    intercept->before_publish = [&](const ProgramTransitionPublication& pub) {
        if (pub.run_record.child_depth() == 1U) {
            {
                std::unique_lock lock(sync_mu);
                sync_cv.wait_for(lock, std::chrono::seconds(10), [&] { return branch1_threw; });
            }
            throw std::runtime_error("simulated child publish abort after sibling fault");
        }
    };
    h.fixture.fragment_store_override = faulty_fragments;
    h.fixture.runtime                 = h.fixture.make_runtime();

    auto parallel_doc = expand_task_graph_document(
        proposal_of({task("t1", "ok/v1"), task("t2", "ok/v1", {"t1"})}), 2, 4, 2, 1);
    auto       expand_op = parallel_doc["root"];
    const auto def       = expand_op["definition"];
    expand_op.erase("definition");
    expand_op.erase("name");
    parallel_doc["root"] = json{
        {"op", "parallel"},
        {"name", "main"},
        {"definition", def},
        {"branches", json::array({std::move(expand_op), json{{"op", "call_core"}}})}};
    parallel_doc["declared_budget_requirements"][3]["maximum"] = 2;
    parallel_doc["declared_budget_requirements"][4]["minimum"] = 2;
    parallel_doc["declared_budget_requirements"][4]["maximum"] = 8;

    auto handle = h.start_program(
        std::move(parallel_doc), json{{"item", "seed"}},
        RunOptions{.max_tasks = 2, .max_depth = 2, .concurrency = 2,
                   .failure_policy = "collect", .max_operations = 8});
    const std::string root_run_id  = handle.run_id();
    const auto        first_result = handle.wait();
    {
        std::lock_guard lock(sync_mu);
        ASSERT_TRUE(branch1_threw);
    }
    expect_expand_end_not_stored(first_result);

    ASSERT_FALSE(fragment_id.empty());
    const auto mid_frag = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(mid_frag.has_value());
    EXPECT_FALSE(mid_frag->terminal);
    for (const auto& t : mid_frag->tasks) {
        if (t.task_id == "t2") EXPECT_EQ(t.state, TaskGraphTaskState::Pending);
    }

    checkpoints->before_save               = {};
    faulty_fragments->after_compare_update = {};
    intercept->before_publish              = {};

    h.fixture.runtime.reset();
    auto       second    = h.second_runtime(raw_transitions);
    const auto paused    = second->reconnect("tenant:runtime", root_run_id).wait();
    ASSERT_EQ(paused.status(), ProgramTerminalStatus::Interrupted) << paused.serialize_canonical();

    const auto mid_tasks = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(mid_tasks.has_value());
    for (const auto& t : mid_tasks->tasks) {
        EXPECT_EQ(t.state, TaskGraphTaskState::Completed);
    }

    const auto root_stored = raw_handle->load("tenant:runtime", root_run_id);
    ASSERT_TRUE(root_stored.has_value());
    ASSERT_TRUE(root_stored->pending_effect().has_value());
    EXPECT_EQ(root_stored->pending_effect()->core_node(), "plan");
    const std::string cid = root_stored->pending_effect()->call_id();
    EXPECT_EQ(second->reconcile("tenant:runtime", root_run_id,
                                ProgramEffectResolution{cid, ProgramEffectReconciliation::Unknown,
                                                        std::nullopt, "trace-prechild-unknown", {}})
                  .wait()
                  .status(),
              ProgramTerminalStatus::AmbiguousEffect);
    const auto recovered =
        second->reconcile("tenant:runtime", root_run_id,
                          ProgramEffectResolution{
                              cid, ProgramEffectReconciliation::Completed,
                              json{{"channels", json{{"value", json{{"value", "completed"}}}}}},
                              "trace-prechild-done", {}})
            .wait();
    EXPECT_EQ(recovered.status(), ProgramTerminalStatus::Completed)
        << recovered.serialize_canonical();
    const auto final_frag = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(final_frag.has_value());
    EXPECT_TRUE(final_frag->terminal);
    for (const auto& t : final_frag->tasks) {
        EXPECT_EQ(t.state, TaskGraphTaskState::Completed);
    }
}

namespace {

std::pair<std::string, std::string> single_pending_effect_child(ExpansionRuntime&  fixture,
                                                                const std::string& parent_run_id) {
    const auto relations = child_relations_of(fixture, parent_run_id);
    if (relations.size() != 1U) {
        ADD_FAILURE() << "Expected 1 child relation, got " << relations.size();
        return {};
    }
    const auto& row = relations.front().child();
    if (!row.terminal_result || !row.terminal_result->interrupt() ||
        !row.terminal_result->interrupt()->pending_effect) {
        ADD_FAILURE() << "Expected child pending_effect on " << row.child_run_id;
        return {};
    }
    return {row.child_run_id, row.terminal_result->interrupt()->pending_effect->call_id()};
}

void expect_parent_refuses_direct_actions_on_ambiguous_child(
    ProgramRuntime& runtime, const std::string& parent_run_id,
    const std::set<std::string>& expected_children) {
    const auto parent_result = runtime.reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_result.status(), ProgramTerminalStatus::AmbiguousEffect)
        << parent_result.serialize_canonical();
    ASSERT_TRUE(parent_result.interrupt().has_value());
    const auto pending_id =
        parent_result.interrupt()->pending_effect
            ? parent_result.interrupt()->pending_effect->call_id()
            : std::string("unused-call");

    try {
        (void)runtime.resume("tenant:runtime", parent_run_id,
                             ProgramResume{json{{"ok", true}}, "trace-direct-resume", {}, pending_id});
        FAIL() << "Expected P_CHILD_INTERRUPTED on resume";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness), expected_children);
    }

    try {
        (void)runtime.reconcile(
            "tenant:runtime", parent_run_id,
            ProgramEffectResolution{pending_id, ProgramEffectReconciliation::Completed,
                                    json{{"ok", true}}, "trace-direct-reconcile", {}});
        FAIL() << "Expected P_CHILD_INTERRUPTED on reconcile";
    } catch (const ProgramDiagnosticError& error) {
        EXPECT_EQ(error.diagnostic().code, "P_CHILD_INTERRUPTED");
        EXPECT_EQ(child_ids_from_witness(error.diagnostic().witness), expected_children);
    }

    EXPECT_FALSE(runtime.reconnect("tenant:runtime", parent_run_id).cancel());
    EXPECT_EQ(runtime.reconnect("tenant:runtime", parent_run_id).wait().status(),
              ProgramTerminalStatus::AmbiguousEffect);
}

int count_node_log(std::string_view entry) {
    const auto entries = node_log_copy();
    return static_cast<int>(std::count(entries.begin(), entries.end(), entry));
}

class GateFailedChildView final : public SyncProgramTransitionStore {
public:
    explicit GateFailedChildView(std::shared_ptr<ProgramTransitionStore> inner)
        : inner_(std::make_shared<BlockingProgramTransitionStore>(std::move(inner))) {}

    std::pair<std::string, std::string> wait_for_paused_and_blocked_fail() {
        std::unique_lock lock(mu_);
        cv_.wait_for(lock, std::chrono::seconds(10), [&] {
            return !paused_child_id_.empty() && !paused_call_id_.empty() && fail_blocked_;
        });
        return {paused_child_id_, paused_call_id_};
    }

    void release() {
        {
            std::lock_guard lock(mu_);
            allow_fail_ = true;
        }
        cv_.notify_all();
    }

    std::optional<ProgramRunRecord> load_sync(std::string_view owner,
                                              std::string_view run) const override {
        return inner_->load(owner, run);
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view owner,
                                                    std::string_view run) const override {
        return inner_->latest(owner, run);
    }
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_run_publication_head(owner, run);
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view owner, std::string_view run,
                                               std::uint64_t after) const override {
        return inner_->load_events(owner, run, after);
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view owner,
                                                            std::string_view run,
                                                            std::uint64_t after) const override {
        return inner_->load_effects(owner, run, after);
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_javascript_commands(owner, run, after);
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_command_publication_head(owner, run);
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(
        std::string_view owner, std::string_view run, std::uint64_t after) const override {
        return inner_->load_context_publications(owner, run, after);
    }
    std::vector<neograph::HookOutboxEntry> load_hook_outbox_entries_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_hook_outbox_entries(owner, run);
    }
    void verify_stored_history_sync(std::string_view owner, std::string_view run) const override {
        inner_->verify_stored_history(owner, run);
    }
    ProgramEffectiveRuntimeState load_effective_runtime_state_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_effective_runtime_state(owner, run);
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_child_syntheses(owner, run);
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view owner,
                                                          std::string_view run) const override {
        return inner_->load_migration_plan(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view owner,
                                                       std::string_view lineage) const override {
        return inner_->load_lineage(owner, lineage);
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view owner,
                                                           std::string_view run) const override {
        return inner_->load_run_lineage(owner, run);
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view owner,
                                                            std::string_view lineage,
                                                            std::string_view head) const override {
        return inner_->load_lineage_head(owner, lineage, head);
    }
    std::optional<ProgramRunGeneration> load_generation_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation(owner, lineage, generation);
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(
        std::string_view owner, std::string_view lineage,
        std::uint64_t generation) const override {
        return inner_->load_generation_initial_publication(owner, lineage, generation);
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(
        std::string_view owner, std::string_view source, std::string_view head) const override {
        return inner_->load_graph_migration_capsule(owner, source, head);
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(
        std::string_view owner, std::string_view run) const override {
        return inner_->load_execution_lease(owner, run);
    }
    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(
        std::string_view owner, std::string_view parent) const override {
        return inner_->load_child_relation_head(owner, parent);
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(
        std::string_view owner, std::string_view parent, std::string_view child) const override {
        return inner_->load_child_relation(owner, parent, child);
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view owner,
                                                                std::string_view parent,
                                                                bool open_only) const override {
        return inner_->load_child_relations(owner, parent, open_only);
    }
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view   owner,
                                                           std::string_view   parent,
                                                           std::uint64_t      fence,
                                                           ProgramChildRecord child) override {
        return inner_->insert_child_relation(owner, parent, fence, std::move(child));
    }
    ProgramChildRelationOutcome update_child_relation_sync(
        std::string_view owner, std::string_view parent, std::uint64_t fence,
        std::optional<std::uint64_t> version, ProgramChildRecord next) override {
        return inner_->update_child_relation(owner, parent, fence, version, std::move(next));
    }
    ProgramTransitionPublishResult compare_publish_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication) override {
        maybe_gate_failed_child(publication);
        auto res = inner_->compare_publish(owner, head, expected_fence, publication);
        maybe_note_paused_child(publication, res);
        return res;
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication         publication,
        std::optional<ProgramExecutionLease> expected,
        std::optional<ProgramExecutionLease> next) override {
        maybe_gate_failed_child(publication);
        auto res = inner_->compare_publish_execution(owner, head, expected_fence, publication,
                                                     std::move(expected), std::move(next));
        maybe_note_paused_child(publication, res);
        return res;
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(
        std::string_view owner, std::string_view head, std::uint64_t expected_fence,
        ProgramTransitionPublication publication, const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule& capsule, const ProgramExecutionLease& lease) override {
        return inner_->compare_publish_graph_safe_point(owner, head, expected_fence,
                                                        std::move(publication), evidence, capsule,
                                                        lease);
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence) override {
        return inner_->compare_publish_takeover(owner, run_id, head, expected_fence);
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(
        std::string_view owner, std::string_view run_id, std::string_view head,
        std::uint64_t expected_fence, ProgramExecutionLease expected_lease) override {
        return inner_->compare_publish_takeover_execution(owner, run_id, head, expected_fence,
                                                          std::move(expected_lease));
    }

private:
    void maybe_gate_failed_child(const ProgramTransitionPublication& pub) {
        if (pub.run_record.invocation().parent_run_id.empty() ||
            pub.run_record.continuation().state != ContinuationState::Failed)
            return;
        std::unique_lock lock(mu_);
        if (allow_fail_) return;
        fail_blocked_ = true;
        cv_.notify_all();
        cv_.wait_for(lock, std::chrono::seconds(10), [&] { return allow_fail_; });
    }

    void maybe_note_paused_child(const ProgramTransitionPublication& pub,
                                 ProgramTransitionPublishResult      res) {
        if (res != ProgramTransitionPublishResult::Published ||
            pub.run_record.invocation().parent_run_id.empty() ||
            pub.run_record.continuation().state != ContinuationState::Interrupted ||
            !pub.run_record.pending_effect().has_value())
            return;
        {
            std::lock_guard lock(mu_);
            if (paused_child_id_.empty()) {
                paused_child_id_ = pub.run_record.run_id();
                paused_call_id_  = pub.run_record.pending_effect()->call_id();
            }
        }
        cv_.notify_all();
    }

    std::shared_ptr<BlockingProgramTransitionStore> inner_;
    std::mutex                                      mu_;
    std::condition_variable                         cv_;
    std::string                                     paused_child_id_;
    std::string                                     paused_call_id_;
    bool                                            fail_blocked_{false};
    bool                                            allow_fail_{false};
};

}  // namespace

TEST(TaskGraphExpansionPause, AmbiguousParentRefusesDirectActionsCancelAndContinuesOnReconcile) {
    // Subcase A: crashed/reconnected parent over an AmbiguousEffect task ends AmbiguousEffect,
    // refuses direct actions & cancel, and continues to Completed when reconciled Completed.
    {
        auto shared = std::make_shared<InMemoryProgramTransitionStore>();
        auto loss   = std::make_shared<ProcessLossView>(shared);
        ExpansionHarness h({}, loss);
        h.reset_observations();

        std::string parent_run_id;
        {
            AttemptFinishWatch first_finished;
            const auto run = h.run(proposal_of({task("a", "effect/v1"), task("b", "ok/v1", {"a"})}),
                                   RunOptions{.concurrency = 2, .failure_policy = "collect"});
            parent_run_id = run.result.run_id();
            ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
        }
        h.fixture.runtime.reset();
        h.fixture.journal = TransitionStoreHandle(shared);

        const auto frag_mid = h.fixture.task_graph_fragments->find_published_lineage(
            "tenant:runtime", parent_run_id, "root");
        ASSERT_TRUE(frag_mid.has_value());
        const auto fragment_id = frag_mid->fragment.fragment_id();
        const auto [child_a_id, call_id_a] = single_pending_effect_child(h.fixture, parent_run_id);
        ASSERT_FALSE(child_a_id.empty());

        auto second = h.second_runtime(shared);
        const auto child_ambig =
            second
                ->reconcile("tenant:runtime", child_a_id,
                            ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                    std::nullopt, "trace-ambig-a", {}})
                .wait();
        ASSERT_EQ(child_ambig.status(), ProgramTerminalStatus::AmbiguousEffect);

        const auto parent_ambig = second->reconnect("tenant:runtime", parent_run_id).wait();
        ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect)
            << parent_ambig.serialize_canonical();
        EXPECT_EQ(recovered_statuses(second->recover_children("tenant:runtime", parent_run_id)),
                  (std::map<std::string, ProgramTerminalStatus>{
                      {child_a_id, ProgramTerminalStatus::AmbiguousEffect}}));
        EXPECT_EQ(effect_asks.load(), 1);
        EXPECT_EQ(count_node_log("echo:end"), 0);
        expect_parent_refuses_direct_actions_on_ambiguous_child(
            *second, parent_run_id, std::set<std::string>{child_a_id});

        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto            child_done =
            second
                ->reconcile("tenant:runtime", child_a_id,
                            ProgramEffectResolution{
                                call_id_a, ProgramEffectReconciliation::Completed,
                                json{{"channels", json{{"value", json{{"value", "settled-a"}}}}}},
                                "trace-done-a", {}})
                .wait();
        ASSERT_EQ(child_done.status(), ProgramTerminalStatus::Completed);

        const auto parent_done = wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
        ASSERT_EQ(parent_done.status(), ProgramTerminalStatus::Completed)
            << parent_done.serialize_canonical();
        EXPECT_EQ(effect_asks.load(), 1);
        EXPECT_EQ(count_node_log("echo:end"), 1);
        const auto frag = h.fixture.task_graph_fragments->load(fragment_id);
        ASSERT_TRUE(frag.has_value());
        EXPECT_TRUE(frag->terminal);
        EXPECT_EQ(task_record(*frag, "a").state, TaskGraphTaskState::Completed);
        EXPECT_EQ(task_record(*frag, "b").state, TaskGraphTaskState::Completed);
    }

    // Subcase B: an already-Interrupted parent whose child is reconciled Unknown holds until
    // Completed without allowing cancel/resume/reconcile on the parent.
    {
        ExpansionHarness h;
        h.reset_observations();

        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        const auto run = h.run(proposal_of({task("a", "effect/v1"), task("b", "ok/v1", {"a"})}),
                               RunOptions{.concurrency = 2, .failure_policy = "collect"});
        const std::string parent_run_id = run.result.run_id();
        ASSERT_EQ(run.result.status(), ProgramTerminalStatus::Interrupted)
            << run.result.serialize_canonical();
        const auto [child_a_id, call_id_a] = single_pending_effect_child(h.fixture, parent_run_id);
        ASSERT_FALSE(child_a_id.empty());

        ASSERT_EQ(
            h.fixture.runtime
                ->reconcile("tenant:runtime", child_a_id,
                            ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                    std::nullopt, "trace-hold-ambig", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::AmbiguousEffect);
        EXPECT_FALSE(h.fixture.runtime->reconnect("tenant:runtime", parent_run_id).cancel());
        EXPECT_EQ(h.fixture.runtime->reconnect("tenant:runtime", parent_run_id).wait().status(),
                  ProgramTerminalStatus::Interrupted);

        ASSERT_EQ(
            h.fixture.runtime
                ->reconcile("tenant:runtime", child_a_id,
                            ProgramEffectResolution{
                                call_id_a, ProgramEffectReconciliation::Completed,
                                json{{"channels", json{{"value", json{{"value", "settled-b"}}}}}},
                                "trace-hold-done", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::Completed);
        const auto parent_done = wait_until_continued(h.fixture, wakes, finished, parent_run_id);
        ASSERT_EQ(parent_done.status(), ProgramTerminalStatus::Completed)
            << parent_done.serialize_canonical();
        EXPECT_EQ(count_node_log("echo:end"), 1);
    }
}

TEST(TaskGraphExpansionPause, FailFastAmbiguousSiblingHoldsAndContinuesOnReconcileFailed) {
    auto shared = std::make_shared<InMemoryProgramTransitionStore>();
    auto gate   = std::make_shared<GateFailedChildView>(shared);
    struct ReleaseGuard {
        std::shared_ptr<GateFailedChildView> g;
        ~ReleaseGuard() {
            if (g) g->release();
        }
    } release_guard{gate};
    ExpansionHarness h({}, gate);
    h.reset_observations();

    auto handle = h.start(
        proposal_of({task("a", "effect/v1"), task("b", "fail/v1"), task("c", "ok/v1", {"a"})}),
        RunOptions{.concurrency = 2, .failure_policy = "fail_fast"});
    const std::string parent_run_id = handle.run_id();
    const auto [child_a_id, call_id_a] = gate->wait_for_paused_and_blocked_fail();
    ASSERT_FALSE(child_a_id.empty());
    ASSERT_FALSE(call_id_a.empty());

    ASSERT_EQ(
        h.fixture.runtime
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-ff-ambig", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::AmbiguousEffect);
    gate->release();

    const auto parent_ambig = handle.wait();
    ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect)
        << parent_ambig.serialize_canonical();
    expect_parent_refuses_direct_actions_on_ambiguous_child(
        *h.fixture.runtime, parent_run_id, std::set<std::string>{child_a_id});
    const auto frag_mid = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", parent_run_id, "root");
    ASSERT_TRUE(frag_mid.has_value());
    const auto fragment_id = frag_mid->fragment.fragment_id();
    EXPECT_EQ(task_record(*frag_mid, "a").state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_record(*frag_mid, "c").state, TaskGraphTaskState::Cancelled);
    ASSERT_TRUE(task_record(*frag_mid, "c").failure.has_value());
    EXPECT_EQ((*task_record(*frag_mid, "c").failure)["code"], "P_TASK_FAIL_FAST");

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    ASSERT_EQ(
        h.fixture.runtime
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Failed,
                                                std::nullopt, "trace-ff-fail", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::Failed);

    const auto parent_failed =
        wait_until_continued(h.fixture, *h.fixture.runtime, wakes, finished, parent_run_id);
    ASSERT_EQ(parent_failed.status(), ProgramTerminalStatus::Failed)
        << parent_failed.serialize_canonical();
    const auto frag_final = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(frag_final.has_value());
    EXPECT_TRUE(frag_final->terminal);
    EXPECT_EQ(task_record(*frag_final, "a").state, TaskGraphTaskState::Failed);
    EXPECT_EQ(task_record(*frag_final, "b").state, TaskGraphTaskState::Failed);
    EXPECT_EQ(task_record(*frag_final, "c").state, TaskGraphTaskState::Cancelled);
    EXPECT_EQ(count_node_log("echo:end"), 0);
}

TEST(TaskGraphExpansionPause, AmbiguousTaskConservesBudgetInsideParallel) {
    auto shared = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss   = std::make_shared<ProcessLossView>(shared);
    ExpansionHarness h({}, loss);
    h.reset_observations();

    auto parallel_doc = expand_task_graph_document(
        proposal_of({task("a", "effect/v1"), task("b", "ok/v1", {"a"})}), 2, 4, 2, 1);
    auto expand_op = parallel_doc["root"];
    const auto def = expand_op["definition"];
    expand_op.erase("definition");
    expand_op.erase("name");
    parallel_doc["root"] = json{
        {"op", "parallel"},
        {"name", "main"},
        {"definition", def},
        {"branches", json::array({std::move(expand_op), json{{"op", "call_core"}}})}};
    parallel_doc["declared_budget_requirements"][3]["maximum"] = 2;
    parallel_doc["declared_budget_requirements"][4]["minimum"] = 2;
    parallel_doc["declared_budget_requirements"][4]["maximum"] = 8;

    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        auto handle = h.start_program(
            std::move(parallel_doc), json{{"item", "seed"}},
            RunOptions{.max_tasks = 2, .max_depth = 2, .concurrency = 2, .max_operations = 8});
        parent_run_id = handle.run_id();
        (void)handle.wait();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared);

    const auto frag_mid = h.fixture.task_graph_fragments->find_published_lineage(
        "tenant:runtime", parent_run_id, "root.0");
    ASSERT_TRUE(frag_mid.has_value());
    const auto fragment_id = frag_mid->fragment.fragment_id();
    const auto [child_a_id, call_id_a] = single_pending_effect_child(h.fixture, parent_run_id);
    ASSERT_FALSE(child_a_id.empty());

    auto second = h.second_runtime(shared);
    ASSERT_EQ(
        second
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-par-ambig", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::AmbiguousEffect);
    const auto parent_ambig = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect);
    expect_parent_refuses_direct_actions_on_ambiguous_child(
        *second, parent_run_id, std::set<std::string>{child_a_id});

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    ASSERT_EQ(
        second
            ->reconcile("tenant:runtime", child_a_id,
                        ProgramEffectResolution{
                            call_id_a, ProgramEffectReconciliation::Completed,
                            json{{"channels", json{{"value", json{{"value", "par-ok"}}}}}},
                            "trace-par-done", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::Completed);
    const auto parent_done = wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
    ASSERT_EQ(parent_done.status(), ProgramTerminalStatus::Completed)
        << parent_done.serialize_canonical();
    EXPECT_LE(parent_done.remaining_budget().max_total_children, 2U);
    EXPECT_EQ(effect_asks.load(), 1);
    EXPECT_EQ(count_node_log("echo:end"), 1);
    const auto frag_final = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(frag_final.has_value());
    EXPECT_TRUE(frag_final->terminal);
    EXPECT_EQ(task_record(*frag_final, "b").state, TaskGraphTaskState::Completed);
}

TEST(ParallelMapPause, AmbiguousParentRefusesDirectActionsCancelAndContinuesOnReconcile) {
    auto shared = std::make_shared<InMemoryProgramTransitionStore>();
    auto loss   = std::make_shared<ProcessLossView>(shared);
    ExpansionHarness h({}, loss);
    h.reset_observations();

    const auto items = json::array({json{{"act", "effect"}}, json{{"act", "ok"}}});
    std::string parent_run_id;
    {
        AttemptFinishWatch first_finished;
        const auto run = h.start_map(
            items, MapOptions{.failure_policy = "collect", .max_in_flight = 1, .concurrency = 1});
        parent_run_id = run.run_id();
        (void)run.wait();
        ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
    }
    h.fixture.runtime.reset();
    h.fixture.journal = TransitionStoreHandle(shared);

    const auto rels_mid = child_relations_of(h.fixture, parent_run_id);
    ASSERT_EQ(rels_mid.size(), 2U);
    const auto& child_0   = child_for_item(rels_mid, items.at(0));
    const auto& child_1   = child_for_item(rels_mid, items.at(1));
    const auto  child_0_id = child_0.child_run_id;
    const auto  child_1_id = child_1.child_run_id;
    ASSERT_TRUE(child_0.terminal_result && child_0.terminal_result->interrupt() &&
                child_0.terminal_result->interrupt()->pending_effect);
    const auto call_id_0 = child_0.terminal_result->interrupt()->pending_effect->call_id();

    auto second = h.second_runtime(shared);
    ASSERT_EQ(
        second
            ->reconcile("tenant:runtime", child_0_id,
                        ProgramEffectResolution{call_id_0, ProgramEffectReconciliation::Unknown,
                                                std::nullopt, "trace-map-ambig", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::AmbiguousEffect);
    const auto parent_ambig = second->reconnect("tenant:runtime", parent_run_id).wait();
    ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect);
    EXPECT_EQ(recovered_statuses(second->recover_children("tenant:runtime", parent_run_id)),
              (std::map<std::string, ProgramTerminalStatus>{
                  {child_0_id, ProgramTerminalStatus::AmbiguousEffect},
                  {child_1_id, ProgramTerminalStatus::Completed}}));
    expect_parent_refuses_direct_actions_on_ambiguous_child(
        *second, parent_run_id, std::set<std::string>{child_0_id});
    EXPECT_EQ(item_ok_runs.load(), 1);

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    ASSERT_EQ(
        second
            ->reconcile("tenant:runtime", child_0_id,
                        ProgramEffectResolution{
                            call_id_0, ProgramEffectReconciliation::Completed,
                            json{{"channels", json{{"value", json{{"value", "item0-ok"}}}}}},
                            "trace-map-done", {}})
            .wait()
            .status(),
        ProgramTerminalStatus::Completed);
    const auto parent_done = wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
    ASSERT_EQ(parent_done.status(), ProgramTerminalStatus::Completed)
        << parent_done.serialize_canonical();
    EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
    EXPECT_EQ(item_effect_asks.load(), 1);
    EXPECT_EQ(item_ok_runs.load(), 1);
}

TEST(ParallelMapPause, AmbiguousFailFastAndParallelBudgetConservation) {
    // Subcase A: FailFast holds parent AmbiguousEffect across Failed reconciliation without extra launches.
    {
        auto shared = std::make_shared<InMemoryProgramTransitionStore>();
        auto gate   = std::make_shared<GateFailedChildView>(shared);
        struct ReleaseGuard {
            std::shared_ptr<GateFailedChildView> g;
            ~ReleaseGuard() {
                if (g) g->release();
            }
        } release_guard{gate};
        ExpansionHarness h({}, gate);
        h.reset_observations();

        const auto items =
            json::array({json{{"act", "effect"}}, json{{"act", "fail"}}, json{{"act", "ok"}}});
        auto run = h.start_map(
            items,
            MapOptions{.failure_policy = "fail_fast", .max_in_flight = 1, .concurrency = 1});
        const std::string parent_run_id = run.run_id();
        const auto [child_0_id, call_id_0] = gate->wait_for_paused_and_blocked_fail();
        ASSERT_FALSE(child_0_id.empty());
        ASSERT_FALSE(call_id_0.empty());

        ASSERT_EQ(
            h.fixture.runtime
                ->reconcile("tenant:runtime", child_0_id,
                            ProgramEffectResolution{call_id_0, ProgramEffectReconciliation::Unknown,
                                                    std::nullopt, "trace-map-ff-ambig", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::AmbiguousEffect);
        gate->release();

        const auto parent_ambig = run.wait();
        ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect)
            << parent_ambig.serialize_canonical();
        expect_parent_refuses_direct_actions_on_ambiguous_child(
            *h.fixture.runtime, parent_run_id, std::set<std::string>{child_0_id});
        EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
        EXPECT_EQ(item_ok_runs.load(), 0);

        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        ASSERT_EQ(
            h.fixture.runtime
                ->reconcile("tenant:runtime", child_0_id,
                            ProgramEffectResolution{call_id_0, ProgramEffectReconciliation::Failed,
                                                    std::nullopt, "trace-map-ff-fail", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::Failed);
        const auto parent_failed =
            wait_until_continued(h.fixture, *h.fixture.runtime, wakes, finished, parent_run_id);
        ASSERT_EQ(parent_failed.status(), ProgramTerminalStatus::Failed)
            << parent_failed.serialize_canonical();
        EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 2U);
        EXPECT_EQ(item_ok_runs.load(), 0);
    }

    // Subcase B: ParallelMap inside Parallel conserves budget across AmbiguousEffect -> Completed.
    {
        auto shared = std::make_shared<InMemoryProgramTransitionStore>();
        auto loss   = std::make_shared<ProcessLossView>(shared);
        ExpansionHarness h({}, loss);
        h.reset_observations();

        const auto items = json::array({json{{"act", "effect"}}});
        auto root = json{
            {"op", "parallel"},
            {"branches",
             json::array({map_operation(json{{"literal", items}}, 1,
                                        MapOptions{.failure_policy = "collect",
                                                   .max_in_flight = 1,
                                                   .concurrency   = 1}),
                          json{{"op", "call_core"}}})}};
        std::string parent_run_id;
        {
            AttemptFinishWatch first_finished;
            const auto run = h.start_map(std::move(root),
                                         MapOptions{.failure_policy = "collect",
                                                    .max_in_flight  = 1,
                                                    .concurrency    = 2,
                                                    .children       = 1,
                                                    .operations     = 8},
                                         json{{"item", "seed"}});
            parent_run_id = run.run_id();
            (void)run.wait();
            ASSERT_TRUE(first_finished.wait_for(parent_run_id, 1)) << first_finished.describe();
        }
        h.fixture.runtime.reset();
        h.fixture.journal = TransitionStoreHandle(shared);

        const auto [child_0_id, call_id_0] = single_pending_effect_child(h.fixture, parent_run_id);
        ASSERT_FALSE(child_0_id.empty());

        auto second = h.second_runtime(shared);
        ASSERT_EQ(
            second
                ->reconcile("tenant:runtime", child_0_id,
                            ProgramEffectResolution{call_id_0, ProgramEffectReconciliation::Unknown,
                                                    std::nullopt, "trace-map-par-ambig", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::AmbiguousEffect);
        const auto parent_ambig = second->reconnect("tenant:runtime", parent_run_id).wait();
        ASSERT_EQ(parent_ambig.status(), ProgramTerminalStatus::AmbiguousEffect)
            << parent_ambig.serialize_canonical();
        expect_parent_refuses_direct_actions_on_ambiguous_child(
            *second, parent_run_id, std::set<std::string>{child_0_id});

        WakePausedParentWatch wakes;
        AttemptFinishWatch    finished;
        ASSERT_EQ(
            second
                ->reconcile("tenant:runtime", child_0_id,
                            ProgramEffectResolution{
                                call_id_0, ProgramEffectReconciliation::Completed,
                                json{{"channels", json{{"value", json{{"value", "par-map-ok"}}}}}},
                                "trace-map-par-done", {}})
                .wait()
                .status(),
            ProgramTerminalStatus::Completed);
        const auto parent_done =
            wait_until_continued(h.fixture, *second, wakes, finished, parent_run_id);
        ASSERT_EQ(parent_done.status(), ProgramTerminalStatus::Completed)
            << parent_done.serialize_canonical();
        EXPECT_LE(parent_done.remaining_budget().max_total_children, 1U);
        EXPECT_EQ(item_effect_asks.load(), 1);
        EXPECT_EQ(child_relations_of(h.fixture, parent_run_id).size(), 1U);
    }
}

TEST(TaskGraphExpansionPause,
     CancelPreservesUncancellableInterruptedSiblingBesideAmbiguousTask) {
    ExpansionHarness h;
    h.reset_observations();

    struct GateTargetGuard {
        ~GateTargetGuard() { gate_target.store(1); }
    } gate_guard;
    gate_target.store(2);

    h.fixture.expansion->limits.per_task_budget_ceiling.wall_time_ms = 5000;
    h.fixture.expansion->limits.total_budget_ceiling.wall_time_ms    = 10000;
    auto& allowlist = h.fixture.expansion->template_allowlist;
    auto  nested_contract = template_contract("nested_ambig/v1", '3', "nested");
    nested_contract.budget_ceiling.wall_time_ms = 3000;
    allowlist.push_back(std::move(nested_contract));

    auto nested_doc = orchestration_document(
        json{{"op", "await"}, {"body", json{{"op", "spawn"}, {"child_binding", "grand"}}}},
        "runtime-completed");
    nested_doc["root"]["definition"]["channels"]["item"] =
        json{{"reducer", "runtime-overwrite"}, {"initial", json::object()}};
    nested_doc["declared_budget_requirements"][0]["maximum"] = 3000;
    nested_doc["declared_budget_requirements"][1]["maximum"] = 10;
    nested_doc["declared_budget_requirements"][2]["maximum"] = 10;
    nested_doc["declared_budget_requirements"][3]["maximum"] = 1;
    nested_doc["declared_budget_requirements"][4]["minimum"] = 1;
    nested_doc["declared_budget_requirements"][4]["maximum"] = 4;
    nested_doc["declared_budget_requirements"][5]["maximum"] = 4;
    nested_doc["declared_budget_requirements"][7]["minimum"] = 1;
    nested_doc["declared_budget_requirements"][7]["maximum"] = 1;
    nested_doc["declared_budget_requirements"][8]["minimum"] = 1;
    nested_doc["declared_budget_requirements"][8]["maximum"] = 1;
    const auto nested_ver = h.fixture.admit_document(std::move(nested_doc));
    auto       grand_doc  = child_document("exp-effect");
    grand_doc["declared_budget_requirements"][0]["maximum"] = 2000;
    grand_doc["declared_budget_requirements"][1]["maximum"] = 1;
    grand_doc["declared_budget_requirements"][2]["maximum"] = 1;
    grand_doc["declared_budget_requirements"][5]["maximum"] = 3;
    const auto grand_ver  = h.fixture.admit_document(std::move(grand_doc));
    link_children(h.fixture, nested_ver, {{"grand", grand_ver}},
                  BudgetLimits{2000, 1, 1, 1, 1, 3, 0, 0, 0});

    auto task_b = task("b", "nested_ambig/v1");
    task_b["budget"] =
        json{{"wall_time_ms", 3000}, {"model_tokens", 10}, {"monetary_microunits", 10}};
    auto root_doc = expand_task_graph_document(
        proposal_of({task("a", "effect/v1"), std::move(task_b), task("c", "gate/v1")}), 3, 6, 3, 3);
    root_doc["root"]["failure_policy"]                 = "collect";
    auto       expand_op                               = std::move(root_doc["root"]);
    const auto root_def                                = expand_op["definition"];
    expand_op.erase("definition");
    expand_op.erase("name");
    root_doc["root"]                                   = json{{"op", "await"},
                                                              {"name", "main"},
                                                              {"definition", root_def},
                                                              {"timeout_ms", 700},
                                                              {"body", std::move(expand_op)}};
    root_doc["declared_budget_requirements"][4]["maximum"] = 16;
    root_doc["declared_budget_requirements"][7]["maximum"] = 3;
    root_doc["declared_budget_requirements"][8]["maximum"] = 6;

    const auto root_ver   = h.fixture.admit_document(std::move(root_doc));
    const auto effect_ver = h.fixture.admit_document(child_document("exp-effect"));
    link_children(h.fixture, root_ver,
                  {{"effect", effect_ver},
                   {"gate", h.fixture.admit_document(child_document("exp-gate"))}},
                  BudgetLimits{3333, 333, 333, 1, 1, 3, 0, 0, 0});
    link_children(h.fixture, root_ver, {{"nested", nested_ver}},
                  BudgetLimits{3333, 333, 333, 1, 4, 4, 0, 1, 1});

    WakePausedParentWatch wakes;
    AttemptFinishWatch    finished;
    auto                  root = h.fixture.runtime->start(
        "tenant:runtime", root_ver,
        ProgramInvocation{json{{"item", "seed"}},
                          RunBudget{10000, 1000, 1000, 3, 16, 20, 1, 3, 6},
                          "trace-expand-uncancellable-sibling",
                          {}});

    std::string fragment_id;
    std::string child_a_id;
    std::string child_b_id;
    std::string grand_id;
    std::string call_id_a;
    std::string call_id_g;
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (const auto settled = root.try_result()) {
            const auto rels = child_relations_of(h.fixture, root.run_id());
            FAIL() << "root ended prematurely before fragment/children settled: "
                   << settled->serialize_canonical() << " (fragment_id=" << fragment_id
                   << ", child_a_id=" << child_a_id << ", child_b_id=" << child_b_id
                   << ", gate_arrived=" << gate_arrived.load()
                   << ", root_rels=" << rels.size() << ")";
        }
        if (fragment_id.empty()) {
            const auto frag_mid = h.fixture.task_graph_fragments->find_published_lineage(
                "tenant:runtime", root.run_id(), "root.0");
            if (frag_mid) fragment_id = frag_mid->fragment.fragment_id();
        }
        if (child_a_id.empty() || child_b_id.empty()) {
            for (const auto& rel : child_relations_of(h.fixture, root.run_id())) {
                const auto rec = h.fixture.journal->load("tenant:runtime", rel.child_run_id());
                if (!rec) continue;
                if (rec->program_version_id() == effect_ver.id()) child_a_id = rel.child_run_id();
                if (rec->program_version_id() == nested_ver.id()) child_b_id = rel.child_run_id();
            }
        }
        if (!fragment_id.empty() && !child_a_id.empty() && !child_b_id.empty() &&
            gate_arrived.load() >= 1) {
            const auto a_rec    = h.fixture.journal->load("tenant:runtime", child_a_id);
            const auto b_rec    = h.fixture.journal->load("tenant:runtime", child_b_id);
            const auto root_rels = child_relations_of(h.fixture, root.run_id());
            const auto b_rels    = child_relations_of(h.fixture, child_b_id);
            const auto has_a_row =
                std::any_of(root_rels.begin(), root_rels.end(), [&](const ProgramChildRelation& r) {
                    return r.child_run_id() == child_a_id && r.child().terminal_result &&
                           r.child().terminal_result->interrupt() &&
                           r.child().terminal_result->interrupt()->pending_effect;
                });
            if (a_rec && a_rec->continuation().state == ContinuationState::Interrupted &&
                b_rec && b_rec->continuation().state == ContinuationState::Interrupted &&
                has_a_row && !b_rels.empty() && b_rels.front().child().terminal_result &&
                b_rels.front().child().terminal_result->interrupt() &&
                b_rels.front().child().terminal_result->interrupt()->pending_effect) {
                call_id_a = child_row_of(root_rels, child_a_id)
                                .terminal_result->interrupt()
                                ->pending_effect->call_id();
                grand_id  = b_rels.front().child_run_id();
                call_id_g = b_rels.front()
                                .child()
                                .terminal_result->interrupt()
                                ->pending_effect->call_id();
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_FALSE(fragment_id.empty());
    ASSERT_FALSE(child_a_id.empty());
    ASSERT_FALSE(child_b_id.empty());
    ASSERT_FALSE(grand_id.empty());
    ASSERT_FALSE(call_id_a.empty());
    ASSERT_FALSE(call_id_g.empty());

    // Reconcile both task A's effect and task B's grandchild effect to Unknown before the await
    // timer fires, while task B itself remains Interrupted (`UncancellableInterrupted`).
    ASSERT_EQ(h.fixture.runtime
                  ->reconcile("tenant:runtime", child_a_id,
                              ProgramEffectResolution{call_id_a, ProgramEffectReconciliation::Unknown,
                                                      std::nullopt, "trace-exp-a-u", {}})
                  .wait()
                  .status(),
              ProgramTerminalStatus::AmbiguousEffect);
    ASSERT_EQ(h.fixture.runtime
                  ->reconcile("tenant:runtime", grand_id,
                              ProgramEffectResolution{call_id_g, ProgramEffectReconciliation::Unknown,
                                                      std::nullopt, "trace-exp-g-u", {}})
                  .wait()
                  .status(),
              ProgramTerminalStatus::AmbiguousEffect);

    // Wait for await timeout to fire and cancel execute_expand while gate waits; gate exits on
    // cancellation (or at worst after releasing).
    const auto ambig_root = root.wait();
    ASSERT_EQ(ambig_root.status(), ProgramTerminalStatus::AmbiguousEffect)
        << ambig_root.serialize_canonical();

    const auto frag_during = h.fixture.task_graph_fragments->load(fragment_id);
    ASSERT_TRUE(frag_during.has_value());
    EXPECT_EQ(task_record(*frag_during, "b").state, TaskGraphTaskState::Active);
    EXPECT_EQ(task_record(*frag_during, "c").state, TaskGraphTaskState::Cancelled);
    expect_parent_refuses_direct_actions_on_ambiguous_child(
        *h.fixture.runtime, root.run_id(), std::set<std::string>{child_a_id, child_b_id});

    ASSERT_EQ(h.fixture.runtime
                  ->reconcile("tenant:runtime", child_a_id,
                              ProgramEffectResolution{
                                  call_id_a, ProgramEffectReconciliation::Completed,
                                  json{{"channels", json{{"value", json{{"value", "a-done"}}}}}},
                                  "trace-exp-a-done", {}})
                  .wait()
                  .status(),
              ProgramTerminalStatus::Completed);
    ASSERT_EQ(h.fixture.runtime
                  ->reconcile("tenant:runtime", grand_id,
                              ProgramEffectResolution{
                                  call_id_g, ProgramEffectReconciliation::Completed,
                                  json{{"channels", json{{"value", json{{"value", "g-done"}}}}}},
                                  "trace-exp-g-done", {}})
                  .wait()
                  .status(),
              ProgramTerminalStatus::Completed);
    ASSERT_TRUE(wakes.wait_for(child_b_id, neograph::program::detail::WakePausedParentReason::Continued));
    ASSERT_TRUE(wakes.wait_for(root.run_id(), neograph::program::detail::WakePausedParentReason::Continued));
    const auto root_stored = h.fixture.journal->load("tenant:runtime", root.run_id());
    ASSERT_TRUE(root_stored.has_value());
    ASSERT_TRUE(finished.wait_for(root.run_id(), root_stored->continuation().attempt));
    const auto parent_done = h.fixture.runtime->reconnect("tenant:runtime", root.run_id()).wait();
    EXPECT_EQ(parent_done.status(), ProgramTerminalStatus::TimedOut)
        << parent_done.serialize_canonical();
    const auto b_done = h.fixture.runtime->reconnect("tenant:runtime", child_b_id).wait();
    EXPECT_EQ(b_done.status(), ProgramTerminalStatus::Completed);
}

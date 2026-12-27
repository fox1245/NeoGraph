#pragma once

#include "synthesis_heads_cache.h"
#include <neograph/graph/engine.h>
#include <neograph/hook_runtime.h>
#include <neograph/program/event.h>
#include <neograph/program/core_tool_grant.h>
#include <neograph/program/core_provider_call.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/handle.h>
#include <neograph/program/journal.h>
#include <neograph/program/module.h>
#include <neograph/program/result.h>
#include <neograph/program/transition_store.h>
#include <neograph/program/task_graph_fragment.h>
#include "catalog_access.h"
#include "checked_transitions.h"
#include "end_room.h"
#include "../core/host_timer.h"
#include "lock_audit.h"
#include "operation_lock.h"
#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/strand.hpp>
#include <asio/system_executor.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <deque>
#include <exception>
#include <map>
#include <memory>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neograph::program::detail {

// A held Core resumes the same attempt. Settle its wall time on the attempt's
// monotonic clock, not by adding separately rounded journal-clock intervals.
inline std::uint64_t remaining_attempt_wall_time(
    std::uint64_t grant, std::chrono::steady_clock::time_point started,
    std::chrono::steady_clock::time_point sampled) noexcept {
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(sampled - started).count();
    if (elapsed <= 0) return grant;
    const auto spent = static_cast<std::uint64_t>(elapsed);
    return spent >= grant ? 0 : grant - spent;
}

// The system-clock deadline `remaining` after `system_now`. Subtracting a `system_now` before 1970 (a negative count)
// from `max()` overflows a signed 64-bit count, whereas adding a non-negative `system_clock::duration` to a time point
// at or before the epoch cannot overflow `max()`.
inline std::chrono::system_clock::time_point deadline_after(std::chrono::system_clock::time_point system_now,
                                                            std::chrono::steady_clock::duration   remaining) noexcept {
    using clock       = std::chrono::system_clock;
    const auto latest = clock::time_point::max();
    if (system_now >= latest) return latest;
    if (remaining <= std::chrono::steady_clock::duration::zero()) return system_now;
    const auto remaining_system = std::chrono::duration_cast<clock::duration>(remaining);
    if (system_now > clock::time_point{} && remaining_system >= latest - system_now) return latest;
    return system_now + remaining_system;
}

enum class CancellationCause : std::uint8_t {
    None,
    User,
    Timeout,
    RuntimeShutdown,
    EventSink,
    ParentTerminal,
};
class EventSinkError final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class StoreWriteFailure final : public std::runtime_error {
public:
    explicit StoreWriteFailure(std::string message, std::exception_ptr cause = {})
        : std::runtime_error(std::move(message)), cause_(std::move(cause)) {}

    [[nodiscard]] const std::exception_ptr& cause() const noexcept { return cause_; }

private:
    std::exception_ptr cause_;
};

[[nodiscard]] bool is_store_write_failure(const std::exception_ptr& error) noexcept;
[[noreturn]] void rethrow_as_store_write_failure_if_transient(std::exception_ptr error);

struct RunOutcome {
    ProgramTerminalStatus                 status = ProgramTerminalStatus::Failed;
    json                                  output;
    ProgramUsage                          usage;
    RunBudget                             remaining_budget{};
    std::optional<CoreCheckpointIdentity> checkpoint;
    std::optional<ProgramInterrupt>       interrupt;
    std::optional<ProgramFailure>         failure;
    std::vector<std::string>              execution_trace;
    std::optional<UsageAccumulator::AuthoritySnapshot> provider_budget_authority;
    std::vector<ProgramMonetaryRecord>    monetary_records;
};

/**
 * The interrupted runs whose cancellation was accepted and is not recorded yet. Where ProgramHandle::cancel() cannot wait
 * for the transition store it schedules the Cancelled state of an interrupted run as a task of the executor, and keeps
 * a claim on the run until that task ends. There is one claim per run, shared by the runtimes that use one transition
 * store: a second call finds the claim and schedules nothing, and a resume of the run, which would compete with that
 * task for the same record, is refused while the claim stands.
 */
class PendingCancellations : public std::enable_shared_from_this<PendingCancellations> {
public:
    using Key = std::pair<std::string, std::string>;

    /// Held by the task that records the cancellation; releases the run when it ends, or when the task is destroyed
    /// without having run (the executor went away).
    class Claim {
    public:
        Claim() noexcept = default;
        Claim(Claim&& other) noexcept : set_(std::move(other.set_)), key_(std::move(other.key_)) {}
        Claim& operator=(Claim&& other) noexcept {
            if (this != &other) {
                release();
                set_ = std::move(other.set_);
                key_ = std::move(other.key_);
            }
            return *this;
        }
        Claim(const Claim&)            = delete;
        Claim& operator=(const Claim&) = delete;
        ~Claim() { release(); }

        explicit operator bool() const noexcept { return static_cast<bool>(set_); }
        void     release() noexcept {
            if (auto set = std::move(set_)) set->end(key_);
            set_.reset();
        }

    private:
        friend class PendingCancellations;
        Claim(std::shared_ptr<PendingCancellations> set, Key key) noexcept
            : set_(std::move(set)), key_(std::move(key)) {}
        std::shared_ptr<PendingCancellations> set_;
        Key                                   key_;
    };

    /// The claim on the run, or an empty claim when one stands already.
    Claim begin(std::string_view owner_scope, std::string_view run_id) {
        Key             key{std::string(owner_scope), std::string(run_id)};
        std::lock_guard lock(mutex_);
        if (!runs_.insert(key).second) return {};
        return Claim(shared_from_this(), std::move(key));
    }

    bool pending(std::string_view owner_scope, std::string_view run_id) const {
        std::lock_guard lock(mutex_);
        return runs_.count(Key{std::string(owner_scope), std::string(run_id)}) != 0;
    }

private:
    void end(const Key& key) noexcept {
        std::lock_guard lock(mutex_);
        runs_.erase(key);
    }

    mutable PureMutex mutex_;
    std::set<Key>     runs_;
};

/**
 * The executors and the blocking rules of one ProgramRuntime, shared by every RunControl it creates (#557). Without
 * RuntimeConfig::executor the three executors are the runtime's own pools (attempts on one, deadlines on another,
 * waiters on the system executor), as they always were. With it, all three are that executor.
 *
 * Every handle of the runtime shares the scheduler, so it may live longer than the execution contexts of its
 * executors. It holds them only until one of those contexts shuts down, which a context does as it is destroyed, before
 * it destroys its services: the context then closes the scheduler (close()), which drops every executor and the
 * host's thread test. A closed scheduler reaches no context: the accessors throw P_EXECUTOR_DESTROYED, and no thread
 * runs its executors. A RunControl keeps no executor of its own; a wait makes its strand when it has to wait.
 */
struct RuntimeScheduler {
    /// Installs the executors before the scheduler is shared. `host_executor` is RuntimeConfig::executor as the host
    /// gave it (empty for the runtime's own pools), and `running_in_this_thread` is
    /// RuntimeConfig::executor_identity.running_in_this_thread: when it is empty, the thread is found from
    /// `host_executor` when that is the executor of an io_context or a thread_pool, or a strand of either.
    void install(asio::any_io_executor attempts,
                 asio::any_io_executor deadlines,
                 asio::any_io_executor waiters,
                 asio::any_io_executor host_executor,
                 std::function<bool()> running_in_this_thread);
    /// The executor that attempts and the runtime's tasks run on.
    asio::any_io_executor attempts() const;
    /// The executor that deadline timers run on.
    asio::any_io_executor deadlines() const;
    /// A strand of the executor that waiters run on, made for one wait: a wait registers its timer and starts waiting in
    /// one handler of it, and its waker cancels the timer there.
    asio::strand<asio::any_io_executor> waiter_strand() const;
    /// True once the execution context of one of the executors has shut down.
    bool closed() const noexcept;
    /// Drops the executors and the host's thread test. Called by an execution context of the executors as it shuts
    /// down; the copies are destroyed while the context still has its services.
    void close() noexcept;

    /// RuntimeConfig::executor was given.
    bool injected = false;
    /// The executor is pumped by a host's event loop, or the build has no threads to wait on.
    bool host_pumped = false;
    /// RuntimeConfig::javascript_stack_bytes, 0 resolved to the default: the stack of a JavaScript control source.
    std::size_t javascript_stack_bytes = 0;
    /// Every store the runtime reads is a Sync...Store, so its awaitable operations complete at once (the catalog's
    /// stores are not part of this answer: the catalog answers for itself).
    bool stores_inline = true;

    /// True when the calling thread runs the injected executor. Always false for the runtime's own pools.
    bool on_executor_thread() const;
    /// True when the calling thread runs a task of this runtime: a thread of the injected executor, or of the runtime's
    /// own attempt or deadline pool. A call that waits for a store must not be made there.
    bool runs_on_attempt_thread() const;
    /// Throws ProgramBlockingCallRefused when a synchronous call, which does store work on the calling thread and
    /// would hang a host loop, must not run here.
    void require_synchronous_call(std::string_view operation, std::string_view alternative) const;
    /// Throws ProgramBlockingCallRefused when a call that waits for a Program's work must not wait here: on a
    /// host-pumped executor, and on a thread that runs the injected executor.
    void require_wait(std::string_view operation, std::string_view alternative) const;

    /**
     * The synchronous API of the runtime: runs the coroutine body it shares with its awaitable form to completion on
     * the calling thread. Throws ProgramBlockingCallRefused, before the body starts, where waiting would hang the
     * thread: a host-pumped executor (require_synchronous_call), and, when a store is not synchronous, a thread
     * that runs the executor or a turn of a host's event loop. Stores that complete at once never wait.
     */
    template <typename R>
    R run_blocking(asio::awaitable<R> body, std::string_view operation, std::string_view alternative,
                   bool inline_stores) const {
        require_synchronous_call(operation, alternative);
        if (!inline_stores) {
            if (on_executor_thread())
                throw ProgramBlockingCallRefused(
                    std::string(operation), std::string(alternative),
                    "it is called on a thread that runs the runtime's executor");
            if (async::in_host_turn())
                throw ProgramBlockingCallRefused(
                    std::string(operation), std::string(alternative),
                    "it is called inside a turn of a host's event loop, which a blocked thread cannot turn");
        }
        return run_to_completion(std::move(body), operation);
    }

private:
    /// Guards everything below, which close() drops.
    mutable PureMutex     executors_mutex_;
    std::atomic_bool      closed_{false};
    asio::any_io_executor attempts_;
    asio::any_io_executor deadlines_;
    asio::any_io_executor waiters_;
    asio::any_io_executor host_executor_;
    std::shared_ptr<const std::function<bool()>> running_in_this_thread_;
};


#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Testing only: the steps that build the content of a run's end, as an end refused for a document limit meets them:
/// the result of the end the attempt decided and its terminal record, the result a caller is told for an end that was
/// not stored and that result without its output and trace, the result of the end without the refused part and its
/// terminal record. The barest end has no step here; barest_end (runtime.cpp) says where each of its parts comes from.
/// An ordinary build has none of this.
enum class EndBuildStep : std::uint8_t {
    OwnEnd,
    OwnEndRecord,
    Report,
    ReportWithoutOutput,
    EndWithoutRefusedPart,
    EndWithoutRefusedPartRecord,
    Count,  ///< The number of steps above; not a step.
};
/// Testing only: called with the run's id before each EndBuildStep of an end of that run. A seam that throws a
/// document limit there fails the step as a document over the limit fails it. An empty seam removes it.
using EndBuildSeam = std::function<void(std::string_view run_id, EndBuildStep step)>;
void set_end_build_seam_for_testing(EndBuildSeam seam);
/// Testing only: told, at each admission that measures the room of a run's barest end, the run and the size of the
/// largest barest end of the run with every part at its bound, or nothing when one of them does not fit. An empty
/// observer removes it.
using BarestEndRoomObserver = std::function<void(std::string_view run_id, std::optional<std::size_t> largest)>;
void set_barest_end_room_observer_for_testing(BarestEndRoomObserver observer);
/// Testing only: while set, runs are admitted as before the room of their barest end was checked (no room is measured
/// and none refuses an admission), so that a test can hold a run admitted before that rule.
void set_admission_before_the_room_rule_for_testing(bool before);
/// Testing only: while set, each admission that establishes the room of a run's barest end also builds every barest
/// end of the run with every part at its bound and tells the observer the measure of the largest (nothing when one of
/// them does not fit), so that a test can compare the room it keeps with the ends it stands for. An empty observer
/// removes it.
void set_barest_end_reference_observer_for_testing(BarestEndRoomObserver observer);
/// Testing only: how many barest ends were built to measure the room of a run's barest end, in this process.
std::uint64_t barest_ends_built_for_testing() noexcept;
/// Testing only: while set, the room of a run's barest end established from then on leaves only `spare` beyond what the
/// run takes when it is established, instead of reaching the document limit.
void set_end_room_spare_for_testing(std::optional<std::size_t> spare);
/// Testing only: while set, each run whose room is established from then on is remembered by its id, for the three
/// functions below; unset forgets them.
void set_end_room_registry_for_testing(bool remember);
/// Testing only: the room of `run_id`'s barest end, while the run is remembered.
std::shared_ptr<EndRoomAccount> end_room_for_testing(std::string_view run_id);
/// Testing only: the charge the room of `run_id`'s barest end holds now, and the largest debit it was asked for.
std::optional<std::size_t> end_room_used_for_testing(std::string_view run_id);
std::optional<std::size_t> end_room_largest_debit_for_testing(std::string_view run_id);
/// Testing only: the measure of the largest barest end of `run_id` (built, as at its first record) with the settled
/// parts `records` and `authority`; nothing when one does not fit or the run is not remembered.
std::optional<std::size_t> barest_end_with_settled_parts_for_testing(
    std::string_view run_id, const std::vector<ProgramMonetaryRecord>& records,
    const UsageAccumulator::AuthoritySnapshot& authority);
/// Testing only: while set, measuring the model of the room of a run's barest end fails, as a measure that is not
/// additive in a value of the run fails.
void set_end_room_calibration_failure_for_testing(bool fails);
/// Testing only: how many models of the room of a run's barest end the process keeps now, over every version.
std::size_t end_room_models_kept_for_testing();
/// Testing only: told each terminal publication of a run as it is handed to the store, with the run's id. An empty
/// observer removes it.
using TerminalPublicationObserver = std::function<void(std::string_view run_id, const ProgramTransitionPublication&)>;
void set_terminal_publication_observer_for_testing(TerminalPublicationObserver observer);
/// Testing only: the canonical text of the barest end of `run_id` with the status `status` after a refusal for `limit`,
/// every part that grows over the run's life at its bound, as the room builds it; nothing when it does not fit or the
/// run is not remembered (set_end_room_registry_for_testing).
std::optional<std::string> barest_end_at_bounds_text_for_testing(std::string_view run_id, ProgramTerminalStatus status,
                                                                 neograph::detail::JsonLimit limit);
/// Testing only: what the room of a run's barest end took from its run when a start or a spawn established it by its
/// version's model, in this process: copies of the first record's text, walks over that text, walks over the input,
/// and keys of the model's shape built as their own strings (a shape holds no string: none is); also, over every admission, the models of a version's room
/// measured and the run's own values whose charge a room by a model took.
struct EndRoomStartCosts {
    std::uint64_t record_text_copies = 0;
    std::uint64_t record_walks       = 0;
    std::uint64_t input_walks        = 0;
    std::uint64_t shape_keys_built   = 0;
    std::uint64_t models_measured    = 0;
    std::uint64_t value_walks        = 0;
    /// The measures, on a later run's stand-ins, of how often the end names values the run holds at another charge
    /// than its model's stand-in (each measure counted once, whatever number of values it counts).
    std::uint64_t value_counts_measured = 0;
};
EndRoomStartCosts end_room_start_costs_for_testing() noexcept;
/// Testing only: the steps of an admission that looks up the model of its run's room and finds none: it found none
/// (NotFound), then it measures one (Measuring). Called with the run's id; an empty seam removes it.
enum class EndRoomModelStep : std::uint8_t { NotFound, Measuring };
using EndRoomModelSeam = std::function<void(std::string_view run_id, EndRoomModelStep step)>;
void set_end_room_model_seam_for_testing(EndRoomModelSeam seam);
/// Testing only: the work of the measures of rooms' models while it is counted (set_end_room_measure_work_counted_
/// for_testing), over every admission: the models measured; the barest ends built of the runs that measured them, and
/// those of the stand-ins the models were measured on; and the work of the canonical writer, of the strict reader, of
/// the measures of texts and of the hashes of identities done for each of the two.
struct EndRoomMeasureWork {
    std::uint64_t                             models        = 0;
    std::uint64_t                             run_ends      = 0;
    std::uint64_t                             stand_in_ends = 0;
    std::uint64_t                             status_ends   = 0;  // of either, those built for a status and a limit
    neograph::detail::CanonicalJsonWorkCounts run;
    neograph::detail::CanonicalJsonWorkCounts stand_ins;
};
void               set_end_room_measure_work_counted_for_testing(bool counted);
/// Testing only: how many statuses a barest end can have.
std::size_t        replacing_end_status_count_for_testing();
EndRoomMeasureWork end_room_measure_work_for_testing();
/// Testing only: while set, each measure of a room's model also measures each stand-in and each barest end of the run
/// it measures in full (its texts written and walked whole, its identities hashed) and compares the two measures, a
/// refusal for a limit with the limit it names; and each admission that establishes a room by its version's model also
/// builds every barest end of its run (every status, both limits) and compares the room with the largest: the same
/// charge, a depth no less, or a refusal on both sides. The comparisons made since it was set, those of two refusals,
/// and each difference found.
struct EndRoomMeasureOracle {
    std::uint64_t            comparisons = 0;
    std::uint64_t            refusals    = 0;
    std::vector<std::string> differences;
};
void                 set_end_room_measure_oracle_for_testing(bool on);
EndRoomMeasureOracle end_room_measure_oracle_for_testing();
#endif

class RunControl;
#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Testing only: the size an admission measures for the barest end of `control`'s run after its first publication
/// `first` (with its lineage), `relation_child` being the child record of the parent's relation row of a child run;
/// nothing when a barest end of the run does not fit.
std::optional<std::size_t> barest_end_room_for_testing(const RunControl&                        control,
                                                       const ProgramTransitionPublication&      first,
                                                       const std::optional<ProgramChildRecord>& relation_child);
/// Testing only: the size of the one barest end of `control`'s run with the status `status` after a refusal for
/// `limit`, every part that grows over the run's life at its bound, as the room measures each barest end; nothing when
/// it does not fit.
std::optional<std::size_t> barest_end_at_bounds_for_testing(const RunControl&                        control,
                                                            const ProgramTransitionPublication&      first,
                                                            const std::optional<ProgramChildRecord>& relation_child,
                                                            ProgramTerminalStatus                    status,
                                                            neograph::detail::JsonLimit              limit);
#endif
// The last two arguments are a task-graph budget override and whether it is exact. An
// inexact override (schema-1 fragments) reads 0 as "the link's whole ceiling"; an exact one
// (schema-2 fragments) reads 0 as nothing, as RunBudget does (#412).
// The child callbacks read stores, so they are awaitable (#557) and take their arguments by value.
using ChildLaunchCallback =
    std::function<asio::awaitable<std::shared_ptr<RunControl>>(std::string, json, std::string, std::string,
                                                               std::optional<TaskGraphBudget>, bool)>;
using ChildBindingValidationCallback = std::function<asio::awaitable<void>(std::string, std::string)>;
/// The budget a new spawn of a child binding is granted: the same value that the launch of that child derives, or
/// nothing when the binding names a child the run already holds (its grant is in the relation head already).
using ChildGrantCallback = std::function<asio::awaitable<std::optional<RunBudget>>(std::string)>;
/// True when a child relation for (`binding`, `operation_id`, `execution_key`) is already recorded on the parent
/// run (either inherited or durably written under the deterministic child id); used so replay carving does not
/// double-count children already present in `children_held()`.
using ChildRelationRecordedCallback = std::function<asio::awaitable<bool>(
    std::string binding, std::string operation_id, std::string execution_key)>;
/// The part of a run's grant that its running attempt has not spent yet, read at the moment of the call (model
/// tokens, money, Program operations and Core steps; the other fields of the returned budget are not meaningful).
using LiveRemainingProvider = std::function<RunBudget()>;
enum class ChildRecoveryMode { None, Synthesis, Existing, Unrecorded };
using ChildRecoveryCallback =
    std::function<asio::awaitable<ChildRecoveryMode>(std::string,
                                                     json,
                                                     std::string,
                                                     std::optional<std::string>)>;
using ExistingChildReconnectCallback =
    std::function<asio::awaitable<std::shared_ptr<RunControl>>(std::string,
                                                               json,
                                                               std::string,
                                                               std::optional<std::string>)>;
/// What the cancellation of one descendant run did.
enum class DescendantCancellation : std::uint8_t {
    Cancelled,     // cancelled through a control of this process, or its Cancelled end written from its record
    LeftToEnder,   // Running with nothing beyond its first publication and no attempt of it executing in this process:
                   // nothing written; its parent's end ends it (the parent's UnstartedChildrenEnder)
    NotCancelled,  // over already, or its cancellation failed: the caller reads its record
    EndNotWritten,  // a control read back from its record did not write its Cancelled end (the record moved on, a
                    // compare was lost, the store failed): the caller reads its record
    RunningWithoutCheckpoint,  // Running without a checkpoint and moved on from its first publication, and no attempt
                               // of it executes in this process: its Cancelled end needs a checkpoint that only an
                               // attempt makes, so nothing is written and the run is not cancelled
};
/// The reason a parent's P_CHILD_CANCEL_FAILED notice gives for a RunningWithoutCheckpoint child.
inline constexpr std::string_view kChildCancelReasonRunningWithoutCheckpoint = "running_without_checkpoint";
/// The reason a parent's P_CHILD_CANCEL_FAILED notice gives for an EndNotWritten child that is not ended.
inline constexpr std::string_view kChildCancelReasonEndNotWritten = "cancelled_end_not_written";
/// The reason a parent's P_CHILD_CANCEL_FAILED notice gives when a non-standard exception stopped the handling.
inline constexpr std::string_view kChildCancelReasonNonStandardException = "non_standard_exception";
/// The reason a parent's P_CHILD_CANCEL_FAILED notice gives for a child that the ender's second decision finds showing
/// nothing beyond its first publication again: only the ender ends such a child, and it has passed it.
inline constexpr std::string_view kChildCancelReasonUnstartedAtSecondDecision = "unstarted_at_second_decision";
/// Ends the run (owner scope, run id), a descendant of a run being cancelled (#658): through its live control if
/// this process executes it, else from its record. A paused parent holds no control of a child that was resumed
/// since it paused, in this process or another.
using DescendantCancelCallback = std::function<asio::awaitable<DescendantCancellation>(
    std::string, std::string, CancellationCause, std::shared_ptr<ReentrantOperationLock>)>;

struct AsyncWaiter {
    std::weak_ptr<async::HostTimer> timer;
};

enum class LiveOperationChargeStatus : std::uint8_t { Charged, Exhausted, Cancelled };
struct LiveOperationCharge {
    LiveOperationChargeStatus status    = LiveOperationChargeStatus::Exhausted;
    std::uint64_t             new_total = 0;
};

struct HeldProgramHandoff {
    std::uint64_t       request_id = 0;
    ExactProgramHandoff handoff;
};

struct RecordedRunReplay {
    std::string source_run_id;
    UsageAccumulator::AuthoritySnapshot provider_authority;
    std::map<std::string, std::deque<ProgramOperationEvent>> operations;
    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
};

class RunControl final : public std::enable_shared_from_this<RunControl> {
private:
    static asio::awaitable<ProgramResult>
    wait_async_with_control(std::shared_ptr<const RunControl> control);

public:
    RunControl(std::string                                owner_scope,
               std::string                                run_id,
               std::uint64_t                              attempt,
               std::shared_ptr<const MaterializedProgram> materialized,
               std::string                                binding_fingerprint,
               ProgramPersistedInvocation                 execution_invocation,
               RunInvocation                              invocation,
               std::string                                core_thread_id,
               std::uint64_t                              event_sequence,
               std::shared_ptr<ProgramEventSink>          sink,
               std::shared_ptr<const RuntimeScheduler>    scheduler,
               std::shared_ptr<graph::CheckpointStore>    checkpoints,
               std::shared_ptr<graph::Store>              state_store,
               CheckedTransitions                         transitions,
               std::optional<ProgramExecutionLease>       execution_lease = std::nullopt,
               std::string                                logical_run_id  = {},
               std::uint64_t                              fence           = graph::kInitialCheckpointWriteFence);
    /// A control for a run read back from the store; `events` are the run's events, which the caller has loaded.
    RunControl(ProgramRunRecord record,
               std::vector<ProgramEvent> events,
               CheckedTransitions transitions,
               std::shared_ptr<sp::NativeArchive> archive,
               std::shared_ptr<const RuntimeScheduler> scheduler);

    /// Awaited by complete_async after the terminal state is published.
    using CompletionCallback = std::function<asio::awaitable<void>(ProgramResult)>;
    using InterruptedPublishedCallback = std::function<asio::awaitable<void>()>;
    using TerminalCleanup = std::function<void()>;
    void set_completion_callback(CompletionCallback callback) noexcept;
    void set_interrupted_published_callback(InterruptedPublishedCallback callback) noexcept;
    void set_child_launch_callback(ChildLaunchCallback callback) noexcept;
    /**
     * Registers per-attempt cleanup that runs before the terminal transition
     * is published.  Admission leases use this to free host capacity before a
     * completed handle can start the next Program.
     */
    void add_terminal_cleanup(TerminalCleanup cleanup);
    void                        add_logical_cleanup(TerminalCleanup cleanup);
    /// Hands the run's children, cleanups and completion callback to `successor`. `held` is the coordination lock when
    /// the caller holds it (see cancel_async).
    asio::awaitable<void>       retire_to(std::shared_ptr<RunControl> successor,
                                          std::shared_ptr<ReentrantOperationLock> held = {});
    std::shared_ptr<RunControl> following_successor() const;
    bool                        has_successor() const noexcept;
    const std::shared_ptr<graph::CheckpointStore>& fenced_checkpoints() const noexcept {
        return fenced_checkpoints_;
    }
    bool                        refusal_claimed() const noexcept {
        return refusal_claimed_fence_.load(std::memory_order_acquire) != 0;
    }
    bool                        try_claim_refusal(std::uint64_t attempt_fence) noexcept {
        std::uint64_t expected = 0;
        return refusal_claimed_fence_.compare_exchange_strong(
            expected, attempt_fence, std::memory_order_acq_rel);
    }
    void                        begin_attempt_op() noexcept;
    void                        end_attempt_op() noexcept;
    asio::awaitable<void>       drain_attempt_ops_async(std::size_t own_op_tokens = 0) const;
    void                        cancel_attempt_for_refusal() noexcept;
    void                        abort_attempt_for_store_failure() noexcept;
    [[nodiscard]] bool          aborted_for_store_failure() const noexcept {
        return store_failure_aborted_.load(std::memory_order_acquire);
    }
    asio::awaitable<void>       complete_taken_over(std::uint64_t stored_fence);
    asio::awaitable<void>       complete_recovery_failed(std::string message);
    asio::awaitable<void>       complete_store_failure_async(std::exception_ptr cause,
                                                             std::string        operation_id = "root");
    asio::awaitable<void>       complete_from_durable(ProgramResult result);
    using SelfTakeoverCallback = std::function<asio::awaitable<void>(
        const graph::CheckpointWriteFenceRefusal&, std::size_t own_op_tokens)>;
    void                        set_self_takeover_callback(SelfTakeoverCallback callback) noexcept;
    asio::awaitable<void>       handle_write_fence_refusal(
        const graph::CheckpointWriteFenceRefusal& refusal,
        std::size_t                               own_op_tokens);
    /**
     * Registers the host-owned policy/store boundary used by
     * expand_task_graph.  The callback is consulted only after the proposal
     * has been selected from the operation's typed source contract.
     */
    void set_task_graph_expansion_context(
        std::shared_ptr<TaskGraphFragmentStore> store,
        TaskGraphExpansionPolicyResolver        policy_resolver) noexcept;
    std::shared_ptr<TaskGraphFragmentStore> task_graph_fragments() const;
    std::optional<TaskGraphExpansionPolicy> task_graph_policy(
        std::string_view expansion_operation_id) const;
    void set_child_binding_validation_callback(ChildBindingValidationCallback callback) noexcept;
    void set_child_recovery_callback(ChildRecoveryCallback callback) noexcept;
    void set_child_grant_callback(ChildGrantCallback callback) noexcept;
    void set_child_relation_recorded_callback(ChildRelationRecordedCallback callback) noexcept;
    /// A plan parent publishes no spend while its attempt runs, so the remainder its record stores lags what the
    /// attempt has spent. The attempt registers a provider of the live remainder, and the admission of a new child
    /// holds the child's grant against the lesser of the two (model tokens, money, Program operations and Core steps).
    void set_live_remaining_budget(LiveRemainingProvider provider) noexcept;
    /// The attempt's unspent model tokens, money, Program operations and Core steps now; nothing when no attempt
    /// registered a provider.
    std::optional<RunBudget> live_remaining_budget() const;
    std::uint64_t                        live_operations() const noexcept;
    asio::awaitable<LiveOperationCharge> charge_live_operations_async(std::uint64_t count);
    std::optional<std::uint64_t> try_reserve_pending_child_operations(std::uint64_t child_ops) const noexcept;
    void                         release_pending_child_operations(std::uint64_t child_ops) const noexcept;
    void                         commit_pending_child_spawn(const RunBudget& child_granted_budget,
                                                            std::uint64_t    child_ops) const noexcept;
    /// What a new spawn of `binding` is granted (see ChildGrantCallback); nothing when the run has no child launcher.
    asio::awaitable<std::optional<RunBudget>> child_grant(std::string binding) const;
    /// True when the parent already has a recorded child relation for `(binding, operation_id, execution_key)`.
    asio::awaitable<bool> has_recorded_child_relation(std::string binding,
                                                      std::string operation_id,
                                                      std::string execution_key) const;
    /// Reads the run's relation head and keeps its aggregate: the budget the run's children hold. Does nothing for a
    /// run whose granted budget allows no children. Called when an attempt starts and after the run launches or
    /// reconnects a child, never per Core step.
    asio::awaitable<void> refresh_children_held() const;
    /// The last aggregate read by refresh_children_held; the whole budget except wall time and concurrency counts.
    RunBudget children_held() const;
    bool      children_held_is_synced() const noexcept;
    void      invalidate_children_held_sync() const noexcept;
    void      record_child_held_spawn_if_synced(const RunBudget& child_granted_budget) const noexcept;
    /// The run's child-synthesis records as this control last read them, or nothing. The log grows only by publications
    /// that carry a synthesis record, and each of those calls forget_synthesis_heads; a control that was taken over
    /// reads from the store.
    std::optional<std::vector<ProgramChildSynthesisRecord>> cached_synthesis_heads() const;
    /// Keeps `heads` read while the control's synthesis epoch was `epoch` (see synthesis_epoch); refused when a
    /// publication of a synthesis record ran since.
    void cache_synthesis_heads(std::vector<ProgramChildSynthesisRecord> heads, std::uint64_t epoch) const;
    std::uint64_t synthesis_epoch() const;
    void forget_synthesis_heads() const;
    void set_existing_child_reconnect_callback(ExistingChildReconnectCallback callback) noexcept;
    void set_descendant_cancel_callback(DescendantCancelCallback callback) noexcept;
    asio::awaitable<std::shared_ptr<RunControl>> reconnect_existing_child(
        std::string                binding,
        json                       input,
        std::string                operation,
        std::optional<std::string> execution_key = std::nullopt) const;
    asio::awaitable<ChildRecoveryMode> can_recover_child(
        std::string                binding,
        json                       input,
        std::string                operation,
        std::optional<std::string> execution_key = std::nullopt) const;
    void set_hook_runtime(std::shared_ptr<HookRuntime> runtime) noexcept;
    /// The host's lifecycle runtime, which also emits the tool Hooks of the
    /// run's Core tool calls; null when the host configured none.
    std::shared_ptr<HookRuntime> hook_runtime() const;
    void set_artifact_arena(std::shared_ptr<WasmArtifactArena> arena) noexcept;
    std::shared_ptr<WasmArtifactArena> resolve_artifact_arena(bool create_if_missing);
    void set_core_tool_grant_resolver(ProgramCoreToolGrantResolver resolver);
    void set_core_tool_grant_awaitable_resolver(ProgramCoreToolGrantAwaitableResolver resolver);
    /// The grant for one Core operation. Awaits the host's store when the resolver is the awaitable one.
    asio::awaitable<std::optional<ProgramCoreToolGrant>> resolve_core_tool_grant(std::string operation_id) const;
    void set_core_provider_call_resolver(ProgramCoreProviderCallResolver resolver,
                                         bool required = false);
    std::shared_ptr<graph::ProviderCallBroker> resolve_core_provider_call_broker(
        std::string_view operation_id) const;
    /// The attempt's monetary account, passed to provider call resolvers.
    void set_monetary_account(std::shared_ptr<ProgramMonetaryAccount> account);
    /// The room of the run's barest end, kept from when the attempt's first record is made (runtime.cpp,
    /// establish_end_room); none for a run whose room was not established.
    void                            set_end_room(std::shared_ptr<EndRoomAccount> room);
    std::shared_ptr<EndRoomAccount> end_room() const;
    /// The token account of an attempt settled without running again, passed
    /// to provider call resolvers (#381).
    void set_journaled_usage(std::shared_ptr<UsageAccumulator> usage);
    void emit_lifecycle_hook(HookPhase phase, const ProgramEvent& event,
                             std::optional<ProgramTerminalStatus> status = {},
                             bool observe_cancellation = true) const;

    const std::string                                owner_scope;
    const std::string                                run_id;
    const std::string                                logical_run_id;
    /// Set before dispatch from the immutable publication that created this generation.
    std::vector<ProgramChildRecord>                   inherited_children;
    const std::string                                program_version_id;
    const std::string                                bundle_id;
    const std::string                                binding_fingerprint;
    std::string                                       operation_id{"root"};
    const std::uint64_t                              attempt;
    const std::uint64_t                              fence = graph::kInitialCheckpointWriteFence;
    const std::shared_ptr<const MaterializedProgram> materialized;
    /// A control read back from a stored record: it executes no attempt of the run in this process.
    const bool                                       read_back_from_record = false;
    const ProgramPersistedInvocation                 persisted_invocation;
    const RunInvocation                              invocation;
    const RunBudget                                  granted_budget;
    const std::chrono::steady_clock::time_point      started_at;
    const std::chrono::steady_clock::time_point      deadline;
    const std::shared_ptr<const RuntimeScheduler>    scheduler;
    const std::string                                core_thread_id;
    const std::string                                trace_id;
    const std::shared_ptr<graph::CheckpointStore>    checkpoints;
    const std::shared_ptr<graph::Store>              state_store;
    /// The runtime's transition store. Every operation is awaited (#557): nothing of the run waits for it. The run
    /// reads it through the handle and publishes through the handle's checked operations.
    const CheckedTransitions transitions;
    const ProgramTransitionStore& async_transitions() const { return *transitions; }
    const std::shared_ptr<graph::CancelToken>        cancel_token;
    const std::shared_ptr<std::atomic_bool>          budget_exhausted =
        std::make_shared<std::atomic_bool>(false);
    /// Installed only from an authenticated source publication, before execution.
    std::shared_ptr<RecordedRunReplay> recorded_replay;
    /// Runtime-owned custody installed before any Core execution starts.
    std::shared_ptr<sp::NativeArchive> native_history_archive;
    bool portable_provider_history_without_archive = false;
    /// #404: set by reconnect on a typed plan that stopped before its first
    /// Core checkpoint. The attempt dispatches nothing: it returns the run for
    /// reconciliation of the plan operation that may have started, as a
    /// JavaScript callCore without a checkpoint is.
    bool recover_plan_without_checkpoint = false;
    /// #658: cancel() of this control may end a Running run from its record. Set on the synthetic control that
    /// the cancellation of a paused parent makes for a descendant that no process of the host executes.
    bool cancel_running_record_durably = false;
    /// #658: set on the attempt that continues a run paused on a child that has since been answered. Its
    /// pending await or spawn command rejoins the child it already dispatched, with or without
    /// RuntimeConfig::recover_existing_child_commands (which is for a run that a lost process left running).
    bool rejoin_paused_children = false;
    /// Mirrors RuntimeConfig::recover_existing_child_commands so JavaScript command recovery can
    /// distinguish an explicit host opt-in from a paused-child continuation.
    bool recover_existing_child_commands = false;
    /// #405: on the attempt a fork starts with, the source run whose provider
    /// calls the fork's operations repeat, so that a journaling broker replays
    /// them (ProgramCoreProviderCallContext::replay_source).
    struct ForkProviderReplay {
        std::string   run_id;
        std::string   program_version_id;
        std::string   generation_id;   ///< The source's compiled plan identity.
        std::string   root_thread_id;  ///< The source's root Core thread.
        /// The source's Core thread of the checkpoint the fork continues; a
        /// plan fork continues it on its own root thread.
        std::string   forked_thread_id;
        std::uint64_t max_attempt = 0; ///< The source's attempt at the fork.
    };
    std::optional<ForkProviderReplay> fork_provider_replay;
    /// #431: what ProgramHandle::notices() returns; set before the attempt starts.
    /// #543: a broker may add notices while the attempt runs (add_notice), so read
    /// them with notices_snapshot().
    std::vector<ProgramNotice> notices;
    void                       add_notice(ProgramNotice notice);
    std::vector<ProgramNotice> notices_snapshot() const;
    void                       add_external_handle() noexcept {
        external_handle_count_.fetch_add(1, std::memory_order_relaxed);
    }
    void release_external_handle() noexcept {
        external_handle_count_.fetch_sub(1, std::memory_order_release);
    }
    [[nodiscard]] bool has_external_handle() const noexcept {
        return external_handle_count_.load(std::memory_order_acquire) != 0;
    }

    /// Cancels the run. Where the run is interrupted this publishes its Cancelled state, which is a store write: a
    /// coroutine awaits cancel_async; the synchronous cancel is for a thread that may wait, and schedules the write as a
    /// task of the executor where it may not (see the definition).
    /**
     * `held` is the process-wide coordination lock when the caller already holds it: a replacement, a migration or a
     * reconnect that cancels a run, or the cancellation of an ancestor. That lock is not reentrant for a coroutine, so
     * a nested cancellation must not take it again (and it passes it on to the children it cancels).
     * When a store call fails, the run is stopped in memory and the result is whatever that gives (false for an
     * interrupted run). `failure`, when given, receives the exception, which the result cannot carry.
     */
    asio::awaitable<bool> cancel_async(CancellationCause cause,
                                       std::shared_ptr<ReentrantOperationLock> held = {},
                                       std::exception_ptr* failure = nullptr,
                                       bool preserve_paused = false);
    /// The synchronous cancellation: the result says whether it accepted the cancellation (see ProgramHandle::cancel).
    bool              cancel(CancellationCause cause) noexcept;
    /// Stops an executing run in memory at once and leaves the work that needs the store to a task of the executor.
    /// With `durable`, that includes the Cancelled state of an interrupted run, which the task writes. True when the
    /// call stopped an executing run, or scheduled that task.
    bool              cancel_without_waiting(CancellationCause cause,
                                             bool              durable,
                                             bool              preserve_paused = false) noexcept;
    /// The runtimes of one transition store share these claims (see PendingCancellations); set once, when the control
    /// is registered.
    void              set_pending_cancellations(std::shared_ptr<PendingCancellations> pending);
    /// Answers, for a control, whether a later attempt of the same run executes in this process; set when the control
    /// is registered. A handle of an attempt that the run has left has nothing to cancel while that attempt executes.
    void              set_executing_attempt_check(std::function<bool(const RunControl*)> check);
    /// The parent whose children an UnstartedChildrenEnder ends.
    struct EndedParent {
        std::string owner_scope;
        std::string logical_run_id;
        std::string run_id;
        /// The children that the parent's cancellation left to the ender (DescendantCancellation::LeftToEnder), when the
        /// end the parent published is Cancelled; empty for any other end (a terminal hook that blocked it, a deadline).
        std::vector<std::string> left_to_ender = {};
        /// The cause of that cancellation, and the coordination lock that its caller holds (see cancel_async).
        CancellationCause                       cause = CancellationCause::None;
        std::shared_ptr<ReentrantOperationLock> held  = {};
    };
    /// Ends the children that an ended parent created and never started (#655). cancel_async awaits it once a paused
    /// parent's Cancelled state is durable, and complete_async awaits it once the terminal state of a parent whose relation head counts an
    /// open row is durable. It returns a notice for each child that it could not end, and none for a child that
    /// it ended or that another path ended. Set when the control is registered or read back from the stores.
    using UnstartedChildrenEnder = std::function<asio::awaitable<std::vector<ProgramNotice>>(EndedParent)>;
    void              set_unstarted_children_ender(UnstartedChildrenEnder ender);
    /// The terminal publication of this control compares against the run record with this journal head and publishes
    /// nothing when the run has moved on from it. Set by a path that decided from a record it loaded.
    void              set_expected_terminal_head(std::string journal_head);
    std::optional<std::string> expected_terminal_head() const;
    void              set_known_child_relation_record(ProgramChildRecord record);
    std::optional<ProgramChildRecord> known_child_relation_record() const;
    /// Records an awaited live child whose attempt ended Interrupted or AmbiguousEffect so a Running
    /// parent can check for ambiguous awaited descendants when cancellation is requested.
    enum class ReconciledAmbiguityOverride : std::uint8_t { None, Ambiguous, Cleared };
    void              note_awaited_paused_child(std::shared_ptr<RunControl> child);
    void              unnote_awaited_paused_child(const RunControl* child) noexcept;
    std::vector<std::shared_ptr<RunControl>> awaited_paused_children() const;
    bool              has_in_memory_ambiguous_awaited_child() const noexcept;
    asio::awaitable<bool> has_ambiguous_awaited_child() const;
    void              mark_reconciled_ambiguity(ReconciledAmbiguityOverride value) noexcept {
        reconciled_ambiguity_.store(value, std::memory_order_release);
    }
    ReconciledAmbiguityOverride reconciled_ambiguity() const noexcept {
        return reconciled_ambiguity_.load(std::memory_order_acquire);
    }
    void              mark_terminal_completion_attached_published() const noexcept {
        terminal_completion_attached_published_.store(true, std::memory_order_release);
    }
    bool terminal_completion_attached_published() const noexcept {
        return terminal_completion_attached_published_.load(std::memory_order_acquire);
    }
    /// The end of this attempt is built from what the store holds of the run, not from what the attempt holds: the
    /// store refused a JavaScript command's result publication for its size (`refusal`), so it holds the command's
    /// pending entry and reservation and nothing the command staged. complete_async builds that end as it builds an end
    /// refused for a document limit, without trying the end the attempt holds first.
    void              end_from_stored_head(std::exception_ptr refusal);
    std::exception_ptr stored_head_end_refusal() const;
    bool              superseded_by_executing_attempt() const noexcept;
    bool              taken_over() const noexcept { return taken_over_.load(); }
    /// Whether the end this attempt answered with was not stored because it was refused for a document limit (the
    /// refusal's code, TRANSITION_TOO_LARGE_CODE): the attempt stored nothing of its end. Set by complete_async;
    /// whether the attempt still owned the run is a fact of its own (taken_over).
    bool              end_refused_for_limit() const noexcept { return end_refused_for_limit_.load(); }
    /// Set when an operation of this attempt passes the checks before its dispatch: a typed-plan operation or a
    /// JavaScript command, a re-entered or resumed one included. An attempt that never set it dispatched nothing.
    void              note_dispatch() noexcept { dispatched_.store(true, std::memory_order_release); }
    bool              dispatched() const noexcept { return dispatched_.load(std::memory_order_acquire); }
    void              mark_fresh_initial_no_commands() noexcept {
        fresh_initial_no_commands_.store(true, std::memory_order_release);
    }
    bool consume_fresh_initial_no_commands() noexcept {
        return fresh_initial_no_commands_.exchange(false, std::memory_order_acq_rel);
    }
    void mark_fresh_in_process() noexcept {
        {
            std::lock_guard lock(mutex_);
            children_held_        = RunBudget{};
            children_held_loaded_ = true;
            children_held_synced_ = true;
            ++children_held_epoch_;
        }
        fresh_in_process_.store(true, std::memory_order_release);
    }
    void clear_fresh_in_process() noexcept {
        fresh_in_process_.store(false, std::memory_order_release);
        invalidate_children_held_sync();
    }
    bool is_fresh_in_process() const noexcept {
        return fresh_in_process_.load(std::memory_order_acquire) && !taken_over();
    }
    void mark_generated_run_id() noexcept {
        generated_run_id_.store(true, std::memory_order_release);
    }
    bool has_generated_run_id() const noexcept {
        return generated_run_id_.load(std::memory_order_acquire);
    }
    bool claim_fresh_core_thread_first_use(const std::string& thread_id) noexcept {
        if (!has_generated_run_id() || !is_fresh_in_process() || attempt != 1 || recorded_replay) {
            return false;
        }
        std::lock_guard lock(mutex_);
        return claimed_fresh_core_threads_.insert(thread_id).second;
    }
    void mark_publishing_interrupted_or_terminal() noexcept {
        publishing_interrupted_or_terminal_.store(true, std::memory_order_release);
    }
    bool is_publishing_interrupted_or_terminal() const noexcept {
        return publishing_interrupted_or_terminal_.load(std::memory_order_acquire);
    }
    void              mark_taken_over(std::uint64_t stored_fence);
    CancellationCause cancellation_cause() const noexcept;
    bool              preserves_paused_children() const noexcept;
    CancellationCause seal_terminal_cause() noexcept;
    /// Makes `child` one of this run's children. A child of a run that is already terminal or cancelling is cancelled
    /// at once, which can write its state to the store; `held` is the coordination lock when the caller holds it.
    asio::awaitable<void> attach_child(std::shared_ptr<RunControl> child,
                                       std::shared_ptr<ReentrantOperationLock> held = {});
    asio::awaitable<std::shared_ptr<RunControl>> launch_child(
        std::string binding_name,
        json        input,
        std::string operation_id,
        std::string execution_key,
        std::optional<TaskGraphBudget> budget_override = std::nullopt,
        bool                           exact_budget    = false) const;
    asio::awaitable<void> validate_child_binding(std::string binding_name, std::string operation_id) const;

    ProgramEvent stage_event(ProgramEventKind kind, ProgramEventPayload payload);
    ProgramEvent stage_event(std::string_view operation_id,
                             ProgramEventKind kind,
                             ProgramEventPayload payload);
    [[nodiscard]] bool has_sink() const noexcept;
    void               deliver_event(const ProgramEvent& event);
    void               deliver_durable_events(std::span<const ProgramEvent> events);
    /// Publishes the run's terminal state (awaiting the transition store) and delivers its result. Never throws.
    asio::awaitable<void> complete_async(RunOutcome outcome);
    /// Deliver an internal failure when terminalization itself throws.
    void         fail_closed(std::exception_ptr error) noexcept;
    /**
     * Atomically append one JavaScript yielded-command journal entry while
     * the attempt remains Running.  A terminal result may complete an
     * existing pending coordinate, and a paused join may record its settled
     * members against its pending coordinate, and an await its start (#391);
     * the store rejects every other duplicate. The pending entries of one
     * coordinate are cumulative: each carries the settled members and await
     * starts of the entries before it.
     */
    /** #395: reserves the resources of the command the attempt resumes, on a
     *  run whose first publication could hold no reservation (a fork). */
    asio::awaitable<ProgramTransitionPublishResult> publish_command_reservation(
        RunBudget remaining_budget, RunBudget inflight_reservation);
    asio::awaitable<ProgramTransitionPublishResult> publish_javascript_command(
        std::uint64_t              command_ordinal,
        JavaScriptCommand          command,
        std::optional<std::string> effect_identity,
        std::optional<json>        terminal_result,
        std::optional<RunBudget>   remaining_budget     = std::nullopt,
        std::optional<RunBudget>   inflight_reservation = std::nullopt,
        std::optional<json>        settled_members      = std::nullopt,
        std::optional<json>        await_started_at     = std::nullopt,
        std::vector<ProgramJavaScriptCommandJournalEntry>* attempt_commands = nullptr);
    enum class DynamicCompileConsumption { Consumed, AlreadyReserved, Denied };
    /** Durably consumes or reuses one nonrenewable dynamic-compilation unit for this lineage operation. */
    asio::awaitable<DynamicCompileConsumption> consume_dynamic_compile(
        std::string lineage_operation_id,
        std::string proposal_hash,
        bool        allow_new_charge = true);
    std::atomic<std::uint64_t> dynamic_compile_ceiling{UINT64_MAX};
    void                       limit_dynamic_compiles(std::uint64_t remaining) noexcept {
        auto old = dynamic_compile_ceiling.load();
        while (old > remaining && !dynamic_compile_ceiling.compare_exchange_weak(old, remaining)) {}
    }
    ProgramEvent make_event(std::string_view operation_id,
                            ProgramEventKind kind,
                            ProgramEventPayload payload);
    ProgramEvent preview_event(std::uint64_t sequence,
                               std::string_view operation_id,
                               ProgramEventKind kind,
                               ProgramEventPayload payload) const;

    ProgramResult                         wait() const;
    asio::awaitable<ProgramResult>        wait_async() const;
    std::optional<ProgramResult>          try_result() const;
    std::vector<ProgramEvent>             events_after(std::uint64_t sequence) const;
    std::vector<ProgramEvent>             events_in_range(std::uint64_t after_sequence,
                                                          std::uint64_t through_sequence) const;
    std::optional<CoreCheckpointIdentity> latest_checkpoint() const;
    /// What the paused plan of this attempt recorded for the attempt that
    /// resumes it (#384, #386); its Interrupted record carries them.
    void                                  set_settled_branches(json branches);
    std::optional<json>                   settled_branches() const;
    std::optional<ExactProgramHandoff>    latest_handoff() const;
    asio::awaitable<std::optional<ExactProgramHandoff>> latest_handoff_async() const;
    void set_handoff_coordination_mutex(
        std::shared_ptr<ReentrantOperationLock> coordination_mutex,
        std::function<bool(const RunControl*)> admission);
    /// The synchronous form takes the process-wide coordination lock by blocking the thread; a coroutine awaits it
    /// (request_handoff_async), because the lock may be held across a suspension of another coroutine.
    std::uint64_t                         request_handoff();
    asio::awaitable<std::uint64_t>        request_handoff_async();
    HeldProgramHandoff                    wait_handoff(std::uint64_t request_id);
    asio::awaitable<HeldProgramHandoff>   wait_handoff_async(std::uint64_t request_id);
    bool                                  has_active_handoff_request() const noexcept;
    bool                                          has_held_handoff() const noexcept;
    asio::awaitable<void>                 reach_latest_handoff_if_requested();
    std::function<asio::awaitable<void>(std::uint64_t)> checkpoint_handler;
    asio::awaitable<void>                 hold_latest_handoff_if_requested(std::uint64_t ordinal);
    void                                  release_handoff(std::uint64_t request_id) noexcept;
    std::shared_ptr<graph::GraphSafePointRequest> graph_safe_point_request() const;
    std::uint64_t request_graph_migration();
    asio::awaitable<std::uint64_t> request_graph_migration_async();
    GraphMigrationCapsule wait_graph_migration(std::uint64_t request_id);
    /// As wait_graph_migration, without blocking a thread (#557).
    asio::awaitable<GraphMigrationCapsule> wait_graph_migration_async(std::uint64_t request_id);
    asio::awaitable<void> hold_graph_migration(
        const graph::GraphSafePoint& safe_point,
        RunBudget remaining_budget);
    bool has_active_graph_migration_request() const noexcept;
    bool graph_migration_matches(std::uint64_t request_id,
                                  std::string_view capsule_id) const noexcept;
    std::optional<ProgramExecutionLease> execution_lease() const;
    void set_execution_lease(ProgramExecutionLease lease);
    void clear_execution_lease(std::string_view lease_id) const noexcept;
    void release_graph_migration(std::uint64_t request_id) noexcept;
    asio::awaitable<void> release_graph_migration_async(std::uint64_t request_id);
    ProgramRunRecord                      snapshot() const;
    asio::awaitable<ProgramRunRecord>     snapshot_async() const;
    /// The record with the relation rows of the run attached (ProgramRunRecord::snapshot_children). The runtime's own
    /// reads use snapshot_async: they never read the rows of a parent that they do not need.
    asio::awaitable<ProgramRunRecord>     snapshot_with_children_async() const;
    void              cancel_children(CancellationCause cause, bool preserve_paused = false) noexcept;
    void              cancel_children_in_background(CancellationCause cause,
                                                    bool              preserve_paused = false) noexcept;
    bool              schedule_interrupted_cancellation(CancellationCause cause) noexcept;
    static asio::awaitable<void> record_scheduled_cancellation(std::shared_ptr<RunControl> self,
                                                               CancellationCause cause,
                                                               PendingCancellations::Claim claim);
    /// Adds the P_CANCELLATION_NOT_RECORDED notice, unless another path has ended the run since.
    void              report_unrecorded_cancellation(std::exception_ptr failure) noexcept;
    asio::awaitable<void> cancel_children_async(CancellationCause cause,
                                                std::shared_ptr<ReentrantOperationLock> held = {},
                                                bool preserve_paused = false);
    /// Ends this run's dispatched children whose rows are still open, through the descendant callback (#658), once the
    /// run's own end is decided. Each child that is not ended, and each store failure, is said on this run
    /// (P_CHILD_CANCEL_FAILED); a failure for one child leaves the others handled. The result: the children left to the
    /// unstarted-children ender (DescendantCancellation::LeftToEnder).
    asio::awaitable<std::vector<std::string>> cancel_open_descendants(CancellationCause cause,
                                                                      std::shared_ptr<ReentrantOperationLock> held);

    ProgramResult make_result(RunOutcome outcome) const;
    /// The result of `outcome` as the attempt `result_attempt` of this run would report it.
    ProgramResult make_result(RunOutcome outcome, std::uint64_t result_attempt) const;
    ProgramEvent  make_event(ProgramEventKind kind, ProgramEventPayload payload);
    ProgramEvent  preview_event(std::uint64_t sequence,
                                ProgramEventKind kind,
                                ProgramEventPayload payload) const;
    /// The event preview_event makes, as the attempt `event_attempt` of this run would stage it at `timestamp_ms`.
    ProgramEvent preview_event_at(std::uint64_t       sequence,
                                  std::uint64_t       event_attempt,
                                  std::int64_t        timestamp_ms,
                                  std::string_view    event_operation_id,
                                  ProgramEventKind    kind,
                                  ProgramEventPayload payload) const;
    void adopt_published_event(ProgramEvent event);
    void adopt_cancelled_terminal(CancellationCause cause, const ProgramResult& cancelled_result,
                                  const std::optional<ProgramEvent>& terminal_event);

private:
    mutable PureMutex                     mutex_;
    /// Guards notices; a broker adds one from the thread of its call (#543).
    mutable PureMutex                     notices_mutex_;
    mutable PureConditionVariable        cv_;
    std::optional<ProgramResult>           result_;
    std::vector<ProgramEvent>              events_;
    std::optional<CoreCheckpointIdentity>  latest_checkpoint_;
    std::optional<json>                    settled_branches_;
    std::shared_ptr<ProgramEventSink>      sink_;
    std::shared_ptr<WasmArtifactArena>     artifact_arena_;
    CompletionCallback                     completion_callback_;
    InterruptedPublishedCallback           interrupted_published_callback_;
    mutable std::vector<AsyncWaiter>       waiters_;
    std::vector<TerminalCleanup>           terminal_cleanups_;
    std::vector<TerminalCleanup>                  logical_cleanups_;
    std::shared_ptr<RunControl>                   successor_;
    bool                                          follow_successor_ = false;
    ChildLaunchCallback                     child_launch_callback_;
    ChildRecoveryCallback                         child_recovery_callback_;
    ChildGrantCallback                            child_grant_callback_;
    ChildRelationRecordedCallback                 child_relation_recorded_callback_;
    LiveRemainingProvider                         live_remaining_provider_;
    enum class LiveOpChargeResult : std::uint8_t { Charged, BlockedByPending, Exhausted };
    LiveOpChargeResult try_charge_live_operations_locked(std::uint64_t  count,
                                                         std::uint64_t& new_total) noexcept;
    void               wake_pending_ops_waiters(std::vector<AsyncWaiter> waiters) const noexcept;
    void               wake_pending_ops_waiters_now() const noexcept;

    mutable RunBudget                             children_held_;
    mutable bool                                  children_held_loaded_     = false;
    mutable bool                                  children_held_synced_     = false;
    mutable std::size_t                           children_held_refreshing_ = 0;
    mutable std::uint64_t                         children_held_epoch_      = 0;
    std::uint64_t                                 live_operations_          = 0;
    mutable std::uint64_t                         pending_child_operations_ = 0;
    mutable std::vector<AsyncWaiter>              pending_ops_waiters_;
    mutable SynthesisHeadsCache                   synthesis_heads_;
    ExistingChildReconnectCallback                existing_child_reconnect_callback_;
    DescendantCancelCallback                         descendant_cancel_callback_;
    /// The children that the cancellation of this executing run left to the ender of its own end, whatever its cause;
    /// complete_async hands them over only when the end it publishes is Cancelled.
    std::vector<std::string>                         left_to_ender_;
    ChildBindingValidationCallback           child_binding_validation_callback_;
    std::shared_ptr<HookRuntime>               hook_runtime_;
    ProgramCoreToolGrantResolver                core_tool_grant_resolver_;
    ProgramCoreToolGrantAwaitableResolver       core_tool_grant_awaitable_resolver_;
    ProgramCoreProviderCallResolver             core_provider_call_resolver_;
    bool                                        require_core_provider_call_broker_ = false;
    std::shared_ptr<ProgramMonetaryAccount>     monetary_account_;
    std::shared_ptr<EndRoomAccount>             end_room_;
    std::shared_ptr<UsageAccumulator>           journaled_usage_;
    std::atomic<bool>                          hook_runtime_enabled_{false};
    std::shared_ptr<TaskGraphFragmentStore>  task_graph_fragments_;
    TaskGraphExpansionPolicyResolver         task_graph_policy_resolver_;
    std::uint64_t                            next_sequence_ = 1;
    /// The highest sequence already durable prior to this control or handed to the sink: a sink receives each
    /// sequence once, strictly in stored order after publication.
    std::uint64_t                            delivered_through_ = 0;
    std::map<std::uint64_t, ProgramEvent>    durable_outbox_;
    bool                                     draining_sink_ = false;
    std::optional<std::thread::id>           sink_drain_thread_;
    mutable PureConditionVariable            sink_drain_cv_;
    std::atomic_bool                         taken_over_{false};
    std::atomic_bool                         end_refused_for_limit_{false};
    CancellationCause                        cancellation_cause_ = CancellationCause::None;
    bool                                     terminal_decided_ = false;
    bool                                     completion_claimed_ = false;
    bool                                     children_cancelled_ = false;
    bool                                     preserve_paused_children_ = false;
    bool                                     durable_terminal_published_ = false;
    std::atomic<bool>                        store_failure_aborted_{false};
    std::vector<std::weak_ptr<RunControl>> children_;
    std::vector<std::weak_ptr<RunControl>> awaited_paused_children_;
    std::atomic<ReconciledAmbiguityOverride> reconciled_ambiguity_{ReconciledAmbiguityOverride::None};
    mutable PureConditionVariable             handoff_cv_;
    std::shared_ptr<ReentrantOperationLock>   handoff_coordination_mutex_;
    std::shared_ptr<PendingCancellations>     pending_cancellations_;
    std::function<bool(const RunControl*)>    executing_attempt_check_;
    UnstartedChildrenEnder                    unstarted_children_ender_;
    std::optional<std::string>                expected_terminal_head_;
    std::exception_ptr                        stored_head_end_refusal_;
    std::function<bool(const RunControl*)>    handoff_admission_;
    std::uint64_t                            next_handoff_request_id_ = 1;
    std::uint64_t                            handoff_request_id_ = 0;
    std::optional<ExactProgramHandoff>       held_handoff_;
    std::weak_ptr<async::HostTimer>        handoff_release_waiter_;
    mutable std::vector<AsyncWaiter>         handoff_waiters_;
    mutable PureConditionVariable             graph_migration_cv_;
    mutable std::vector<AsyncWaiter>         graph_migration_waiters_;
    std::shared_ptr<graph::GraphSafePointRequest> graph_safe_point_request_;
    std::uint64_t                            next_graph_migration_request_id_ = 1;
    std::uint64_t                            graph_migration_request_id_ = 0;
    std::uint64_t                            finished_graph_migration_request_id_ = 0;
    std::optional<GraphMigrationCapsule>      held_graph_migration_;
    mutable std::optional<ProgramExecutionLease> execution_lease_;
    std::string                              graph_migration_error_;
    std::weak_ptr<async::HostTimer>         graph_migration_release_waiter_;
    std::shared_ptr<graph::CheckpointStore> fenced_checkpoints_;
    std::atomic<std::uint64_t>              refusal_claimed_fence_{0};
    mutable std::size_t                     active_attempt_ops_ = 0;
    mutable std::vector<AsyncWaiter>        attempt_ops_waiters_;
    SelfTakeoverCallback                    self_takeover_callback_;
    std::atomic<bool>                       dispatched_{false};
    std::atomic<bool>                       fresh_initial_no_commands_{false};
    std::atomic<bool>                       fresh_in_process_{false};
    std::atomic<bool>                       generated_run_id_{false};
    std::atomic<std::uint32_t>              external_handle_count_{0};
    std::unordered_set<std::string>         claimed_fresh_core_threads_;
    std::atomic<bool>                       publishing_interrupted_or_terminal_{false};
    std::optional<ProgramChildRecord>       known_child_relation_record_;
    mutable std::atomic<bool>               terminal_completion_attached_published_{false};

    /// Wakes the blocked thread and takes the coroutines that wait for a graph migration state change; the caller
    /// passes them to wake_async_waiters after it unlocks mutex_.
    void notify_graph_migration_locked(std::vector<AsyncWaiter>& async_waiters);
    /// Cancels the timer of each waiter whose wait is still pending, on the strand that wait made. Touches no executor
    /// for a waiter whose wait has ended, nor for an empty list.
    void wake_async_waiters(std::vector<AsyncWaiter> waiters) const;
    /// Suspends the calling coroutine until a waker cancels the timer that `enlist` registered. `waiting` and `enlist`
    /// run with mutex_ held: `waiting` says whether there is still something to wait for, and `enlist` registers the
    /// timer where the waker finds it. When there is nothing to wait for, it returns at once and touches no executor;
    /// otherwise the wait runs on a strand of the scheduler's waiter executor made for it, where the timer is created,
    /// registered, waited on and destroyed. Throws P_EXECUTOR_DESTROYED when it has to wait and the scheduler is closed.
    /// `parked`, when given, runs once the timer is enlisted and the control's lock is released, before the wait.
    asio::awaitable<void> park_until_woken(std::function<bool()> waiting,
                                           std::function<void(std::shared_ptr<async::HostTimer>)> enlist,
                                           std::function<void()> parked = {}) const;
    void abort_handoff() noexcept;
    void abort_graph_migration() noexcept;
    asio::awaitable<void> abort_graph_migration_async();
    void renew_graph_safe_point_request_locked();
    /// What request_handoff and request_graph_migration do once the coordination lock is held.
    std::uint64_t arm_handoff(const std::function<bool(const RunControl*)>& admission);
    std::uint64_t arm_graph_migration(const std::function<bool(const RunControl*)>& admission);
};

inline bool child_aborted_on_store_failure(std::shared_ptr<RunControl> child) noexcept {
    while (child) {
        auto next = child->following_successor();
        if (!next) break;
        child = std::move(next);
    }
    return child && child->aborted_for_store_failure();
}

struct AttemptOpGuard {
    std::shared_ptr<RunControl> control;
    bool                        active = false;

    explicit AttemptOpGuard(std::shared_ptr<RunControl> c) noexcept
        : control(std::move(c)), active(static_cast<bool>(control)) {
        if (active) {
            control->begin_attempt_op();
        }
    }
    AttemptOpGuard(const AttemptOpGuard&) = delete;
    AttemptOpGuard& operator=(const AttemptOpGuard&) = delete;
    AttemptOpGuard(AttemptOpGuard&& other) noexcept
        : control(std::move(other.control)), active(other.active) {
        other.active = false;
    }
    AttemptOpGuard& operator=(AttemptOpGuard&&) = delete;
    ~AttemptOpGuard() {
        release();
    }
    void release() noexcept {
        if (active && control) {
            control->end_attempt_op();
            active = false;
        }
    }
};
struct CommandBudgetReservation {
    RunBudget remaining;
    RunBudget reservation;
};

/// The command reserves the wall time, tokens, money and Core steps of `available` except what `withheld` keeps out of
/// it: the budget the parent's children hold or will be granted inside the command (wall time is a clock and is always
/// reserved whole). The withheld part stays in `remaining`, so the parent cannot spend it while the command runs and
/// the reservation settles above what its children hold.
CommandBudgetReservation reserve_command_resources(RunBudget available,
                                                   const RunBudget& withheld) noexcept;

/// The remaining budget that the journal of a JavaScript run holds beneath the reservation of a command, or nothing when
/// the journal holds no reservation (a Program without a JavaScript `main()` never reserves one).
///
/// The grant of an attempt that starts with a reservation held, as the attempt of a resume or of a recovery does,
/// includes that reservation. A run that ends before the command has settled it has no usage to settle it with: it must
/// not publish the grant as its remaining budget, which would return the reservation unmeasured, and the transition
/// validator refuses that. It ends with this remainder instead, and the reservation is not returned.
///
/// Awaits the transition store, and throws what the store throws.
asio::awaitable<std::optional<RunBudget>> held_command_remainder(const RunControl& control);

/// The effect identity of JavaScript command `command_ordinal` of a bundle, as
/// the command journal records it.
std::string javascript_command_effect_identity(std::string_view         bundle_id,
                                               std::uint64_t            command_ordinal,
                                               const JavaScriptCommand& command);

// A compare-and-publish of a run's record loses when another publication of the same run was written between the read of
// the head and the write: a child that is attached, dispatched or joined, or the command record of another member of a
// join. Each lost compare is such a publication, so a retry reads a newer head, and a run with several children in
// flight loses more than a few in a row (#614). The bound only stops a store that never accepts.
inline constexpr int kRunPublicationAttempts = 64;

/// Test seam: when set, called on the thread that launches each member of a
/// JavaScript join, right before the launch, with the member's index and
/// whether it replays a recorded result. A test may hold a launch to force the
/// order in which members settle. Null outside tests.
using JoinMemberLaunchObserver = void (*)(std::size_t member_index, bool replayed);
void set_join_member_launch_observer_for_testing(JoinMemberLaunchObserver observer) noexcept;

/// Test seam: when set, called with the run id and attempt once an attempt's
/// coroutine has ended, its terminal publication included, so a test can wait
/// for an attempt to stop instead of waiting for time to pass. Null outside
/// tests.
using AttemptFinishedObserver = void (*)(std::string_view run_id, std::uint64_t attempt);
void set_attempt_finished_observer_for_testing(AttemptFinishedObserver observer) noexcept;
void notify_attempt_finished(std::string_view run_id, std::uint64_t attempt) noexcept;

/// Test seam: when set, called with the run id once a graph migration request is registered on a control (the
/// request that holds the run at its next safe point), outside the control's locks, so a test can let the run go on
/// only after the request exists. Null outside tests.
using GraphMigrationRequestedObserver = void (*)(std::string_view run_id);
void set_graph_migration_requested_observer_for_testing(GraphMigrationRequestedObserver observer) noexcept;
void notify_graph_migration_requested(std::string_view run_id) noexcept;

/// Test seam: when set, called when the single-flight refusal winner parks in
/// `drain_attempt_ops_async` while other attempt operations are still active,
/// with the run id, attempt, active operation count, and own operation tokens.
/// Null outside tests.
/// @note The observer runs once the wait is registered and the control's lock
///       (`mutex_`) is released, so it may take other locks.
using RefusalDrainParkedObserver = void (*)(std::string_view run_id,
                                            std::uint64_t    attempt,
                                            std::size_t      active_ops,
                                            std::size_t      own_op_tokens);
void set_refusal_drain_parked_observer_for_testing(RefusalDrainParkedObserver observer) noexcept;
void notify_refusal_drain_parked(std::string_view run_id,
                                 std::uint64_t    attempt,
                                 std::size_t      active_ops,
                                 std::size_t      own_op_tokens) noexcept;

/// Test seam: when set, called when a refusal handler enters `self_takeover`,
/// with the run id, attempt, attempt fence, and whether the runtime's
/// process-wide transition lock is currently held. Returns false only when a
/// test aborts `self_takeover` before acquiring `transition_mutex` to prevent a
/// deadlock under a simulated lock-held bug. Null outside tests.
using SelfTakeoverEnteredObserver = bool (*)(std::string_view run_id,
                                             std::uint64_t    attempt,
                                             std::uint64_t    fence,
                                             bool             transition_mutex_locked);
void set_self_takeover_entered_observer_for_testing(SelfTakeoverEnteredObserver observer) noexcept;
bool notify_self_takeover_entered(std::string_view run_id,
                                  std::uint64_t    attempt,
                                  std::uint64_t    fence,
                                  bool             transition_mutex_locked) noexcept;

/// Test seam: when set, called when a coroutine parks in `RunControl::wait_async`
/// on an unfinished control, with the run id, attempt, and whether the runtime's
/// process-wide transition lock is held. Null outside tests.
/// @note The observer runs once the wait is registered and the control's lock
///       (`mutex_`) is released, so it may take other locks.
using ControlWaitParkedObserver = void (*)(std::string_view run_id,
                                           std::uint64_t    attempt,
                                           bool             transition_mutex_locked);
void set_control_wait_parked_observer_for_testing(ControlWaitParkedObserver observer) noexcept;
void notify_control_wait_parked(std::string_view run_id,
                                std::uint64_t    attempt,
                                bool             transition_mutex_locked) noexcept;

/// Test seam: when set, called with the run id and the cause once a
/// cancellation has stopped an executing run, after its cause is set, so a test
/// that holds one of the run's publications can let it go on knowing that it
/// sees the cancellation. Null outside tests.
using CancellationObserver = void (*)(std::string_view run_id, CancellationCause cause);
void set_cancellation_observer_for_testing(CancellationObserver observer) noexcept;
void notify_cancellation(std::string_view run_id, CancellationCause cause) noexcept;

/// Test seam: when set, called once `wake_paused_parent_handling_failure` has
/// finished, after `record_parent_continuation_failure`, with the failure code
/// (empty when the continuation published or found nothing to do), so a test
/// can wait for an automatic parent continuation to end instead of waiting for
/// time to pass. Null outside tests.
using ParentContinuationObserver = void (*)(std::string_view owner_scope,
                                            std::string_view parent_run_id,
                                            std::string_view failure_code);
void set_parent_continuation_observer_for_testing(ParentContinuationObserver observer) noexcept;
void notify_parent_continuation(std::string_view owner_scope,
                                std::string_view parent_run_id,
                                std::string_view failure_code) noexcept;

/// Test seam: when set, called on every return of `wake_paused_parent` with
/// the parent run id, the reason it took that return, and (for `ChildNotFinal`)
/// the child run id. Null outside tests.
enum class WakePausedParentReason {
    NotInterrupted,
    NoCheckpoint,
    NotPausedOnChildren,
    ChildNotFinal,
    ContinuationInFlight,
    TakenByAnotherCaller,
    Continued,
    Failed,
};
using WakePausedParentObserver = void (*)(std::string_view       parent_run_id,
                                          WakePausedParentReason reason,
                                          std::string_view       child_run_id);
void set_wake_paused_parent_observer_for_testing(WakePausedParentObserver observer) noexcept;
void notify_wake_paused_parent(std::string_view       parent_run_id,
                               WakePausedParentReason reason,
                               std::string_view       child_run_id = {}) noexcept;

asio::awaitable<void> execute_run_attempt(
    std::shared_ptr<RunControl> control,
    json                        input,
    std::optional<std::string>  checkpoint_id,
    std::optional<json>         javascript_core_resume_value = std::nullopt);

}  // namespace neograph::program::detail

/**
 * @file transition_validator.h
 * @brief Internal. The Program transition state machine, written once for every
 *        ProgramTransitionStore backend.
 *
 * A publication is accepted when every check below passes against the state the
 * backend has stored. The checks are pure: they read the stored state through
 * TransitionReads and decide, and they never write. Each backend keeps its own
 * locking, transaction and writes:
 *
 *   1. prepare_transition()   checks that need no stored state, and serializes;
 *   2. the backend takes its lock or opens its transaction and loads the run
 *      head and the execution lease, because it needs both again to write;
 *   3. validate_transition()  decides Proceed, AlreadyPresent or Conflict;
 *   4. on Proceed the backend writes the publication in the same transaction.
 *
 * TransitionReads is the read set of the state machine. Every read a check makes
 * is a method of it, named by what it is for, so a read that a database must lock
 * (Lock::Update) is a different call from one that need not be. Header only: the
 * SQLite and PostgreSQL stores are separate libraries from neograph_program.
 */
#pragma once

#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/replacement.h>
#include <neograph/program/transition_store.h>

#include "canonical_json.h"
#include "node_retry_budget.h"
#include "vouched_text.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace neograph::program::detail::transition {

// ---------------------------------------------------------------------------
// Predicates over values. None of them reads stored state.
// ---------------------------------------------------------------------------

inline bool is_final(ContinuationState state) noexcept {
    return state != ContinuationState::Running && state != ContinuationState::Interrupted &&
           state != ContinuationState::AmbiguousEffect;
}

/** The relation state a child's terminal result puts its row in; a paused child stays Dispatched. */
inline ProgramChildState relation_state_for_result(ProgramTerminalStatus status) noexcept {
    switch (status) {
        case ProgramTerminalStatus::Completed:
            return ProgramChildState::Completed;
        case ProgramTerminalStatus::Cancelled:
            return ProgramChildState::Cancelled;
        case ProgramTerminalStatus::Interrupted:
        case ProgramTerminalStatus::AmbiguousEffect:
            return ProgramChildState::Dispatched;
        default:
            return ProgramChildState::Failed;
    }
}

inline bool same_child_metadata(const ProgramChildRecord& lhs, const ProgramChildRecord& rhs) {
    return lhs.child_run_id == rhs.child_run_id && lhs.link_id == rhs.link_id &&
           lhs.link_receipt == rhs.link_receipt && lhs.invocation == rhs.invocation;
}

inline bool valid_child_state_transition(ProgramChildState previous, ProgramChildState next) noexcept {
    if (previous == next) return true;
    if (previous == ProgramChildState::Publishing &&
        (next == ProgramChildState::Dispatched || next == ProgramChildState::Completed ||
         next == ProgramChildState::Cancelled || next == ProgramChildState::Failed))
        return true;
    if (previous == ProgramChildState::Dispatched &&
        (next == ProgramChildState::Completed || next == ProgramChildState::Cancelled ||
         next == ProgramChildState::Failed))
        return true;
    return false;
}

inline bool same_fork(const ProgramRunRecord& old_run, const ProgramRunRecord& new_run) {
    const auto old_receipt = old_run.fork_receipt();
    const auto new_receipt = new_run.fork_receipt();
    return old_receipt.has_value() == new_receipt.has_value() &&
           (!old_receipt || old_receipt->id() == new_receipt->id());
}

inline bool has_blocking_hook_obligation(const std::vector<HookOutboxEntry>& entries) noexcept {
    return std::any_of(entries.begin(), entries.end(), [](const auto& entry) {
        const auto state = entry.data().state;
        const bool pending = state != HookExecutionState::Succeeded &&
            state != HookExecutionState::Cancelled;
        return pending && entry.data().invocation.data().delivery == HookDelivery::BlockingMandatory;
    });
}

inline bool valid_effect_outbox_binding(const ProgramRunRecord& run,
                                        const std::vector<ProgramEffectOutboxEntry>& effects) {
    if (effects.empty()) return true;
    const auto pending = run.pending_effect();
    return pending && (pending->state() == ProgramPendingState::Awaiting ||
                       (pending->state() == ProgramPendingState::Ambiguous &&
                        run.continuation().state == ContinuationState::AmbiguousEffect)) &&
           effects.size() == 1 &&
           effects.front().effect() == *pending;
}

inline bool same_command_coordinate(const ProgramJavaScriptCommandJournalEntry& lhs,
                                    const ProgramJavaScriptCommandJournalEntry& rhs) {
    return lhs.bundle_id() == rhs.bundle_id() &&
           lhs.command_ordinal() == rhs.command_ordinal() &&
           lhs.coordinate_id() == rhs.coordinate_id() &&
           detail::canonical_json_bytes(lhs.command().to_json()) ==
               detail::canonical_json_bytes(rhs.command().to_json()) &&
           lhs.effect_identity() == rhs.effect_identity();
}

inline bool valid_command_history_append(
    const ProgramRunRecord&                                  run,
    const std::vector<ProgramJavaScriptCommandJournalEntry>& old_commands,
    const std::vector<ProgramJavaScriptCommandJournalEntry>& new_commands) {
    if (new_commands.empty()) return true;

    auto prior = old_commands;
    std::uint64_t expected_sequence = 0;
    std::uint64_t highest_ordinal = 0;
    for (const auto& existing : prior) {
        if (existing.bundle_id() != run.bundle_id() || existing.sequence() != expected_sequence + 1)
            return false;
        ++expected_sequence;
        highest_ordinal = std::max(highest_ordinal, existing.command_ordinal());
    }
    for (const auto& entry : new_commands) {
        if (entry.bundle_id() != run.bundle_id() ||
            entry.sequence() != expected_sequence + 1) {
            return false;
        }
        ++expected_sequence;

        const auto found = std::find_if(
            prior.rbegin(), prior.rend(), [&](const auto& previous) {
                return previous.command_ordinal() == entry.command_ordinal();
            });
        if (found == prior.rend()) {
            if (entry.command_ordinal() != highest_ordinal + 1 || !entry.pending() ||
                entry.settled_members() || entry.await_started_at() ||
                (!prior.empty() && prior.back().pending()))
                return false;
            highest_ordinal = entry.command_ordinal();
            prior.push_back(entry);
            continue;
        }

        // A command coordinate can only move once, from a durable pending
        // head to one authoritative terminal result. Before that, a paused
        // join may record its settled members, and an await its start (#391),
        // as further pending entries of the same coordinate. Conflicting
        // command payloads or a second
        // completion are rejected fail-closed.
        if (!found->pending() || !same_command_coordinate(*found, entry) ||
            (!entry.completed() && !entry.settled_members() && !entry.await_started_at())) {
            return false;
        }
        prior.push_back(entry);
    }
    return true;
}

// Command-log append invariants and tail validation:
// - Store write paths: InMemoryProgramTransitionStore::compare_publish_impl
//   (src/program/memory_transition_store.cpp) writes Stored::commands;
//   SQLiteProgramTransitionStore::compare_publish_impl and migrate_legacy_schema
//   (src/program/sqlite_transition_store.cpp) call append_javascript_commands (the sole
//   INSERT INTO program_transition_javascript_command_log_v2; normalize_legacy_snapshot
//   validates publication.commands with valid_command_history_append before
//   migrate_legacy_schema appends them); and
//   PostgreSQLProgramTransitionStore::compare_publish_impl
//   (src/program/postgres_transition_store.cpp) calls append_javascript_commands (the sole
//   INSERT INTO neograph_program_transition_javascript_command_log_v2). WebAssembly
//   JsTransitionStore::compare_publish and compare_publish_execution (wasm/js_stores.cpp)
//   run prepare_transition and forward to the host store (wasm/stores.mjs and
//   wasm/memory_stores.cpp delegate to InMemoryProgramTransitionStore), and
//   HostPumpedTransitionStore (tests/fixtures/host_pumped_stores.h) delegates to its inner
//   ProgramTransitionStore. Every store write is gated by validate_transition (or
//   normalize_legacy_snapshot's valid_command_history_append check), which runs
//   valid_initial_publication (calling valid_command_history_append) when !current and
//   valid_increment when current.
// - Callers building ProgramTransitionPublication::commands:
//   RunControl::publish_javascript_command (src/program/runtime.cpp, called from
//   execute_run_attempt in src/program/run_attempt.cpp), ProgramRuntime::resume_core, and
//   ProgramRuntime::reconcile_core (src/program/runtime.cpp) append one entry through
//   compare_publish / compare_publish_execution (valid_increment). ProgramRuntime::fork_core
//   (src/program/runtime.cpp) copies the source log rebound to target_bundle_id onto a new
//   run_id (expected_journal_head empty, checked by valid_initial_publication and full-log
//   valid_command_history_append). ProgramRuntime::replace_core, migrate_graph_core,
//   RunControl::hold_graph_migration, and ProgramRuntime::reconnect_core
//   (src/program/runtime.cpp) leave publication.commands empty.
// - Bundle immutability for a run_id: prepare_transition (via
//   ProgramTransitionPublication::serialize_canonical in src/program/transition_store.cpp)
//   requires run_record.bundle_id() == journal_record.bundle_id, and every journal step in
//   valid_command_reservation_transition (is_valid_program_journal_transition,
//   is_valid_program_journal_reservation_settlement, and
//   is_valid_program_journal_reservation_release in src/program/journal.cpp, and
//   is_valid_program_graph_safe_point_transition in src/program/graph_migration.cpp) requires
//   next_journal.bundle_id == previous_journal.bundle_id. Replacement
//   (is_valid_program_replacement_transition in src/program/replacement.cpp), graph migration
//   (is_valid_program_graph_migration_transition in src/program/graph_migration.cpp), and
//   fork (fork_binds_predecessor in src/program/transition_validator.h) require
//   target.run_id() != source.run_id() and are admitted only on initial publication, while
//   legacy lineage adoption (lineage_binds in src/program/transition_validator.h) is an
//   increment on the same run_id and keeps bundle_id() unchanged.
// - Because every stored entry passed this check when appended, ordinals in sequence order
//   never decrease and no coordinate older than the last entry's ordinal is pending. Moreover,
//   each of the (command_ordinal - 1) completed earlier ordinals occupies at least 2 entries
//   (initial pending plus completion) and any non-initial entry for the current ordinal
//   (completed, settled_members, or await_started_at) has at least 1 prior entry of the same
//   ordinal, so sequence - command_ordinal >= command_ordinal - (requires_prior_same_ordinal ? 0 : 1).
//   The publish path now parses only the last stored entry (via TransitionReads::latest_command);
//   a stored log that is corrupt in earlier entries is still detected when the whole log is
//   read (load_javascript_commands, recovery/replay via load_javascript_commands, and
//   TransitionReads::command_log).
inline bool valid_command_history_append_after(
    const ProgramRunRecord&                                     run,
    const std::optional<ProgramJavaScriptCommandJournalEntry>& last_command,
    const std::vector<ProgramJavaScriptCommandJournalEntry>&    new_commands) {
    if (new_commands.empty()) return true;
    if (last_command) {
        const bool requires_prior_same_ordinal =
            !last_command->pending() || last_command->settled_members() ||
            last_command->await_started_at();
        if (last_command->bundle_id() != run.bundle_id() ||
            last_command->command_ordinal() > last_command->sequence() ||
            last_command->sequence() - last_command->command_ordinal() <
                last_command->command_ordinal() - (requires_prior_same_ordinal ? 0U : 1U) ||
            (last_command->command_ordinal() == 1 && !requires_prior_same_ordinal &&
             last_command->sequence() != 1)) {
            return false;
        }
    }

    auto          current_last      = last_command;
    std::uint64_t expected_sequence = current_last ? current_last->sequence() : 0;
    std::uint64_t highest_ordinal   = current_last ? current_last->command_ordinal() : 0;
    for (const auto& entry : new_commands) {
        if (entry.bundle_id() != run.bundle_id() ||
            expected_sequence == std::numeric_limits<std::uint64_t>::max() ||
            entry.sequence() != expected_sequence + 1) {
            return false;
        }
        ++expected_sequence;

        if (!current_last || entry.command_ordinal() != current_last->command_ordinal()) {
            if (entry.command_ordinal() != highest_ordinal + 1 || !entry.pending() ||
                entry.settled_members() || entry.await_started_at() ||
                (current_last && current_last->pending())) {
                return false;
            }
            highest_ordinal = entry.command_ordinal();
            current_last    = entry;
            continue;
        }

        if (!current_last->pending() || !same_command_coordinate(*current_last, entry) ||
            (!entry.completed() && !entry.settled_members() && !entry.await_started_at())) {
            return false;
        }
        current_last = entry;
    }
    return true;
}

inline bool budget_is_empty(const RunBudget& budget) noexcept {
    return budget == RunBudget{};
}

inline bool budget_increased(const RunBudget& next, const RunBudget& previous) noexcept {
    return next.wall_time_ms > previous.wall_time_ms || next.model_tokens > previous.model_tokens ||
           next.monetary_microunits > previous.monetary_microunits ||
           next.max_concurrency > previous.max_concurrency ||
           next.max_program_operations > previous.max_program_operations ||
           next.max_core_steps > previous.max_core_steps ||
           next.max_dynamic_compiles > previous.max_dynamic_compiles ||
           next.max_child_depth > previous.max_child_depth ||
           next.max_total_children > previous.max_total_children ||
           !detail::node_retries_within(next.max_node_retries, previous.max_node_retries);
}

inline bool fork_resume_binds_source_target(const ForkCompatibilityReceipt& receipt,
                                            const ProgramRunRecord&         target,
                                            const ProgramRunRecord&         source) noexcept {
    if (receipt.storage_schema_version() < ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION) {
        return true;
    }
    try {
        if (const auto source_pending = source.pending_input()) {
            const auto target_pending = target.pending_input();
            const auto result = target_pending ? target_pending->consumed_result() : std::nullopt;
            if (!target_pending || !result || target.pending_effect() ||
                !receipt.matches_initial_resume(target_pending->call_id(), *result)) {
                return false;
            }
            const auto applied =
                source_pending->submit(target_pending->call_id(), *result,
                                       static_cast<std::uint64_t>(target.created_at_ms()));
            return applied.disposition == ProgramPendingDisposition::Applied &&
                   applied.value == *target_pending;
        }
        if (const auto source_pending = source.pending_effect()) {
            const auto target_pending = target.pending_effect();
            const auto result = target_pending ? target_pending->reconciled_result() : std::nullopt;
            if (!target_pending || !result || target.pending_input() ||
                !receipt.matches_initial_resume(target_pending->call_id(), *result)) {
                return false;
            }
            const auto applied =
                source_pending->submit(target_pending->call_id(), target_pending->effect_id(),
                                       *result, static_cast<std::uint64_t>(target.created_at_ms()));
            return applied.disposition == ProgramPendingDisposition::Applied &&
                   applied.value == *target_pending;
        }
        return !target.pending_input() && !target.pending_effect() &&
               receipt.initial_resume_binding() &&
               !receipt.initial_resume_binding()->target_pending_id;
    } catch (const std::exception&) {
        return false;
    }
}

inline bool fork_binds_predecessor(const ProgramRunRecord&     target,
                                   const ProgramRunGeneration& predecessor,
                                   const ProgramRunLineage&    lineage,
                                   const ProgramRunRecord&     source) noexcept {
    const auto receipt = target.fork_receipt();
    if (!receipt) return false;
    const auto checkpoint = source.exact_checkpoint();
    return checkpoint && target.run_id() != source.run_id() && source.child_depth() == 0 &&
           target.created_at_ms() >= source.updated_at_ms() &&
           source.invocation().parent_run_id.empty() &&
           source.continuation().state == ContinuationState::Interrupted &&
           lineage.committed_descendant_budget() == RunBudget{} && receipt->compatible() &&
           receipt->owner_scope() == target.owner_scope() &&
           receipt->source_run_id() == predecessor.run_id() &&
           receipt->source_program_version_id() == predecessor.program_version_id() &&
           receipt->source_checkpoint_id() == checkpoint->checkpoint_id &&
           receipt->target_program_version_id() == target.program_version_id() &&
           fork_resume_binds_source_target(*receipt, target, source) &&
           source.id() == lineage.active_run_record_id() &&
           source.journal_head() == lineage.active_journal_head();
}

// `concurrency_is_a_limit` is a fork's allocation (#414): its max_concurrency
// is its own limit, up to the source's, and the source keeps its own. A
// recorded replay hands the whole remainder over, concurrency included.
inline bool fork_allocation_fits(const ProgramRunLineage& previous,
                                 const ProgramRunLineage& debited,
                                 const RunBudget&         target,
                                 bool                     concurrency_is_a_limit = false) noexcept {
    const auto fits = [](auto before, auto after, auto allocated) {
        return after <= before && allocated == before - after;
    };
    const auto concurrency_fits = [&] {
        const auto before = previous.remaining_budget().max_concurrency;
        const auto after  = debited.remaining_budget().max_concurrency;
        return concurrency_is_a_limit ? after == before && target.max_concurrency <= before
                                      : fits(before, after, target.max_concurrency);
    };
    return debited.active_generation() == previous.active_generation() &&
           debited.active_generation_id() == previous.active_generation_id() &&
           debited.active_run_record_id() == previous.active_run_record_id() &&
           debited.active_journal_head() == previous.active_journal_head() &&
           debited.inflight_reservation() == previous.inflight_reservation() &&
           debited.committed_descendant_budget() == previous.committed_descendant_budget() &&
           fits(previous.remaining_budget().wall_time_ms,
                debited.remaining_budget().wall_time_ms, target.wall_time_ms) &&
           fits(previous.remaining_budget().model_tokens,
                debited.remaining_budget().model_tokens, target.model_tokens) &&
           fits(previous.remaining_budget().monetary_microunits,
                debited.remaining_budget().monetary_microunits, target.monetary_microunits) &&
           concurrency_fits() &&
           fits(previous.remaining_budget().max_program_operations,
                debited.remaining_budget().max_program_operations,
                target.max_program_operations) &&
           fits(previous.remaining_budget().max_core_steps,
                debited.remaining_budget().max_core_steps, target.max_core_steps) &&
           fits(previous.remaining_budget().max_dynamic_compiles,
                debited.remaining_budget().max_dynamic_compiles,
                target.max_dynamic_compiles) &&
           fits(previous.remaining_budget().max_child_depth,
                debited.remaining_budget().max_child_depth, target.max_child_depth) &&
           fits(previous.remaining_budget().max_total_children,
                debited.remaining_budget().max_total_children, target.max_total_children) &&
           // A child's retry ceiling is its own; the parent's is never debited.
           debited.remaining_budget().max_node_retries ==
               previous.remaining_budget().max_node_retries;
}

inline std::optional<ProgramUsage> command_terminal_usage(
    const ProgramJavaScriptCommandJournalEntry& entry) {
    const auto terminal_result = entry.terminal_result();
    if (!entry.completed() || !terminal_result || !terminal_result->contains("usage") ||
        !terminal_result->at("usage").is_object()) {
        return std::nullopt;
    }
    const auto& usage = terminal_result->at("usage");
    const auto  read  = [&](std::string_view key) -> std::optional<std::uint64_t> {
        const std::string owned(key);
        if (!usage.contains(owned) || !usage.at(owned).is_number_unsigned()) return std::nullopt;
        return usage.at(owned).get<std::uint64_t>();
    };
    const auto wall       = read("wall_time_ms");
    const auto model      = read("model_tokens");
    const auto money      = read("monetary_microunits");
    const auto operations = read("program_operations");
    const auto steps      = read("core_steps");
    const auto peak       = read("peak_concurrency");
    if (!wall || !model || !money || !operations || !steps || !peak ||
        *peak > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    // Program operations are charged before the resource reservation is staged.
    return ProgramUsage{*wall, *model, *money, 0, *steps, static_cast<std::uint32_t>(*peak)};
}

inline bool checkpoint_event_matches(const std::vector<ProgramEvent>&             events,
                                     const std::optional<CoreCheckpointIdentity>& checkpoint) {
    if (!checkpoint) return false;
    return std::any_of(events.begin(), events.end(), [&](const auto& event) {
        return event.kind == ProgramEventKind::CheckpointPublished &&
               std::get<ProgramCheckpointEvent>(event.payload).checkpoint == *checkpoint;
    });
}

/// Whether `command` (the command at `ordinal`) is a Core call, or holds one, whose Core thread is the one of
/// `checkpoint`.
inline bool command_holds_core_call_at(std::string_view run_id, const JavaScriptCommand& command,
                                       std::uint64_t ordinal, const CoreCheckpointIdentity& checkpoint) {
    const auto thread_for = [&](std::string_view operation_id) {
        std::string identity(run_id);
        identity.push_back('\0');
        identity.append(operation_id);
        identity.push_back('\0');
        identity.append(checkpoint.core_generation_id);
        return detail::sha256_identity("program-core-thread/v1", identity);
    };
    std::function<bool(const JavaScriptCommand&, std::string, std::size_t)> matches;
    matches = [&](const JavaScriptCommand& node, std::string operation_id, std::size_t depth) {
        if (depth > 32) return false;
        if (node.kind() == JavaScriptCommandKind::CallCore) {
            const auto arguments = node.arguments();
            return arguments.contains("name") && arguments.at("name").is_string() &&
                   arguments.at("name").get<std::string>() == checkpoint.core_name &&
                   thread_for(operation_id) == checkpoint.core_thread_id;
        }
        const auto arguments = node.arguments();
        if (node.kind() == JavaScriptCommandKind::Await) {
            return matches(JavaScriptCommand::from_json(arguments.at("command")),
                           operation_id + "/await", depth + 1);
        }
        if (node.kind() == JavaScriptCommandKind::Join) {
            const auto& members = arguments.at("members");
            for (std::size_t index = 0; index < members.size(); ++index)
                if (matches(JavaScriptCommand::from_json(members.at(index)),
                            operation_id + "/member/" + std::to_string(index), depth + 1))
                    return true;
        }
        return false;
    };
    return matches(command, "root.javascript." + std::to_string(ordinal), 0);
}

inline bool javascript_call_core_checkpoint_matches(std::string_view                            run_id,
                                                    const ProgramJavaScriptCommandJournalEntry& pending,
                                                    const CoreCheckpointIdentity& checkpoint) {
    return command_holds_core_call_at(run_id, pending.command(), pending.command_ordinal(), checkpoint);
}

inline bool javascript_call_core_checkpoint_matches(const ProgramRunRecord&                     run,
                                                    const ProgramJavaScriptCommandJournalEntry& pending,
                                                    const CoreCheckpointIdentity& checkpoint) {
    return javascript_call_core_checkpoint_matches(run.run_id(), pending, checkpoint);
}

/**
 * The one rule for whether an Interrupted outcome releases the resources that the run's pending
 * JavaScript command reserved (#658). The attempt, the terminal publisher and the transition
 * validator all ask it, each with the same facts about the same checkpoint value, the one that the
 * Interrupted record carries as `exact_checkpoint`:
 *   - `checkpoint` is that checkpoint, `previous_checkpoint` the one of the journal head it follows;
 *   - `checkpoint_event_published`: a CheckpointPublished event for `checkpoint` is part of the outcome;
 *   - `command_holds_core_call_here`: whether the pending command is a Core call (or holds one) whose
 *     Core thread is the checkpoint's; empty when no JavaScript command is pending.
 * The run released its reservation only if it stopped in a Core call at a checkpoint that this outcome
 * wrote. A command that waits on a child's run (an await of a spawn) writes none, so it keeps it.
 */
inline bool interrupt_releases_command_reservation(
    const std::optional<CoreCheckpointIdentity>& previous_checkpoint,
    const std::optional<CoreCheckpointIdentity>& checkpoint,
    bool                                         checkpoint_event_published,
    std::optional<bool>                          command_holds_core_call_here) {
    if (!checkpoint || !checkpoint_event_published) return false;
    if (previous_checkpoint && *previous_checkpoint == *checkpoint) return false;
    return !command_holds_core_call_here || *command_holds_core_call_here;
}

inline bool valid_command_reservation_transition(
    const ProgramRunRecord&                                     previous_run,
    const ProgramJournalRecord&                                 previous_journal,
    const ProgramJournalRecord&                                 next_journal,
    const std::optional<ProgramJavaScriptCommandJournalEntry>& last_command,
    const ProgramTransitionPublication&                         publication,
    const ProgramGraphSafePointEvidence*                        safe_point_evidence,
    const GraphMigrationCapsule*                                safe_point_capsule,
    const ProgramExecutionLease*                                execution_lease) {
    const bool increased =
        budget_increased(next_journal.remaining_budget, previous_journal.remaining_budget);
    const bool ordinary  = is_valid_program_journal_transition(previous_journal, next_journal);
    const auto completed = std::find_if(publication.commands.begin(), publication.commands.end(),
                                        [](const auto& entry) { return entry.completed(); });
    const bool checkpoint_changed =
        previous_journal.core_checkpoint != next_journal.core_checkpoint;
    if (completed != publication.commands.end()) {
        if (publication.commands.size() != 1 || !budget_is_empty(next_journal.inflight_reservation))
            return false;
        if (checkpoint_changed &&
            (!checkpoint_event_matches(publication.events, next_journal.core_checkpoint) ||
             !next_journal.core_checkpoint ||
             !javascript_call_core_checkpoint_matches(publication.run_record, *completed,
                                                      *next_journal.core_checkpoint))) {
            return false;
        }
        if (budget_is_empty(previous_journal.inflight_reservation)) return ordinary && !increased;
        const auto usage = command_terminal_usage(*completed);
        return usage && is_valid_program_journal_reservation_settlement(previous_journal,
                                                                        next_journal, *usage);
    }
    // Non-increasing budgets without a completed command return here before
    // inspecting last_command; when increased is true, valid_increment always
    // queries reads.latest_command(old_run.run_id()).
    if (!increased) {
        if (safe_point_evidence && safe_point_capsule && execution_lease) {
            return is_valid_program_graph_safe_point_transition(
                previous_run, previous_journal, publication, *safe_point_evidence,
                *safe_point_capsule, *execution_lease);
        }
        return ordinary;
    }

    // A safely interrupted CallCore keeps its command coordinate Pending but
    // may release verified unused capacity only when the exact newer
    // checkpoint and measured terminal usage are committed in this CAS.
    if (!publication.commands.empty() || !last_command || !last_command->pending() ||
        publication.run_record.continuation().state != ContinuationState::Interrupted ||
        !publication.run_record.terminal_result() ||
        publication.run_record.terminal_result()->status() != ProgramTerminalStatus::Interrupted ||
        !publication.run_record.exact_checkpoint() ||
        !interrupt_releases_command_reservation(
            previous_journal.core_checkpoint, publication.run_record.exact_checkpoint(),
            checkpoint_event_matches(publication.events, publication.run_record.exact_checkpoint()),
            javascript_call_core_checkpoint_matches(publication.run_record, *last_command,
                                                    *publication.run_record.exact_checkpoint()))) {
        return false;
    }
    auto usage               = publication.run_record.terminal_result()->usage();
    usage.program_operations = 0;
    return is_valid_program_journal_reservation_release(previous_journal, next_journal, usage);
}

inline bool valid_initial_publication(const ProgramTransitionPublication& publication) {
    const auto& journal = publication.journal_record;
    const auto  terminal = publication.run_record.terminal_result();
    const bool  terminal_event = !publication.events.empty() &&
                                 publication.events.back().kind == ProgramEventKind::Terminal;
    return journal.previous_id.empty() && journal.sequence == 1 &&
           budget_is_empty(journal.inflight_reservation) && !publication.events.empty() &&
           publication.events.front().kind == ProgramEventKind::Started &&
           publication.run_record.event_sequence() == publication.events.size() &&
           publication.run_record.effect_sequence() == publication.effects.size() &&
           publication.events.front().sequence == 1 &&
           (publication.effects.empty() || publication.effects.front().sequence() == 1) &&
           valid_command_history_append(publication.run_record, {}, publication.commands) &&
           (!terminal || terminal_event) &&
           (!publication.run_record.fork_receipt() || publication.migration_plan.has_value());
}

// ---------------------------------------------------------------------------
// The read set.
// ---------------------------------------------------------------------------

/** A value the reader either points at, in storage it owns, or hands over. */
template <typename T>
class Borrowed final {
public:
    explicit Borrowed(const T& referenced) noexcept : value_(&referenced) {}
    explicit Borrowed(T&& owned) : value_(std::move(owned)) {}
    const T& get() const noexcept {
        return value_.index() == 0 ? *std::get<0>(value_) : std::get<1>(value_);
    }

private:
    std::variant<const T*, T> value_;
};

/**
 * What the state machine reads from stored state, other than the run head and the
 * execution lease the backend loads before it validates. Every method answers for
 * one owner scope. A run or lineage that is not stored reads as absent.
 */
class TransitionReads {
public:
    /** Share: holds the row shared; Update: a database holds the row exclusive for the rest of its transaction. */
    enum class Lock : std::uint8_t { None, Share, Update };

    virtual ~TransitionReads() = default;

    /** The graph safe point stored for a run at one lineage head. */
    virtual std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) = 0;
    /** Whether the run ever published an effect with this id. */
    virtual bool effect_id_published(std::string_view run_id, std::string_view effect_id) = 0;
    /**
     * The run's command log in sequence order. A stored log that fails its integrity
     * check is corrupt: the reader throws std::invalid_argument, as it does for every
     * other stored record that contradicts itself.
     */
    virtual Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) = 0;
    virtual std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(
        std::string_view run_id) = 0;
    virtual std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) = 0;
    virtual std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id,
                                                          Lock             lock) = 0;
    virtual std::optional<ProgramRunGeneration> generation(std::string_view lineage_id,
                                                            std::uint64_t    ordinal) = 0;
    /** The lineage a run belongs to, once a publication of the run named one. */
    virtual std::optional<std::string> run_lineage_id(std::string_view run_id) = 0;
    virtual Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) = 0;
    struct LatestContextPublication {
        bool                                   intact = true;
        std::optional<ProgramContextPublication> latest;
    };
    /**
     * The newest stored context publication of `run_id`, if any, and whether minimal
     * tail invariants (e.g., unbroken starting sequence) hold. Used on the vouched
     * publish path instead of re-reading and re-verifying the full context history.
     */
    virtual LatestContextPublication latest_context_publication(
        std::string_view run_id) {
        const auto history = context_history(run_id);
        if (!context_history_is_intact(history.get())) return {false, std::nullopt};
        if (history.get().empty()) return {true, std::nullopt};
        return {true, history.get().back()};
    }
    /**
     * Whether a history read from storage is a valid epoch chain. A backend that reads
     * a history back from bytes checks it here; one that only ever stores a history it
     * validated as it was appended has nothing to check.
     */
    virtual bool context_history_is_intact(const std::vector<ProgramContextPublication>&) {
        return true;
    }
    virtual Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) = 0;
    /** The current hook head of every invocation of the run; `run` is the run they bind. */
    virtual Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view       run_id,
                                                              const ProgramRunRecord& run) = 0;
    /**
     * The current hook head of `invocation_id` for `run_id`, if any (`run` is the run they bind).
     * Used on the vouched publish path instead of scanning every hook head of the run.
     */
    virtual std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) {
        const auto heads = hook_heads(run_id, run);
        for (const auto& entry : heads.get()) {
            if (entry.data().invocation.id() == invocation_id) return entry;
        }
        return std::nullopt;
    }
    /** The run's head journal record. */
    virtual std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) = 0;
    /** The relation head of a parent, by its logical run id; absent while the parent has no rows. */
    virtual std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id,
                                                                   Lock             lock) = 0;
    virtual std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                              std::string_view child_run_id,
                                                              Lock             lock) = 0;
};

// ---------------------------------------------------------------------------
// Child relations (#661). Written once here; a backend supplies the reads and writes the rows and heads the
// plan names in its own transaction.
// ---------------------------------------------------------------------------

/** The part of a child's reservation that stays charged to the parent for good (the concurrency lease is not). */
inline std::optional<RunBudget> child_permanent_reservation(const RunBudget& granted) noexcept {
    if (granted.max_total_children == std::numeric_limits<std::uint64_t>::max()) return std::nullopt;
    RunBudget reservation;
    reservation.wall_time_ms           = granted.wall_time_ms;
    reservation.model_tokens           = granted.model_tokens;
    reservation.monetary_microunits    = granted.monetary_microunits;
    reservation.max_program_operations = granted.max_program_operations;
    reservation.max_core_steps         = granted.max_core_steps;
    reservation.max_dynamic_compiles   = granted.max_dynamic_compiles;
    reservation.max_total_children     = granted.max_total_children + 1;
    return reservation;
}

/** `aggregate + addition` over the permanent fields; nothing when a field would overflow. */
inline std::optional<RunBudget> add_permanent_budget(RunBudget aggregate,
                                                      const RunBudget& addition) noexcept {
    const auto add = [](auto& target, auto value) noexcept {
        using Integer = std::decay_t<decltype(target)>;
        if (value > std::numeric_limits<Integer>::max() - target) return false;
        target = static_cast<Integer>(target + value);
        return true;
    };
    if (!add(aggregate.wall_time_ms, addition.wall_time_ms) ||
        !add(aggregate.model_tokens, addition.model_tokens) ||
        !add(aggregate.monetary_microunits, addition.monetary_microunits) ||
        !add(aggregate.max_program_operations, addition.max_program_operations) ||
        !add(aggregate.max_core_steps, addition.max_core_steps) ||
        !add(aggregate.max_dynamic_compiles, addition.max_dynamic_compiles) ||
        !add(aggregate.max_total_children, addition.max_total_children))
        return std::nullopt;
    return aggregate;
}

/** The budget a parent can still give children: its remainder plus what a pending command holds in reserve. */
inline std::optional<RunBudget> restore_reservation(const RunBudget& available,
                                                     const RunBudget& reservation) noexcept {
    const auto add = [](auto& target, auto value) noexcept {
        using Integer = std::decay_t<decltype(target)>;
        if (value > std::numeric_limits<Integer>::max() - target) return false;
        target = static_cast<Integer>(target + value);
        return true;
    };
    RunBudget restored = available;
    if (!add(restored.wall_time_ms, reservation.wall_time_ms) ||
        !add(restored.model_tokens, reservation.model_tokens) ||
        !add(restored.monetary_microunits, reservation.monetary_microunits) ||
        !add(restored.max_program_operations, reservation.max_program_operations) ||
        !add(restored.max_core_steps, reservation.max_core_steps))
        return std::nullopt;
    return restored;
}

/**
 * Whether a child's permanent reservation fits on top of what the parent's relation head already commits. One rule
 * for every backend and for the runtime: `limit` is the parent's remainder plus restorable in-flight capacity
 * (Program operations are debited up front and not restored from `parent_inflight`), `committed` the head's aggregate.
 * Returns the aggregate after the insert, or nothing when the child does not fit.
 */
inline std::optional<RunBudget> child_relation_insert_admits(const RunBudget& parent_remaining,
                                                              const RunBudget& parent_inflight,
                                                              const RunBudget& committed,
                                                              const RunBudget& child_granted) noexcept {
    RunBudget restorable_inflight              = parent_inflight;
    restorable_inflight.max_program_operations = 0;
    const auto limit                           = restore_reservation(parent_remaining, restorable_inflight);
    const auto reservation = child_permanent_reservation(child_granted);
    if (!limit || !reservation) return std::nullopt;
    const auto fits = [](auto bound, auto used, auto requested) noexcept {
        return used <= bound && requested <= bound - used;
    };
    if (!fits(limit->wall_time_ms, committed.wall_time_ms, reservation->wall_time_ms) ||
        !fits(limit->model_tokens, committed.model_tokens, reservation->model_tokens) ||
        !fits(limit->monetary_microunits, committed.monetary_microunits,
              reservation->monetary_microunits) ||
        !fits(limit->max_program_operations, committed.max_program_operations,
              reservation->max_program_operations) ||
        !fits(limit->max_core_steps, committed.max_core_steps, reservation->max_core_steps) ||
        !fits(limit->max_dynamic_compiles, committed.max_dynamic_compiles,
              reservation->max_dynamic_compiles) ||
        !fits(limit->max_total_children, committed.max_total_children,
              reservation->max_total_children))
        return std::nullopt;
    return add_permanent_budget(committed, *reservation);
}

/** What a relation write decided; a backend writes `row` and `head` when the status is Applied. */
/// The head of a run as validation read it: the journal record's sequence, the run's fence and the journal head id. A
/// write that validation planned from this read but does not move the run's ref can hand the tuple to its store, so
/// that the store holds the run's ref at it when the write commits.
struct RunRefRead {
    std::string   run_id;
    std::uint64_t sequence = 0;
    std::uint64_t fence = 0;
    std::string   head_id;
};

struct RelationPlan {
    ProgramChildRelationStatus              status  = ProgramChildRelationStatus::Refused;
    ProgramChildRelationRefusal             refusal = ProgramChildRelationRefusal::Invalid;
    /// Applied: the row to write. Otherwise the stored row, if any.
    std::optional<ProgramChildRelation>     row;
    /// Applied: the head to write. Otherwise the stored head, if any.
    std::optional<ProgramChildRelationHead> head;
    /// The parent's run head the plan was made from, when the plan read it (an insert, or an update by the parent's
    /// process); none when the writer is a child, whose own run the plan reads instead.
    std::optional<RunRefRead>               parent_read;
};

inline RelationPlan relation_refused(ProgramChildRelationRefusal             refusal,
                                     std::optional<ProgramChildRelation>     row,
                                     std::optional<ProgramChildRelationHead> head) {
    return RelationPlan{ProgramChildRelationStatus::Refused, refusal, std::move(row), std::move(head)};
}
inline RelationPlan relation_present(std::optional<ProgramChildRelation>     row,
                                     std::optional<ProgramChildRelationHead> head) {
    return RelationPlan{ProgramChildRelationStatus::AlreadyPresent, ProgramChildRelationRefusal::None,
                        std::move(row), std::move(head)};
}

/** The head or, for a parent without rows, the empty head: epoch 0 is the one reading of "no rows". */
inline ProgramChildRelationHead relation_head_or_empty(const std::optional<ProgramChildRelationHead>& head,
                                                       std::string_view owner_scope,
                                                       std::string_view parent_run_id) {
    return head ? *head : ProgramChildRelationHead::empty(owner_scope, parent_run_id);
}

/**
 * The parent's head: the active generation's run record and journal head. A parent without a lineage is the run
 * `logical_run_id` itself. Absent when the run, its lineage generation or its journal is not stored, or the two
 * disagree.
 */
inline std::optional<ProgramRunPublicationHead> active_parent_head(TransitionReads& reads,
                                                                   std::string_view owner_scope,
                                                                   std::string_view logical_run_id,
                                                                   TransitionReads::Lock lock) {
    std::string run_id(logical_run_id);
    if (const auto lineage =
            reads.lineage_head(program_run_lineage_id(owner_scope, logical_run_id), lock)) {
        const auto generation = reads.generation(lineage->lineage_id(), lineage->active_generation());
        if (!generation || generation->id() != lineage->active_generation_id()) return std::nullopt;
        run_id = generation->run_id();
    }
    auto run     = reads.run_record(run_id, lock);
    auto journal = reads.journal_record(run_id, lock);
    if (!run || !journal || run->journal_head() != journal->id) return std::nullopt;
    return ProgramRunPublicationHead{std::move(*run), std::move(*journal)};
}

inline RunRefRead run_ref_read_of(const ProgramRunPublicationHead& head) {
    return RunRefRead{head.run_record.run_id(), head.journal_record.sequence, head.run_record.continuation().fence,
                      head.journal_record.id};
}

inline bool same_child_result_and_generation(const ProgramChildRecord& lhs, const ProgramChildRecord& rhs) {
    if (lhs.terminal_generation != rhs.terminal_generation) return false;
    if (lhs.terminal_result.has_value() != rhs.terminal_result.has_value()) return false;
    return !lhs.terminal_result || lhs.terminal_result->id() == rhs.terminal_result->id();
}

/**
 * A result of a replaced child generation binds that generation's own terminal record. `pending_child_run` is the
 * record the same transaction is about to write, when the update rides in the child's own publication.
 */
inline bool relation_result_binds(TransitionReads&         reads,
                                  std::string_view         owner_scope,
                                  std::string_view         parent_logical_run_id,
                                  const ProgramChildRecord& child,
                                  const ProgramRunRecord*  pending_child_run) {
    if (!child.terminal_generation) return true;
    const auto lineage_id = program_run_lineage_id(owner_scope, child.child_run_id);
    const auto lineage    = reads.lineage_head(lineage_id, TransitionReads::Lock::Share);
    const auto generation = reads.generation(lineage_id, child.terminal_generation);
    if (!lineage || !generation) return false;
    std::optional<ProgramRunRecord> stored;
    const ProgramRunRecord*         run = nullptr;
    if (pending_child_run && pending_child_run->run_id() == generation->run_id()) {
        run = pending_child_run;
    } else {
        stored = reads.run_record(generation->run_id(), TransitionReads::Lock::Share);
        if (!stored) return false;
        run = &*stored;
    }
    return does_program_child_generation_result_bind(owner_scope, parent_logical_run_id, child, *generation,
                                                     *lineage, *run);
}

/** Insert (or, for a spawn, advance a Publishing row to Dispatched). See ProgramTransitionStore::insert_child_relation. */
inline RelationPlan plan_relation_insert(TransitionReads&          reads,
                                         std::string_view          owner_scope,
                                         std::string_view          parent_run_id,
                                         std::uint64_t             expected_parent_fence,
                                         const ProgramChildRecord& child,
                                         bool                      advance_publishing) {
    // Lock order, the same for every writer that touches both: the parent's head, then the relation head, then the row.
    const auto parent      = active_parent_head(reads, owner_scope, parent_run_id, TransitionReads::Lock::Share);
    const auto stored_head = reads.relation_head(parent_run_id, TransitionReads::Lock::Update);
    const auto existing = reads.relation_row(parent_run_id, child.child_run_id, TransitionReads::Lock::Update);
    const auto refuse = [&](ProgramChildRelationRefusal refusal) {
        return relation_refused(refusal, existing, stored_head);
    };
    if ((child.state != ProgramChildState::Publishing && child.state != ProgramChildState::Dispatched) ||
        child.terminal_result || child.terminal_generation != 0)
        return refuse(ProgramChildRelationRefusal::Invalid);
    if (!parent) return refuse(ProgramChildRelationRefusal::ParentAbsent);
    const auto& parent_run = parent->run_record;
    if (parent_run.continuation().fence != expected_parent_fence)
        return refuse(ProgramChildRelationRefusal::FenceMismatch);
    const auto head = relation_head_or_empty(stored_head, owner_scope, parent_run_id);
    try {
        if (existing) {
            if (!same_child_metadata(existing->child(), child))
                return refuse(ProgramChildRelationRefusal::RowConflict);
            const auto stored_state = existing->child().state;
            const bool advance = advance_publishing && stored_state == ProgramChildState::Publishing &&
                                 child.state == ProgramChildState::Dispatched;
            if (!advance) return relation_present(existing, stored_head);
            if (head.closed()) return refuse(ProgramChildRelationRefusal::Closed);
            if (parent_run.continuation().state != ContinuationState::Running)
                return refuse(ProgramChildRelationRefusal::ParentNotRunning);
            auto next_data   = existing->data();
            next_data.child.state = ProgramChildState::Dispatched;
            ++next_data.row_version;
            auto head_data = head.data();
            ++head_data.epoch;
            return RelationPlan{ProgramChildRelationStatus::Applied, ProgramChildRelationRefusal::None,
                                ProgramChildRelation::create(std::move(next_data)),
                                ProgramChildRelationHead::create(std::move(head_data)), run_ref_read_of(*parent)};
        }
        if (head.closed()) return refuse(ProgramChildRelationRefusal::Closed);
        if (parent_run.continuation().state != ContinuationState::Running)
            return refuse(ProgramChildRelationRefusal::ParentNotRunning);
        if (child.invocation.parent_run_id != parent_run.logical_run_id() ||
            child.invocation.child_depth != parent_run.child_depth() + 1 ||
            child.child_run_id == parent_run.run_id())
            return refuse(ProgramChildRelationRefusal::Invalid);
        const auto aggregate = child_relation_insert_admits(
            parent_run.remaining_budget(), parent->journal_record.inflight_reservation,
            head.committed_budget(), child.invocation.granted_budget);
        if (!aggregate || head.count() == std::numeric_limits<std::uint64_t>::max() ||
            head.epoch() == std::numeric_limits<std::uint64_t>::max())
            return refuse(ProgramChildRelationRefusal::BudgetExceeded);
        auto head_data             = head.data();
        head_data.epoch += 1;
        head_data.count += 1;
        head_data.open_count += 1;
        head_data.committed_budget = *aggregate;
        return RelationPlan{
            ProgramChildRelationStatus::Applied, ProgramChildRelationRefusal::None,
            ProgramChildRelation::create(
                ProgramChildRelationData{std::string(owner_scope), std::string(parent_run_id),
                                         head.count(), child, 1}),
            ProgramChildRelationHead::create(std::move(head_data)), run_ref_read_of(*parent)};
    } catch (const std::invalid_argument&) {
        return refuse(ProgramChildRelationRefusal::Invalid);
    }
}

inline bool relation_state_is_terminal(ProgramChildState state) noexcept {
    return state == ProgramChildState::Completed || state == ProgramChildState::Cancelled ||
           state == ProgramChildState::Failed;
}

/**
 * Update. See ProgramTransitionStore::update_child_relation. Two kinds of writer:
 *  - the parent's process moves Publishing to Dispatched, under the parent's fence, with the parent's head locked;
 *  - the child records a result it produced under its own fence: its end (a terminal state) or the pause that keeps
 *    its row open (Dispatched, with the Interrupted or AmbiguousEffect result). It reads no parent head: the row, the
 *    relation head and the child's own run are all it needs, so a given-up parent's finished child still records its
 *    result and a child's completion never contends with the parent's publications.
 * `pending_child_run` is the child run the surrounding publication writes; the publication's own compare-and-swap has
 * checked its fence, so none is compared here.
 */
inline RelationPlan plan_relation_update(TransitionReads&          reads,
                                         std::string_view          owner_scope,
                                         std::string_view          parent_run_id,
                                         std::uint64_t             writer_fence,
                                         std::optional<std::uint64_t> expected_row_version,
                                         const ProgramChildRecord& next,
                                         const ProgramRunRecord*   pending_child_run) {
    const bool ends         = relation_state_is_terminal(next.state);
    const bool child_writes = ends || next.terminal_result.has_value();
    std::optional<ProgramRunPublicationHead> parent;
    // Lock order, the same for every writer that touches both: the parent's head, then the relation head, then the row.
    if (!child_writes) parent = active_parent_head(reads, owner_scope, parent_run_id, TransitionReads::Lock::Share);
    const auto stored_head = reads.relation_head(parent_run_id, TransitionReads::Lock::Update);
    const auto existing = reads.relation_row(parent_run_id, next.child_run_id, TransitionReads::Lock::Update);
    const auto refuse = [&](ProgramChildRelationRefusal refusal) {
        return relation_refused(refusal, existing, stored_head);
    };
    if (!existing || !stored_head) return refuse(ProgramChildRelationRefusal::RowMissing);
    if (!child_writes) {
        if (!parent) return refuse(ProgramChildRelationRefusal::ParentAbsent);
        if (parent->run_record.continuation().fence != writer_fence)
            return refuse(ProgramChildRelationRefusal::FenceMismatch);
    }
    if (!same_child_metadata(existing->child(), next))
        return refuse(ProgramChildRelationRefusal::RowConflict);
    if (expected_row_version && *expected_row_version != existing->row_version())
        return refuse(ProgramChildRelationRefusal::RowVersionMismatch);
    const auto& current = existing->child();
    if (current.state == next.state && same_child_result_and_generation(current, next))
        return relation_present(existing, stored_head);
    // A terminal state is final: only an identical repeat, answered above, is accepted from one.
    if (!existing->is_open() || !valid_child_state_transition(current.state, next.state))
        return refuse(ProgramChildRelationRefusal::InvalidTransition);
    if (child_writes && !pending_child_run) {
        // A standalone end or pause: the writer is the run that produced the result, and it must still hold the fence it
        // ran under. A row that was never started (no run) is ended by the parent's process instead.
        const std::string writer_run =
            next.terminal_result ? std::string(next.terminal_result->run_id()) : next.child_run_id;
        if (const auto writer = reads.run_record(writer_run, TransitionReads::Lock::Share)) {
            if (writer->continuation().fence != writer_fence)
                return refuse(ProgramChildRelationRefusal::FenceMismatch);
        } else {
            // A pause is the result of a run: a row with no run takes none.
            if (!ends) return refuse(ProgramChildRelationRefusal::InvalidTransition);
            const auto owner_parent =
                active_parent_head(reads, owner_scope, parent_run_id, TransitionReads::Lock::Share);
            if (!owner_parent || owner_parent->run_record.continuation().fence != writer_fence)
                return refuse(ProgramChildRelationRefusal::FenceMismatch);
        }
    }
    if (current.state == ProgramChildState::Publishing && next.state == ProgramChildState::Dispatched) {
        // A row that was never dispatched has no run that could have produced a result.
        if (!parent) return refuse(ProgramChildRelationRefusal::InvalidTransition);
        if (stored_head->closed()) return refuse(ProgramChildRelationRefusal::Closed);
        if (parent->run_record.continuation().state != ContinuationState::Running)
            return refuse(ProgramChildRelationRefusal::ParentNotRunning);
    }
    if (existing->row_version() == std::numeric_limits<std::uint64_t>::max() ||
        stored_head->epoch() == std::numeric_limits<std::uint64_t>::max())
        return refuse(ProgramChildRelationRefusal::Invalid);
    try {
        auto next_data        = existing->data();
        next_data.child       = next;
        next_data.row_version = existing->row_version() + 1;
        auto row              = ProgramChildRelation::create(std::move(next_data));
        if (!relation_result_binds(reads, owner_scope, parent_run_id, next, pending_child_run))
            return refuse(ProgramChildRelationRefusal::ResultUnbound);
        auto head_data = stored_head->data();
        ++head_data.epoch;
        if (existing->is_open() && !row.is_open()) --head_data.open_count;
        return RelationPlan{ProgramChildRelationStatus::Applied, ProgramChildRelationRefusal::None,
                            std::move(row), ProgramChildRelationHead::create(std::move(head_data)),
                            parent ? std::optional<RunRefRead>(run_ref_read_of(*parent)) : std::nullopt};
    } catch (const std::invalid_argument&) {
        return refuse(ProgramChildRelationRefusal::Invalid);
    }
}

/** The closed head a final publication writes, or nothing when the parent has no rows or the head is closed. */
inline std::optional<ProgramChildRelationHead> plan_relation_close(
    TransitionReads& reads, std::string_view logical_run_id, std::string_view journal_id,
    std::optional<std::optional<ProgramChildRelationHead>>* head_read = nullptr) {
    const auto head = reads.relation_head(logical_run_id, TransitionReads::Lock::Update);
    if (head_read != nullptr) *head_read = head;
    if (!head || head->closed()) return std::nullopt;
    auto data = head->data();
    ++data.epoch;
    data.closed    = true;
    data.closed_by = std::string(journal_id);
    return ProgramChildRelationHead::create(std::move(data));
}

/** The rows and the head the children embedded in a record stored by an earlier version become. */
struct LegacyRelationPlan {
    std::vector<ProgramChildRelation> rows;
    ProgramChildRelationHead          head;
};

/**
 * Plans the relation rows of a stored record that still holds its children (storage schema 7 and earlier): one row
 * per child in attach order, the permanent budget they hold as the aggregate, and a head that is closed when the run
 * has ended. Nothing when the record holds no children. The epoch is the number of changes the rows stand for: one
 * per child, one more for each child that has ended, one more for a closed head. Every store runs this when it opens.
 */
inline std::optional<LegacyRelationPlan> plan_legacy_relations(const ProgramRunRecord& run) {
    const auto& legacy = run.legacy_children_for_migration();
    if (legacy.empty()) return std::nullopt;
    ProgramChildRelationHeadData head;
    head.owner_scope   = run.owner_scope();
    head.parent_run_id = run.logical_run_id();
    LegacyRelationPlan plan{{}, ProgramChildRelationHead::empty(run.owner_scope(), run.logical_run_id())};
    for (const auto& child : legacy) {
        const auto reservation = child_permanent_reservation(child.invocation.granted_budget);
        const auto aggregate   = reservation ? add_permanent_budget(head.committed_budget, *reservation) : std::nullopt;
        if (!aggregate) throw std::invalid_argument("A stored child reservation overflows the parent's aggregate");
        head.committed_budget = *aggregate;
        auto row = ProgramChildRelation::create(
            ProgramChildRelationData{run.owner_scope(), run.logical_run_id(), head.count, child, 1});
        ++head.count;
        ++head.epoch;
        if (row.is_open()) ++head.open_count;
        else ++head.epoch;
        plan.rows.push_back(std::move(row));
    }
    if (is_final(run.continuation().state)) {
        head.closed    = true;
        head.closed_by = run.journal_head();
        ++head.epoch;
    }
    plan.head = ProgramChildRelationHead::create(std::move(head));
    return plan;
}

/** Whether the parent has no rows: no head, or none counted. */
inline bool relation_set_is_empty(TransitionReads& reads, std::string_view logical_run_id) {
    const auto head = reads.relation_head(logical_run_id, TransitionReads::Lock::Share);
    return !head || head->count() == 0;
}

/** Every field of the permanent ledger of `smaller` is at most the one of `larger`. */
inline bool permanent_budget_at_most(const RunBudget& smaller, const RunBudget& larger) noexcept {
    return smaller.wall_time_ms <= larger.wall_time_ms && smaller.model_tokens <= larger.model_tokens &&
           smaller.monetary_microunits <= larger.monetary_microunits &&
           smaller.max_program_operations <= larger.max_program_operations &&
           smaller.max_core_steps <= larger.max_core_steps &&
           smaller.max_dynamic_compiles <= larger.max_dynamic_compiles &&
           smaller.max_total_children <= larger.max_total_children;
}

// ---------------------------------------------------------------------------
// The state machine.
// ---------------------------------------------------------------------------

/** The run head a backend loaded under its lock; every member outlives validate_transition. */
struct CurrentHead {
    const ProgramRunRecord&             run_record;
    const ProgramJournalRecord&         journal_record;
    const std::optional<MigrationPlan>& migration_plan;
    std::string_view                    last_publication_bytes;
};

struct TransitionRequest {
    std::string_view                     owner_scope;
    std::string_view                     expected_journal_head;
    std::uint64_t                        expected_fence = 0;
    const ProgramTransitionPublication&  publication;
    /// The publication's canonical bytes, from prepare_transition().
    std::string_view                     publication_bytes;
    const ProgramGraphSafePointEvidence* safe_point_evidence    = nullptr;
    const GraphMigrationCapsule*         safe_point_capsule     = nullptr;
    const ProgramExecutionLease*         expected_lease         = nullptr;
    const ProgramExecutionLease*         next_lease             = nullptr;
    bool                                 stored_history_vouched = false;
    /// Optional vouched canonical publication bytes bound to `publication.journal_record.id`.
    const record_v3::VouchedText*        vouched_publication    = nullptr;
};

struct TakeoverPublication {
    ProgramRunRecord                  run_record;
    ProgramJournalRecord              journal_record;
    std::optional<ProgramRunLineage>  run_lineage;
};

/**
 * Whether a writer was superseded: the fence it names is below the fence stored for the run, so another attempt took the
 * run over. A store answers Stale for it before it reads anything else of the request; a fence equal to the stored one with a
 * moved head, and a fence above it, are Conflicts that the validator decides.
 */
inline bool writer_fence_is_below_stored(std::uint64_t expected_fence, std::uint64_t stored_fence) noexcept {
    return expected_fence < stored_fence;
}

inline bool valid_takeover_request(std::string_view owner_scope,
                                   std::string_view run_id,
                                   std::string_view expected_journal_head,
                                   std::uint64_t    expected_fence) noexcept {
    return !owner_scope.empty() && !run_id.empty() && is_sha256_identity(expected_journal_head) &&
           expected_fence > 0 && expected_fence < std::numeric_limits<std::uint64_t>::max();
}

inline std::optional<TakeoverPublication> prepare_takeover(
    std::string_view                        owner_scope,
    std::string_view                        run_id,
    std::string_view                        expected_journal_head,
    std::uint64_t                           expected_fence,
    const ProgramRunRecord&                 current_run,
    const ProgramJournalRecord&             current_journal,
    const std::optional<ProgramRunLineage>& current_lineage = std::nullopt) {
    if (!valid_takeover_request(owner_scope, run_id, expected_journal_head, expected_fence))
        return std::nullopt;
    if (current_run.owner_scope() != owner_scope ||
        current_run.journal_head() != expected_journal_head ||
        current_journal.id != expected_journal_head ||
        current_run.run_id() != run_id ||
        current_run.run_id() != current_journal.run_id ||
        (current_run.continuation().state != ContinuationState::Running &&
         current_run.continuation().state != ContinuationState::Interrupted &&
         current_run.continuation().state != ContinuationState::AmbiguousEffect) ||
        current_journal.continuation.state != current_run.continuation().state ||
        current_run.continuation().fence != expected_fence ||
        current_journal.continuation.fence != expected_fence ||
        current_journal.sequence == std::numeric_limits<std::uint64_t>::max()) {
        return std::nullopt;
    }
    if (current_lineage &&
        (current_lineage->owner_scope() != owner_scope ||
         current_lineage->active_run_record_id() != current_run.id() ||
         current_lineage->active_journal_head() != current_journal.id)) {
        return std::nullopt;
    }
    try {
        auto next_continuation  = current_run.continuation();
        next_continuation.fence = expected_fence + 1;
        auto next_journal = ProgramJournalRecord::create({
            current_journal.id,
            current_journal.run_id,
            current_journal.program_version_id,
            current_journal.bundle_id,
            current_journal.sequence + 1,
            next_continuation,
            current_journal.remaining_budget,
            current_journal.inflight_reservation,
            current_journal.core_checkpoint,
            current_journal.timestamp_ms,
        });
        auto next_run = detail::RunRecordAccess::create_derived(current_run, {
            current_run.owner_scope(),
            current_run.run_id(),
            current_run.program_version_id(),
            current_run.bundle_id(),
            current_run.binding_fingerprint(),
            current_run.invocation(),
            current_run.child_depth(),
            next_continuation,
            current_run.remaining_budget(),
            current_run.exact_checkpoint(),
            current_run.exact_checkpoint_content_id(),
            current_run.pending_input(),
            current_run.pending_effect(),
            current_run.terminal_result(),
            current_run.fork_receipt(),
            next_journal.id,
            current_run.fork_source_run_id(),
            current_run.fork_source_program_version_id(),
            current_run.fork_source_checkpoint_id(),
            current_run.recorded_binding_set_fingerprint(),
            current_run.event_sequence(),
            current_run.effect_sequence(),
            current_run.created_at_ms(),
            current_run.updated_at_ms(),
            current_run.logical_run_id(),
            current_run.attempt_resume(),
            current_run.settled_branches(),
        });
        std::optional<ProgramRunLineage> next_lineage;
        if (current_lineage) {
            next_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                current_lineage->owner_scope(),
                current_lineage->lineage_id(),
                current_lineage->root_run_id(),
                current_lineage->active_generation(),
                current_lineage->active_generation_id(),
                next_run.id(),
                next_journal.id,
                current_lineage->remaining_budget(),
                current_lineage->inflight_reservation(),
                current_lineage->id(),
                current_lineage->created_at_ms(),
                current_lineage->updated_at_ms(),
                current_lineage->committed_descendant_budget(),
            });
        }
        return TakeoverPublication{
            std::move(next_run), std::move(next_journal), std::move(next_lineage)};
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

/**
 * The execution lease a takeover finds is the one it was given. A takeover given no lease takes over only a run that
 * holds none; one given a lease takes over only a run whose stored lease is that lease (lease ids are content
 * addressed) for the run's owner, attempt, version and bundle, and deletes it in the same step.
 */
inline bool takeover_lease_binds(std::string_view             owner_scope,
                                 const ProgramRunRecord&      current_run,
                                 const ProgramExecutionLease* current_lease,
                                 const ProgramExecutionLease* expected_lease) noexcept {
    if (!expected_lease) return current_lease == nullptr;
    return current_lease && current_lease->id() == expected_lease->id() &&
           expected_lease->owner_scope() == owner_scope &&
           expected_lease->run_id() == current_run.run_id() &&
           expected_lease->attempt() == current_run.continuation().attempt &&
           expected_lease->program_version_id() == current_run.program_version_id() &&
           expected_lease->bundle_id() == current_run.bundle_id();
}

enum class TransitionVerdict : std::uint8_t {
    /// Every check passed; write the publication.
    Proceed,
    /// The same publication is already the run's head.
    AlreadyPresent,
    Conflict,
};

/** What a backend needs to know, besides the verdict, to write the publication. */
struct TransitionPlan {
    /// The run is already recorded as belonging to its lineage.
    bool run_lineage_recorded = false;
    /// The publication's lineage already has a head; the head is updated, not created.
    bool lineage_head_exists = false;
    /// The parent's relation row and head this publication writes (a spawn inserts or advances the row, a
    /// completion updates it); both are set together. Written in the publication's transaction.
    std::optional<ProgramChildRelation>     relation_row;
    std::optional<ProgramChildRelationHead> relation_head;
    /// The run's own relation head, closed by its final publication.
    std::optional<ProgramChildRelationHead> closed_relation_head;
    /// The run's own relation head as validation read it, when it read it: a store that holds the relation set's ref
    /// at that head when the publication commits keeps the decision that rested on it. `head` is empty when the set
    /// had none. Unset when validation did not read the head.
    struct RelationHeadRead {
        std::optional<ProgramChildRelationHead> head;
    };
    std::optional<RelationHeadRead> own_relation_read;
};

/**
 * The checks that need no stored state. Returns the publication's vouched canonical bytes bound to
 * `publication.journal_record.id`, or nothing when the request is refused before any state is read. An expected head
 * that cannot be a journal head is one of those: it can match no stored head, so it is refused without reading the
 * possibly unreadable state it would be compared with.
 */
inline std::optional<record_v3::VouchedText> prepare_vouched_transition(
    std::string_view                     owner_scope,
    std::string_view                     expected_journal_head,
    std::uint64_t                        expected_fence,
    const ProgramTransitionPublication&  publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule*         safe_point_capsule,
    const ProgramExecutionLease*         expected_lease,
    const ProgramExecutionLease*         next_lease) {
    try {
        // The fence the writer holds is the one its run record and journal record carry; no stored state is involved.
        if (expected_fence == 0 || publication.run_record.continuation().fence != expected_fence ||
            publication.journal_record.continuation.fence != expected_fence)
            return std::nullopt;
        if (!expected_journal_head.empty() && !is_sha256_identity(expected_journal_head))
            return std::nullopt;
        if (publication.run_record.owner_scope() != owner_scope ||
            static_cast<bool>(safe_point_evidence) != static_cast<bool>(safe_point_capsule) ||
            (safe_point_evidence && (!expected_lease || next_lease)))
            return std::nullopt;
        if (!valid_effect_outbox_binding(publication.run_record, publication.effects))
            return std::nullopt;
        return record_v3::vouch_publication(publication);
    } catch (const neograph::detail::JsonLimitExceeded&) {
        // A publication over the document limits is a deterministic property of the write, not a lost race: it is
        // carried out of the store as the typed limit error, never collapsed into a Conflict.
        throw;
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

/**
 * The checks that need no stored state. Returns the publication's canonical bytes, or
 * nothing when the request is refused before any state is read. An expected head that
 * cannot be a journal head is one of those: it can match no stored head, so it is
 * refused without reading the possibly unreadable state it would be compared with.
 */
inline std::optional<std::string> prepare_transition(
    std::string_view                     owner_scope,
    std::string_view                     expected_journal_head,
    std::uint64_t                        expected_fence,
    const ProgramTransitionPublication&  publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule*         safe_point_capsule,
    const ProgramExecutionLease*         expected_lease,
    const ProgramExecutionLease*         next_lease) {
    auto vouched = prepare_vouched_transition(
        owner_scope, expected_journal_head, expected_fence, publication, safe_point_evidence, safe_point_capsule,
        expected_lease, next_lease);
    if (!vouched) return std::nullopt;
    return std::string(vouched->text());
}

/** An effect id is published once per run, and not twice by one publication. */
inline bool effect_ids_are_new(TransitionReads&                              reads,
                               std::string_view                              run_id,
                               const std::vector<ProgramEffectOutboxEntry>& new_effects) {
    std::set<std::string, std::less<>> ids;
    for (const auto& effect : new_effects) {
        const auto& effect_id = effect.effect().effect_id();
        if (!ids.emplace(effect_id).second) return false;
        if (reads.effect_id_published(run_id, effect_id)) return false;
    }
    return true;
}

/** A publication after the run's head: the run, its journal, its histories and its reservations. */
inline bool valid_increment(TransitionReads&                     reads,
                            const CurrentHead&                   old_head,
                            const ProgramTransitionPublication&  next_publication,
                            std::string_view                     expected_journal_head,
                            const ProgramGraphSafePointEvidence* safe_point_evidence,
                            const GraphMigrationCapsule*         safe_point_capsule,
                            const ProgramExecutionLease*         execution_lease) {
    const auto& old_run      = old_head.run_record;
    const auto& next_run     = next_publication.run_record;
    const auto& old_journal  = old_head.journal_record;
    const auto& next_journal = next_publication.journal_record;
    const auto  old_terminal = old_run.terminal_result();
    const auto  new_terminal = next_run.terminal_result();
    const bool  terminal_event = !next_publication.events.empty() &&
                                 next_publication.events.back().kind == ProgramEventKind::Terminal;

    if ((old_terminal && is_final(old_run.continuation().state) && !new_terminal) ||
        (new_terminal && (!old_terminal || old_terminal->id() != new_terminal->id()) &&
         !terminal_event))
        return false;
    if (old_journal.id != expected_journal_head ||
        next_journal.previous_id != expected_journal_head ||
        next_run.created_at_ms() != old_run.created_at_ms() ||
        next_run.updated_at_ms() < old_run.updated_at_ms() ||
        next_run.binding_fingerprint() != old_run.binding_fingerprint() ||
        !same_fork(old_run, next_run) ||
        next_run.recorded_binding_set_fingerprint() != old_run.recorded_binding_set_fingerprint() ||
        next_run.invocation() != old_run.invocation() ||
        next_run.logical_run_id() != old_run.logical_run_id() ||
        (next_run.exact_checkpoint() == old_run.exact_checkpoint() &&
         next_run.exact_checkpoint_content_id() != old_run.exact_checkpoint_content_id()) ||
        next_run.event_sequence() != old_run.event_sequence() + next_publication.events.size() ||
        next_run.effect_sequence() != old_run.effect_sequence() + next_publication.effects.size())
        return false;
    if (!next_publication.events.empty() &&
        next_publication.events.front().sequence != old_run.event_sequence() + 1)
        return false;
    if (!next_publication.effects.empty() &&
        next_publication.effects.front().sequence() != old_run.effect_sequence() + 1)
        return false;
    if (safe_point_evidence && !relation_set_is_empty(reads, old_run.logical_run_id())) return false;
    if (!effect_ids_are_new(reads, old_run.run_id(), next_publication.effects)) return false;
    // Read the last command only when the publication appends commands or raises the remaining
    // budget: valid_command_history_append_after returns at once when commands is empty, and
    // valid_command_reservation_transition reads last_command only when the budget increased.
    const auto last_command =
        (!next_publication.commands.empty() ||
         budget_increased(next_journal.remaining_budget, old_journal.remaining_budget))
            ? reads.latest_command(old_run.run_id())
            : std::nullopt;
    if (!valid_command_history_append_after(old_run, last_command, next_publication.commands) ||
        !valid_command_reservation_transition(old_run, old_journal, next_journal,
                                              last_command, next_publication,
                                              safe_point_evidence, safe_point_capsule,
                                              execution_lease))
        return false;
    if (next_publication.migration_plan &&
        (!old_head.migration_plan ||
         next_publication.migration_plan->id() != old_head.migration_plan->id()))
        return false;
    return true;
}

/**
 * The permanent budget a lineage head claims for the descendants of its run is a carried copy of the relation head's
 * aggregate, which is the authority. An ordinary publication carries the value it read earlier, so it may lag the
 * aggregate, never lead it. A publication that decided from the relation set (it names the epoch it read) or that
 * starts a generation states the aggregate exactly. The value never decreases (the lineage transition rule).
 */
inline bool lineage_ledger_binds(TransitionReads& reads, const ProgramTransitionPublication& publication,
                                 TransitionPlan* plan = nullptr) {
    if (!publication.run_lineage) return true;
    const auto& claimed = publication.run_lineage->committed_descendant_budget();
    const bool  exact   = publication.run_generation.has_value() ||
                       (publication.child_relations && publication.child_relations->expected_epoch);
    // An ordinary publication that claims no permanent budget is at most any aggregate: the relation head is not read.
    if (!exact && permanent_budget_at_most(claimed, RunBudget{})) return true;
    const auto head = reads.relation_head(publication.run_record.logical_run_id(), TransitionReads::Lock::Share);
    if (plan != nullptr) plan->own_relation_read = TransitionPlan::RelationHeadRead{head};
    const RunBudget aggregate = head ? head->committed_budget() : RunBudget{};
    if (exact) return claimed == aggregate;
    return permanent_budget_at_most(claimed, aggregate);
}

/**
 * A publication that spends the parent's budget leaves enough for the children already granted. A relation insert
 * does not change the parent's journal head, so the head compare-and-swap alone cannot see an insert that landed
 * after the spend was validated: the spend reads the relation head here, inside its own transaction and after the
 * parent's head is locked (the order every relation writer follows), and the sum of what the run keeps and what its
 * children hold has to stay within what the run could give before.
 */
inline bool spend_keeps_children_funded(TransitionReads&                    reads,
                                        const CurrentHead*                  current,
                                        const ProgramTransitionPublication& publication,
                                        TransitionPlan*                     plan = nullptr) {
    if (!current) return true;
    // A run that ends grants nothing more: its relation head closes in the same transaction.
    if (is_final(publication.run_record.continuation().state)) return true;
    // Wall time is a clock that drains while children run beside the parent, not a ledger the parent spends: the
    // children's wall share is bounded by the parent's deadline, so the clock is not part of this sum.
    const auto without_clock = [](RunBudget budget) {
        budget.wall_time_ms = 0;
        return budget;
    };
    const auto before = restore_reservation(current->journal_record.remaining_budget,
                                            current->journal_record.inflight_reservation);
    const auto after  = restore_reservation(publication.journal_record.remaining_budget,
                                            publication.journal_record.inflight_reservation);
    if (!after) return false;
    if (before && permanent_budget_at_most(without_clock(*before), without_clock(*after)))
        return true;  // nothing was spent
    const auto head = reads.relation_head(publication.run_record.logical_run_id(), TransitionReads::Lock::Share);
    if (plan != nullptr) plan->own_relation_read = TransitionPlan::RelationHeadRead{head};
    return !head || permanent_budget_at_most(without_clock(head->committed_budget()), without_clock(*after));
}

/** The run's lineage and generation: the head moves only to an admitted successor. */
inline bool lineage_binds(TransitionReads&                    reads,
                          const CurrentHead*                  current,
                          const ProgramTransitionPublication& publication,
                          const ProgramExecutionLease*        next_lease,
                          TransitionPlan&                     plan) {
    const auto& run_id         = publication.run_record.run_id();
    const auto  run_lineage_id = reads.run_lineage_id(run_id);
    const bool  adopting_legacy_lineage = current && !run_lineage_id && publication.run_lineage;
    if (current && run_lineage_id) {
        if (!publication.run_lineage || *run_lineage_id != publication.run_lineage->lineage_id())
            return false;
    } else if (run_lineage_id) {
        return false;
    }
    plan.run_lineage_recorded = run_lineage_id.has_value();

    if (!publication.run_lineage) return true;
    const auto current_lineage =
        reads.lineage_head(publication.run_lineage->lineage_id(),
                           TransitionReads::Lock::Update);
    plan.lineage_head_exists = current_lineage.has_value();
    if (!current_lineage) {
        if (!publication.run_generation ||
            !is_valid_program_run_lineage_initial(*publication.run_lineage,
                                                  *publication.run_generation))
            return false;
    } else if (adopting_legacy_lineage) {
        return false;
    } else if (!is_valid_program_run_lineage_transition(*current_lineage, *publication.run_lineage,
                                                        publication.run_generation)) {
        return false;
    }
    if (current_lineage && !publication.run_generation) {
        const auto active = reads.generation(publication.run_lineage->lineage_id(),
                                             publication.run_lineage->active_generation());
        if (!active ||
            !does_program_run_generation_bind(*active, *publication.run_lineage,
                                              publication.run_record))
            return false;
    }
    if (current_lineage && publication.run_generation) {
        const auto active = reads.generation(publication.run_lineage->lineage_id(),
                                             current_lineage->active_generation());
        if (!active || active->child_depth() != publication.run_generation->child_depth())
            return false;
        const auto source = reads.run_record(active->run_id(), TransitionReads::Lock::Share);
        if (!source) return false;
        const auto graph_migration = publication.run_generation->graph_migration_receipt();
        const auto source_contexts = reads.context_history(active->run_id());
        const auto source_hooks    = reads.hook_heads(active->run_id(), *source);
        bool       valid_successor = is_valid_program_runtime_state_transfer(
            publication.run_generation->runtime_state_transfer_receipt(), *active, *current_lineage,
            *source, source_contexts.get(), source_hooks.get(), *publication.run_generation,
            publication.run_record, publication.context_publication);
        if (valid_successor && graph_migration) {
            const auto command = reads.latest_command(active->run_id());
            const auto durable_capsule =
                reads.graph_migration_capsule(active->run_id(), current_lineage->id());
            valid_successor = durable_capsule && next_lease && !command &&
                              publication.commands.empty() && publication.effects.empty() &&
                              publication.events.size() == 1 &&
                              does_program_graph_migration_started_event_bind(
                                  publication.events.front(), publication.run_record) &&
                              publication.run_record.event_sequence() == 1 &&
                              publication.migration_plan &&
                              is_valid_program_graph_migration_transition(
                                  *active, *current_lineage, *source, *durable_capsule,
                                  *publication.migration_plan, *publication.run_generation,
                                  *publication.run_lineage, publication.run_record);
        } else if (valid_successor) {
            const auto checkpoint = reads.latest_command(active->run_id());
            valid_successor = checkpoint &&
                              is_valid_program_replacement_transition(
                                  *active, *current_lineage, *source, *checkpoint,
                                  *publication.run_generation, *publication.run_lineage,
                                  publication.run_record);
        }
        if (!valid_successor) return false;
        // Rows belong to a logical run: a migration, and a replacement that starts another logical run, carry none.
        if ((graph_migration || publication.run_record.logical_run_id() != source->logical_run_id()) &&
            !relation_set_is_empty(reads, source->logical_run_id()))
            return false;
    }
    if (publication.run_generation && current_lineage &&
        reads.generation(publication.run_lineage->lineage_id(),
                         publication.run_generation->generation()))
        return false;
    return true;
}

/** A fork debits its source lineage in the same publication and binds the source's state. */
inline bool fork_source_binds(TransitionReads&                    reads,
                              const CurrentHead*                  current,
                              const ProgramTransitionPublication& publication) {
    if (!publication.fork_source_lineage)
        return current || !publication.run_record.fork_receipt();
    const auto current_fork_source = reads.lineage_head(
        publication.fork_source_lineage->lineage_id(), TransitionReads::Lock::Update);
    if (!current_fork_source ||
        !is_valid_program_run_lineage_transition(*current_fork_source,
                                                 *publication.fork_source_lineage) ||
        !fork_allocation_fits(*current_fork_source, *publication.fork_source_lineage,
                              publication.journal_record.remaining_budget, true))
        return false;
    const auto active = reads.generation(current_fork_source->lineage_id(),
                                         current_fork_source->active_generation());
    const auto source = active ? reads.run_record(active->run_id(), TransitionReads::Lock::Share)
                               : std::nullopt;
    std::optional<Borrowed<std::vector<ProgramContextPublication>>> source_contexts;
    if (active) source_contexts.emplace(reads.context_history(active->run_id()));
    const std::vector<ProgramContextPublication> no_contexts;
    return active && source &&
           !has_blocking_hook_obligation(reads.hook_heads(active->run_id(), *source).get()) &&
           is_valid_program_runtime_context_clone(source_contexts ? source_contexts->get()
                                                                   : no_contexts,
                                                  publication.run_record,
                                                  publication.context_publication) &&
           fork_binds_predecessor(publication.run_record, *active, *current_fork_source, *source);
}

/** A recorded replay takes its retained work authority from the exact source debit. */
inline bool replay_source_binds(TransitionReads&                    reads,
                                const CurrentHead*                  current,
                                const ProgramTransitionPublication& publication) {
    if (!publication.recorded_replay_source) return true;
    const auto& receipt = *publication.recorded_replay_source;
    const auto  lineage = reads.lineage_head(
        publication.recorded_replay_source_lineage->lineage_id(), TransitionReads::Lock::Update);
    const auto source   = reads.run_record(receipt.run_id, TransitionReads::Lock::Share);
    const auto contexts = reads.context_history(receipt.run_id);
    return !current && lineage && source &&
           !has_blocking_hook_obligation(reads.hook_heads(receipt.run_id, *source).get()) &&
           is_valid_program_runtime_context_clone(contexts.get(), publication.run_record,
                                                  publication.context_publication) &&
           is_valid_program_recorded_replay_allocation(publication, *lineage, *source);
}

/**
 * The relation parts of a publication: the parent's epoch guard, the child's spawn row, the child's completion row,
 * and the closing of the run's own head by a final publication. False refuses the publication. A completion that is
 * not admitted is skipped, not refused: the child's own result commits either way.
 */
inline bool relation_parts_bind(TransitionReads&                    reads,
                                std::string_view                    owner_scope,
                                bool                                run_exists,
                                const ProgramTransitionPublication& publication,
                                TransitionPlan&                     plan) {
    const auto& run  = publication.run_record;
    const auto* part = publication.child_relations ? &*publication.child_relations : nullptr;
    if (part && part->expected_epoch) {
        const auto head = reads.relation_head(run.logical_run_id(), TransitionReads::Lock::Share);
        plan.own_relation_read = TransitionPlan::RelationHeadRead{head};
        if ((head ? head->epoch() : 0) != *part->expected_epoch) return false;
    }
    if (part && part->spawn) {
        const auto& spawn = *part->spawn;
        if (run_exists || spawn.child.child_run_id != run.run_id() ||
            spawn.parent_run_id == run.logical_run_id() ||
            spawn.parent_run_id == spawn.child.child_run_id ||
            run.invocation().parent_run_id != spawn.parent_run_id)
            return false;
        auto planned = plan_relation_insert(reads, owner_scope, spawn.parent_run_id, spawn.parent_fence,
                                            spawn.child, true);
        if (planned.status == ProgramChildRelationStatus::Refused) return false;
        if (planned.status == ProgramChildRelationStatus::Applied) {
            plan.relation_row  = std::move(planned.row);
            plan.relation_head = std::move(planned.head);
        }
    }
    if (part && part->completion) {
        const auto& completion = *part->completion;
        if (!run_exists || !run.terminal_result() || completion.child.child_run_id != run.logical_run_id() ||
            completion.parent_run_id == run.logical_run_id() ||
            completion.parent_run_id == completion.child.child_run_id)
            return false;
        auto planned = plan_relation_update(reads, owner_scope, completion.parent_run_id,
                                            completion.child_fence, completion.expected_row_version,
                                            completion.child, &run);
        if (planned.status == ProgramChildRelationStatus::Applied) {
            plan.relation_row  = std::move(planned.row);
            plan.relation_head = std::move(planned.head);
        }
    }
    if (is_final(run.continuation().state)) {
        std::optional<std::optional<ProgramChildRelationHead>> head_read;
        plan.closed_relation_head =
            plan_relation_close(reads, run.logical_run_id(), publication.journal_record.id, &head_read);
        if (head_read) plan.own_relation_read = TransitionPlan::RelationHeadRead{std::move(*head_read)};
    }
    return true;
}

/**
 * Decides whether `request` may be written against the stored state. `current` is the
 * run's head and `current_lease` its execution lease, both loaded by the caller (null
 * when the run has none). The checks run in this order, and the first to fail is a
 * Conflict:
 *   the live lease, the head compare-and-swap, the child results, the context, synthesis
 *   and hook histories, then the lineage, the fork source and the replay source.
 */
/**
 * Core validation before relation updates: checks everything except relation_parts_bind, enabling split-phase
 * publication planning where relation state is bound under the commit write lock.
 */
inline TransitionVerdict validate_transition_core(const TransitionRequest&     request,
                                                  const CurrentHead*           current,
                                                  const ProgramExecutionLease* current_lease,
                                                  TransitionReads&             reads,
                                                  TransitionPlan&              plan) {
    const auto& publication = request.publication;
    const auto& run_id      = publication.run_record.run_id();
    // The writer's own fence checks are prepare_transition's; the stored head's are decided here.
    if (current && (current->run_record.continuation().fence != request.expected_fence ||
                    current->journal_record.continuation.fence != request.expected_fence)) {
        return TransitionVerdict::Conflict;
    }
    if (request.safe_point_evidence && !current) return TransitionVerdict::Conflict;

    if (current && current->last_publication_bytes == request.publication_bytes) {
        if (request.safe_point_capsule) {
            const auto stored = reads.graph_migration_capsule(
                run_id, request.safe_point_capsule->source_lineage_head_id());
            if (!stored || stored->id() != request.safe_point_capsule->id())
                return TransitionVerdict::Conflict;
        }
        const bool lease_result_matches =
            request.next_lease
                ? current_lease && current_lease->id() == request.next_lease->id()
                : !request.expected_lease || !current_lease;
        if (!lease_result_matches) return TransitionVerdict::Conflict;
        return request.expected_journal_head == publication.journal_record.previous_id
                   ? TransitionVerdict::AlreadyPresent
                   : TransitionVerdict::Conflict;
    }
    if (request.expected_lease) {
        if (!current_lease || current_lease->id() != request.expected_lease->id() || !current ||
            request.expected_lease->owner_scope() != request.owner_scope ||
            request.expected_lease->run_id() != run_id ||
            request.expected_lease->attempt() != current->run_record.continuation().attempt ||
            request.expected_lease->program_version_id() !=
                current->run_record.program_version_id() ||
            request.expected_lease->bundle_id() != current->run_record.bundle_id())
            return TransitionVerdict::Conflict;
    } else if (current_lease) {
        return TransitionVerdict::Conflict;
    }
    if (request.next_lease &&
        !does_program_execution_lease_bind(*request.next_lease, publication, request.expected_lease))
        return TransitionVerdict::Conflict;
    // A publication that carries a graph-safe-point capsule must be a valid graph safe point, whatever else it carries:
    // the capsule binds this run and owner. A capsule that names another run or owner, and a capsule on a publication
    // that is not a safe point, are refused. prepare_(vouched_)transition guarantees the evidence, the capsule and the
    // expected lease are present together, and the run is current (checked above).
    if (request.safe_point_evidence &&
        (!request.safe_point_capsule || !request.expected_lease || current == nullptr ||
         !is_valid_program_graph_safe_point_transition(current->run_record, current->journal_record, publication,
                                                       *request.safe_point_evidence, *request.safe_point_capsule,
                                                       *request.expected_lease)))
        return TransitionVerdict::Conflict;
    if (!current && publication.fork_source_lineage) {
        const auto fork = publication.run_record.fork_receipt();
        if (!fork ||
            fork->storage_schema_version() < ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION)
            return TransitionVerdict::Conflict;
    }

    if (!current) {
        if (!request.expected_journal_head.empty() || !valid_initial_publication(publication))
            return TransitionVerdict::Conflict;
    } else if (!valid_increment(reads, *current, publication, request.expected_journal_head,
                                request.safe_point_evidence, request.safe_point_capsule,
                                request.expected_lease)) {
        return TransitionVerdict::Conflict;
    }

    if (request.stored_history_vouched) {
        if (publication.context_publication) {
            auto tail_state = reads.latest_context_publication(run_id);
            if (!tail_state.intact) return TransitionVerdict::Conflict;
            std::vector<ProgramContextPublication> tail;
            if (tail_state.latest) {
                tail.push_back(std::move(*tail_state.latest));
            }
            if (!is_valid_program_context_history_append(tail, publication.context_publication))
                return TransitionVerdict::Conflict;
        }
    } else if (publication.context_publication || current) {
        const auto context_history = reads.context_history(run_id);
        if (!reads.context_history_is_intact(context_history.get()) ||
            !is_valid_program_context_history_append(context_history.get(),
                                                     publication.context_publication))
            return TransitionVerdict::Conflict;
    }
    if (!publication.child_synthesis_records.empty() &&
        !is_valid_program_child_synthesis_publication(
            reads.synthesis_heads(run_id).get(), current ? &current->run_record : nullptr,
            publication))
        return TransitionVerdict::Conflict;
    if (request.stored_history_vouched) {
        if (!publication.hook_outbox_entries.empty()) {
            const auto&                  head_run = current ? current->run_record : publication.run_record;
            std::set<std::string_view>   seen_invocations;
            std::vector<HookOutboxEntry> targeted_heads;
            targeted_heads.reserve(publication.hook_outbox_entries.size());
            for (const auto& entry : publication.hook_outbox_entries) {
                const std::string_view inv_id = entry.data().invocation.id();
                if (!seen_invocations.emplace(inv_id).second) continue;
                if (auto head = reads.hook_head_for_invocation(run_id, inv_id, head_run)) {
                    targeted_heads.push_back(std::move(*head));
                }
            }
            if (!is_valid_program_hook_history_append(targeted_heads, publication.hook_outbox_entries,
                                                      publication.run_record))
                return TransitionVerdict::Conflict;
        }
    } else if (!publication.hook_outbox_entries.empty() || current) {
        const auto hook_heads =
            reads.hook_heads(run_id, current ? current->run_record : publication.run_record);
        if (!is_valid_program_hook_history_append(hook_heads.get(), publication.hook_outbox_entries,
                                                  publication.run_record))
            return TransitionVerdict::Conflict;
    }

    if (!lineage_binds(reads, current, publication, request.next_lease, plan) ||
        !fork_source_binds(reads, current, publication) ||
        !replay_source_binds(reads, current, publication) ||
        !lineage_ledger_binds(reads, publication, &plan) ||
        !spend_keeps_children_funded(reads, current, publication, &plan))
        return TransitionVerdict::Conflict;
    return TransitionVerdict::Proceed;
}

inline TransitionVerdict validate_transition(const TransitionRequest&     request,
                                             const CurrentHead*           current,
                                             const ProgramExecutionLease* current_lease,
                                             TransitionReads&             reads,
                                             TransitionPlan&              plan) {
    const TransitionVerdict core =
        validate_transition_core(request, current, current_lease, reads, plan);
    if (core != TransitionVerdict::Proceed) return core;
    if (!relation_parts_bind(reads, request.owner_scope, current != nullptr, request.publication, plan))
        return TransitionVerdict::Conflict;
    return TransitionVerdict::Proceed;
}

}  // namespace neograph::program::detail::transition

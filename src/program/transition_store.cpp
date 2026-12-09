#include <neograph/program/transition_store.h>

#include "checked_transitions.h"
#include "command_publication_head.h"
#include "publication_queue.h"
#include "store_method_counters.h"
#include "../core/loop_handoff.h"
#include "lock_audit.h"

#include "canonical_json.h"
#include "node_retry_budget.h"
#include "record_v3_typed.h"
#include "transition_validator.h"

#include <neograph/async/host_loop.h>

#include <asio/associated_cancellation_slot.hpp>
#include <asio/associated_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/bind_executor.hpp>
#include <asio/cancellation_type.hpp>
#include <asio/error.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <thread>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
namespace neograph::program {
namespace {
constexpr std::string_view EFFECT_FORMAT      = "neograph-program-effect-outbox-entry",
                           PUBLICATION_FORMAT = "neograph-program-transition-publication";
using detail::transition::budget_is_empty;
using detail::transition::fork_allocation_fits;
void validate_context_publication(const ProgramContextPublication& context,
                                  const ProgramRunRecord&          run) {
    if (context.epoch.run_id() != run.run_id()) {
        throw std::invalid_argument("Program context epoch does not bind the run");
    }
    for (const auto& artifact : context.artifacts) {
        if (artifact.kind() == ContextArtifactKind::HookOutput) {
            throw std::invalid_argument("Program context publication cannot persist HookOutput");
        }
    }
    validate_context_assembly_receipt(context.assembly_receipt, context.epoch,
                                      context.artifacts);
}

bool valid_context_history_append(
    const std::vector<ProgramContextPublication>& old_context,
    const std::optional<ProgramContextPublication>& next_context) {
    if (!next_context) return true;
    const auto& epoch = next_context->epoch;
    if (old_context.empty()) return epoch.sequence() == 1 && !epoch.predecessor_id();
    const auto& previous = old_context.back().epoch;
    if (epoch.sequence() != previous.sequence() + 1 || !epoch.predecessor_id() ||
        *epoch.predecessor_id() != previous.id()) {
        return false;
    }
    // A claim to extend the predecessor's request prefix has to hold.
    try {
        verify_context_epoch_claim(epoch, next_context->artifacts, &previous,
                                   old_context.back().artifacts);
    } catch (const ContextStabilityError&) {
        return false;
    }
    return true;
}

bool hook_is_terminal(HookExecutionState state) noexcept {
    // ReconciliationRequired is an unresolved external-effect obligation, not
    // a final state: it may advance only through an explicit known receipt.
    return state == HookExecutionState::Succeeded || state == HookExecutionState::TimedOut ||
           state == HookExecutionState::Cancelled;
}

bool valid_hook_head_update(const HookOutboxEntry& previous,
                             const HookOutboxEntry& next) noexcept {
    try {
        const auto& old_data = previous.data();
        const auto& new_data = next.data();
        if (old_data.invocation.id() != new_data.invocation.id() ||
            old_data.invocation.serialize_canonical() != new_data.invocation.serialize_canonical() ||
            old_data.event.serialize_canonical() != new_data.event.serialize_canonical() ||
            old_data.max_attempts != new_data.max_attempts || old_data.deadline != new_data.deadline ||
            hook_is_terminal(old_data.state) || new_data.attempt_count < old_data.attempt_count ||
            new_data.fencing_token < old_data.fencing_token) return false;
        if (previous.id() == next.id()) return false;
        const auto transition = [&](HookExecutionState from, HookExecutionState to) {
            if (from == HookExecutionState::Triggered)
                return to == HookExecutionState::Pending || to == HookExecutionState::TimedOut ||
                       to == HookExecutionState::Cancelled;
            if (from == HookExecutionState::Pending)
                return to == HookExecutionState::Dispatched || to == HookExecutionState::TimedOut ||
                       to == HookExecutionState::Cancelled;
            if (from == HookExecutionState::Dispatched)
                return to == HookExecutionState::Succeeded || to == HookExecutionState::Failed ||
                       to == HookExecutionState::TimedOut ||
                       to == HookExecutionState::ReconciliationRequired ||
                       to == HookExecutionState::Cancelled;
            if (from == HookExecutionState::Failed)
                return to == HookExecutionState::Dispatched || to == HookExecutionState::TimedOut ||
                       to == HookExecutionState::Cancelled;
            return from == HookExecutionState::ReconciliationRequired &&
                   (to == HookExecutionState::Succeeded || to == HookExecutionState::Failed);
        };
        if (!transition(old_data.state, new_data.state)) return false;

        // A dispatch creates exactly one fenced attempt. Settlement and timeout
        // preserve that attempt; retry is the only later fence advance.
        if (new_data.state == HookExecutionState::Dispatched) {
            if (new_data.attempt_count != old_data.attempt_count + 1 ||
                new_data.fencing_token != old_data.fencing_token + 1) return false;
        } else if (new_data.attempt_count != old_data.attempt_count ||
                   new_data.fencing_token != old_data.fencing_token) {
            return false;
        }
        if (old_data.state == HookExecutionState::ReconciliationRequired &&
            (!new_data.receipt || !new_data.receipt->data().external_effect.outcome_known))
            return false;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool valid_hook_history_append(const std::vector<HookOutboxEntry>& old_entries,
                               const std::vector<HookOutboxEntry>& next_entries,
                               const ProgramRunRecord& run) {
    std::map<std::string, HookOutboxEntry, std::less<>> heads;
    for (const auto& entry : old_entries) {
        validate_program_hook_outbox_entry(entry, run);
        const auto [_, inserted] = heads.emplace(entry.data().invocation.id(), entry);
        if (!inserted) return false;
    }
    std::set<std::string, std::less<>> seen;
    for (const auto& entry : next_entries) {
        validate_program_hook_outbox_entry(entry, run);
        if (!seen.emplace(entry.data().invocation.id()).second) return false;
        const auto old = heads.find(entry.data().invocation.id());
        if (old != heads.end() && !valid_hook_head_update(old->second, entry)) return false;
    }
    return true;
}

bool fork_resume_binds_initial_target(const ForkCompatibilityReceipt& receipt,
                                      const ProgramRunRecord&         target) {
    if (receipt.storage_schema_version() < ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION) {
        return true;
    }
    if (!receipt.initial_resume_binding()) return false;
    if (const auto pending = target.pending_input()) {
        const auto result = pending->consumed_result();
        return pending->state() == ProgramPendingState::Consumed && result &&
               receipt.matches_initial_resume(pending->call_id(), *result);
    }
    if (const auto pending = target.pending_effect()) {
        const auto result = pending->reconciled_result();
        return pending->state() == ProgramPendingState::Consumed &&
               pending->reconciliation() == ProgramEffectReconciliation::Completed && result &&
               receipt.matches_initial_resume(pending->call_id(), *result);
    }
    return !receipt.initial_resume_binding()->target_pending_id;
}

std::string rs(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k) || !v[k].is_string())
        throw std::invalid_argument("Program transition field '" + k + "' must be a string");
    return v[k].get<std::string>();
}
std::uint64_t ru(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k) || !v[k].is_number_unsigned())
        throw std::invalid_argument("Program transition field '" + k + "' must be unsigned");
    return v[k].get<std::uint64_t>();
}
std::uint32_t r32(const json& v, std::string_view key) {
    auto n = ru(v, key);
    if (n > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("Program transition integer exceeds uint32 range");
    return static_cast<std::uint32_t>(n);
}
json rv(const json& v, std::string_view key) {
    std::string k(key);
    if (!v.contains(k))
        throw std::invalid_argument("Program transition requires field '" + k + "'");
    return v[k];
}
json nested(std::string bytes) {
    return detail::parse_json_strict(bytes);
}
void validate_pub(const ProgramTransitionPublication& publication, std::string_view owner) {
    // Child serializers validate their immutable identity and canonical body while
    // the publication compositor checks these cross-record invariants.
    const auto& run     = publication.run_record;
    const auto& journal = publication.journal_record;
    if (run.owner_scope() != owner || run.run_id() != journal.run_id ||
        run.program_version_id() != journal.program_version_id ||
        run.bundle_id() != journal.bundle_id || run.journal_head() != journal.id ||
        run.continuation() != journal.continuation ||
        run.remaining_budget() != journal.remaining_budget ||
        run.exact_checkpoint() != journal.core_checkpoint) {
        throw std::invalid_argument("Program snapshot and journal do not match");
    }
    if (run.logical_run_id() != run.run_id() &&
        (!publication.run_lineage ||
         (publication.run_generation && publication.run_generation->generation() == 1)))
        throw std::invalid_argument("Logical agent identity requires the exact lineage");
    if (publication.context_publication) {
        validate_context_publication(*publication.context_publication, run);
    }
    if (!valid_hook_history_append({}, publication.hook_outbox_entries, run)) {
        throw std::invalid_argument("Program hook outbox publication is invalid");
    }

    std::uint64_t previous_sequence = 0;
    for (const auto& event : publication.events) {
        if (event.run_id != run.run_id() || event.program_version_id != run.program_version_id() ||
            event.bundle_id != run.bundle_id() ||
            event.sequence <= previous_sequence) {
            throw std::invalid_argument("Program event does not bind snapshot");
        }
        previous_sequence = event.sequence;
    }
    if (!publication.events.empty() && publication.events.back().sequence != run.event_sequence()) {
        throw std::invalid_argument("Program event sequence mismatch");
    }
    if (!publication.events.empty()) {
        const auto& latest = publication.events.back();
        const bool snapshot_operation = latest.kind == ProgramEventKind::Started ||
                                        latest.kind == ProgramEventKind::Terminal;
        if (latest.attempt != run.continuation().attempt ||
            (snapshot_operation && latest.operation_id != run.continuation().operation_id)) {
            throw std::invalid_argument("Latest Program event does not bind snapshot");
        }
        if (latest.kind == ProgramEventKind::CheckpointPublished) {
            const auto& checkpoint = std::get<ProgramCheckpointEvent>(latest.payload).checkpoint;
            if (!run.exact_checkpoint() || checkpoint != *run.exact_checkpoint()) {
                throw std::invalid_argument("Program checkpoint event disagrees with run snapshot");
            }
        }
    }

    previous_sequence = 0;
    for (const auto& effect : publication.effects) {
        if (effect.sequence() <= previous_sequence ||
            effect.effect().operation_id().empty()) {
            throw std::invalid_argument("Program effect does not bind snapshot");
        }
        previous_sequence = effect.sequence();
    }
    std::set<std::string, std::less<>> effect_ids;
    for (const auto& effect : publication.effects) {
        if (!effect_ids.emplace(effect.effect().effect_id()).second) {
            throw std::invalid_argument("Program effect outbox contains a duplicate effect id");
        }
    }
    if (!publication.effects.empty() &&
        publication.effects.back().sequence() != run.effect_sequence()) {
        throw std::invalid_argument("Program effect sequence mismatch");
    }
    previous_sequence = 0;
    for (const auto& command : publication.commands) {
        if (command.bundle_id() != run.bundle_id() ||
            command.sequence() <= previous_sequence) {
            throw std::invalid_argument(
                "JavaScript command journal entry does not bind snapshot");
        }
        previous_sequence = command.sequence();
    }
    if (run.terminal_result() && !publication.events.empty() &&
        publication.events.back().kind == ProgramEventKind::Terminal &&
        std::get<ProgramTerminalEvent>(publication.events.back().payload).status !=
            run.terminal_result()->status()) {
        throw std::invalid_argument("Terminal event/result mismatch");
    }
    if (publication.migration_plan) {
        const auto& plan = *publication.migration_plan;
        const auto fork = run.fork_receipt();
        const auto graph_migration = publication.run_generation
                                         ? publication.run_generation->graph_migration_receipt()
                                         : std::nullopt;
        const bool binds_fork = fork &&
            plan.source_version_id() == fork->source_program_version_id();
        const bool binds_graph_migration = graph_migration &&
            plan.id() == graph_migration->migration_plan_id() &&
            plan.source_version_id() ==
                graph_migration->capsule().source_program_version_id();
        const bool inherits_graph_migration = !fork && !graph_migration &&
            publication.run_lineage && !publication.run_generation;
        if (plan.owner_scope() != owner ||
            plan.target_version_id() != run.program_version_id() ||
            !plan.is_compatible() ||
            (!binds_fork && !binds_graph_migration && !inherits_graph_migration)) {
            throw std::invalid_argument(
                "Program migration publication requires a compatible transition receipt");
        }
    } else if (publication.run_generation &&
               publication.run_generation->graph_migration_receipt()) {
        throw std::invalid_argument(
            "Program Graph migration publication requires its admitted plan");
    }
    if (publication.run_generation && !publication.run_lineage) {
        throw std::invalid_argument("Program generation publication requires a lineage head");
    }
    if (publication.run_lineage) {
        const auto& lineage = *publication.run_lineage;
        if (lineage.owner_scope() != owner ||
            lineage.active_run_record_id() != run.id() ||
            lineage.active_journal_head() != journal.id ||
            lineage.remaining_budget() != journal.remaining_budget ||
            lineage.inflight_reservation() != journal.inflight_reservation) {
            throw std::invalid_argument("Program lineage head does not bind the transition");
        }
        if (publication.run_generation) {
            const auto& generation = *publication.run_generation;
            if (generation.generation() > 1 && !generation.replacement_receipt() &&
                !generation.graph_migration_receipt()) {
                throw std::invalid_argument(
                    "Program successor generation requires an admitted transition receipt");
            }
            if (generation.owner_scope() != owner ||
                generation.lineage_id() != lineage.lineage_id() ||
                generation.run_id() != run.run_id() ||
                generation.program_version_id() != run.program_version_id() ||
                generation.bundle_id() != run.bundle_id() ||
                generation.initial_run_record_id() != run.id() ||
                generation.initial_journal_head() != journal.id ||
                generation.id() != lineage.active_generation_id() ||
                generation.child_depth() != run.child_depth()) {
                throw std::invalid_argument("Program generation does not bind the transition");
            }
        }
    }

    if (publication.fork_source_lineage) {
        const auto fork = run.fork_receipt();
        if (!fork || !fork_resume_binds_initial_target(*fork, run) || !publication.run_lineage ||
            !publication.run_generation || publication.run_generation->generation() != 1 ||
            !budget_is_empty(journal.inflight_reservation) ||
            publication.fork_source_lineage->owner_scope() != owner ||
            publication.fork_source_lineage->lineage_id() ==
                publication.run_lineage->lineage_id()) {
            throw std::invalid_argument("Program fork source debit does not bind the target");
        }
    }
    if (publication.recorded_replay_source.has_value() !=
        publication.recorded_replay_source_lineage.has_value())
        throw std::invalid_argument("Recorded replay requires its exact source debit receipt");
    if (publication.recorded_replay_source) {
        const auto& source = *publication.recorded_replay_source;
        detail::validate_token(source.run_id, "Recorded replay source run");
        if (!detail::is_sha256_identity(source.run_record_id) ||
            !detail::is_sha256_identity(source.journal_head) ||
            !detail::is_sha256_identity(source.lineage_head_id) ||
            publication.fork_source_lineage || run.fork_receipt() ||
            !run.recorded_binding_set_fingerprint() || !publication.run_lineage ||
            !publication.run_generation || publication.run_generation->generation() != 1 ||
            journal.sequence != 1 || !journal.previous_id.empty() ||
            !budget_is_empty(journal.inflight_reservation) ||
            publication.recorded_replay_source_lineage->owner_scope() != owner ||
            publication.recorded_replay_source_lineage->lineage_id() ==
                publication.run_lineage->lineage_id())
            throw std::invalid_argument("Recorded replay source debit does not bind its initial target");
    }
    if (publication.child_relations) {
        const auto& part = *publication.child_relations;
        if (!part.expected_epoch && !part.spawn && !part.completion)
            throw std::invalid_argument("Program child relation part must name something");
        if (part.spawn && part.completion)
            throw std::invalid_argument("A publication carries a child spawn or a child completion, not both");
        if ((part.spawn && (part.spawn->parent_run_id == run.logical_run_id() ||
                            part.spawn->parent_run_id == part.spawn->child.child_run_id)) ||
            (part.completion && (part.completion->parent_run_id == run.logical_run_id() ||
                                 part.completion->parent_run_id == part.completion->child.child_run_id)))
            throw std::invalid_argument("Program child relation cannot name the run itself as its parent");
        if (part.spawn) {
            const auto& spawn = *part.spawn;
            if (journal.sequence != 1 || !journal.previous_id.empty() || spawn.parent_fence == 0 ||
                spawn.child.child_run_id != run.run_id() ||
                run.invocation().parent_run_id != spawn.parent_run_id ||
                (spawn.child.state != ProgramChildState::Publishing &&
                 spawn.child.state != ProgramChildState::Dispatched) ||
                spawn.child.terminal_result || spawn.child.terminal_generation != 0)
                throw std::invalid_argument("Program child spawn does not bind the child's first publication");
        }
        if (part.completion) {
            const auto& completion = *part.completion;
            const auto  terminal   = run.terminal_result();
            const bool  replaced   = run.logical_run_id() != run.run_id();
            if (!terminal || completion.child_fence == 0 || completion.child_fence != run.continuation().fence ||
                completion.child.child_run_id != run.logical_run_id() ||
                run.invocation().parent_run_id != completion.parent_run_id ||
                !completion.child.terminal_result ||
                completion.child.terminal_result->id() != terminal->id() ||
                completion.child.state != detail::transition::relation_state_for_result(terminal->status()) ||
                (completion.child.terminal_generation != 0) != replaced)
                throw std::invalid_argument(
                    "Program child completion does not bind the child's terminal publication");
        }
    }
}

// Stops the assembly as soon as the text outgrows the byte limit of a JSON document; publication_bytes checks the whole
// text against the parser's limits when it is assembled.
void append_publication_bytes(std::string& out, std::string_view bytes) {
    if (bytes.size() > neograph::detail::MAX_JSON_BYTES - out.size()) {
        throw neograph::detail::JsonLimitExceeded(neograph::detail::JsonLimit::Bytes,
                                                  "Program JSON exceeds the 16 MiB materialized limit");
    }
    out.append(bytes);
}

void append_relation_part_canonical(std::string& out, const ProgramChildRelationPart& part) {
    append_publication_bytes(out, "{");
    bool first = true;
    const auto comma = [&] {
        if (!first) append_publication_bytes(out, ",");
        first = false;
    };
    if (part.completion) {
        comma();
        append_publication_bytes(out, "\"completion\":{\"child\":");
        append_publication_bytes(out, serialize_program_child_record(part.completion->child));
        append_publication_bytes(out, ",\"child_fence\":");
        append_publication_bytes(out, std::to_string(part.completion->child_fence));
        if (part.completion->expected_row_version) {
            append_publication_bytes(out, ",\"expected_row_version\":");
            append_publication_bytes(
                out, std::to_string(*part.completion->expected_row_version));
        }
        append_publication_bytes(out, ",\"parent_run_id\":");
        (void)neograph::detail::canonical_json_append_string(
            out, part.completion->parent_run_id, out.size());
        append_publication_bytes(out, "}");
    }
    if (part.expected_epoch) {
        comma();
        append_publication_bytes(out, "\"expected_epoch\":");
        append_publication_bytes(out, std::to_string(*part.expected_epoch));
    }
    if (part.spawn) {
        comma();
        append_publication_bytes(out, "\"spawn\":{\"child\":");
        append_publication_bytes(out, serialize_program_child_record(part.spawn->child));
        append_publication_bytes(out, ",\"parent_fence\":");
        append_publication_bytes(out, std::to_string(part.spawn->parent_fence));
        append_publication_bytes(out, ",\"parent_run_id\":");
        (void)neograph::detail::canonical_json_append_string(
            out, part.spawn->parent_run_id, out.size());
        append_publication_bytes(out, "}");
    }
    append_publication_bytes(out, "}");
}

ProgramChildRelationPart parse_relation_part(const json& v) {
    if (!v.is_object()) throw std::invalid_argument("Program child relation part must be an object");
    detail::reject_unknown_fields(v, "Program child relation part",
                                  {"expected_epoch", "spawn", "completion"});
    ProgramChildRelationPart part;
    if (v.contains("expected_epoch")) part.expected_epoch = ru(v, "expected_epoch");
    if (v.contains("spawn")) {
        const auto& spawn = v.at("spawn");
        if (!spawn.is_object()) throw std::invalid_argument("Program child relation spawn must be an object");
        detail::reject_unknown_fields(spawn, "Program child relation spawn",
                                      {"parent_run_id", "parent_fence", "child"});
        part.spawn = ProgramChildRelationSpawn{
            rs(spawn, "parent_run_id"), ru(spawn, "parent_fence"),
            parse_program_child_record(detail::canonical_json_bytes(rv(spawn, "child")))};
    }
    if (v.contains("completion")) {
        const auto& completion = v.at("completion");
        if (!completion.is_object())
            throw std::invalid_argument("Program child relation completion must be an object");
        detail::reject_unknown_fields(completion, "Program child relation completion",
                                      {"parent_run_id", "child_fence", "child", "expected_row_version"});
        ProgramChildRelationCompletion value;
        value.parent_run_id = rs(completion, "parent_run_id");
        value.child_fence   = ru(completion, "child_fence");
        if (completion.contains("expected_row_version"))
            value.expected_row_version = ru(completion, "expected_row_version");
        value.child = parse_program_child_record(detail::canonical_json_bytes(rv(completion, "child")));
        part.completion = std::move(value);
    }
    if (!part.expected_epoch && !part.spawn && !part.completion)
        throw std::invalid_argument("Program child relation part must name something");
    return part;
}

// The canonical text of `publication`, with its measure, taken by the walk that checks the text against the limits.
std::pair<std::string, neograph::detail::CanonicalTextMeasure> publication_bytes_measured(
    const ProgramTransitionPublication& publication) {
    std::string bytes;
    bytes.reserve(4096);

    append_publication_bytes(bytes, "{");
    if (publication.child_relations) {
        append_publication_bytes(bytes, "\"child_relations\":");
        append_relation_part_canonical(bytes, *publication.child_relations);
        append_publication_bytes(bytes, ",");
    }
    if (!publication.child_synthesis_records.empty()) {
        append_publication_bytes(bytes, "\"child_synthesis_records\":[");
        for (std::size_t i = 0; i < publication.child_synthesis_records.size(); ++i) {
            if (i) append_publication_bytes(bytes, ",");
            append_publication_bytes(
                bytes, detail::ProgramChildSynthesisRecordAccess::canonical_bytes(
                           publication.child_synthesis_records[i]));
        }
        append_publication_bytes(bytes, "],");
    }
    append_publication_bytes(bytes, "\"commands\":[");
    for (std::size_t index = 0; index < publication.commands.size(); ++index) {
        if (index != 0) append_publication_bytes(bytes, ",");
        append_publication_bytes(
            bytes, detail::CommandJournalEntryAccess::canonical_bytes(publication.commands[index]));
    }

    append_publication_bytes(bytes, "],\"context_publication\":");
    if (publication.context_publication) {
        const auto& context = *publication.context_publication;
        append_publication_bytes(bytes, "{\"artifacts\":[");
        for (std::size_t index = 0; index < context.artifacts.size(); ++index) {
            if (index != 0) append_publication_bytes(bytes, ",");
            append_publication_bytes(bytes, context.artifacts[index].serialize_canonical());
        }
        append_publication_bytes(bytes, "],\"assembly_receipt\":");
        append_publication_bytes(bytes, context.assembly_receipt.serialize_canonical());
        append_publication_bytes(bytes, ",\"epoch\":");
        append_publication_bytes(bytes, context.epoch.serialize_canonical());
        append_publication_bytes(bytes, "}");
    } else {
        append_publication_bytes(bytes, "null");
    }

    append_publication_bytes(bytes, ",\"effects\":[");
    for (std::size_t index = 0; index < publication.effects.size(); ++index) {
        if (index != 0) append_publication_bytes(bytes, ",");
        append_publication_bytes(
            bytes, detail::ProgramEffectOutboxEntryAccess::canonical_bytes(publication.effects[index]));
    }

    append_publication_bytes(bytes,
                             "],\"events\":[");
    for (std::size_t index = 0; index < publication.events.size(); ++index) {
        if (index != 0) append_publication_bytes(bytes, ",");
        append_publication_bytes(bytes, publication.events[index].serialize_canonical());
    }

    append_publication_bytes(bytes, "]");
    if (publication.fork_source_lineage) {
        append_publication_bytes(bytes, ",\"fork_source_lineage\":");
        append_publication_bytes(
            bytes, detail::RunLineageAccess::canonical_bytes(*publication.fork_source_lineage));
    }
    append_publication_bytes(bytes, ",\"format\":\"neograph-program-transition-publication\"");
    append_publication_bytes(bytes, ",\"hook_outbox_entries\":[");
    for (std::size_t index = 0; index < publication.hook_outbox_entries.size(); ++index) {
        if (index != 0) append_publication_bytes(bytes, ",");
        append_publication_bytes(bytes,
                                 publication.hook_outbox_entries[index].serialize_canonical());
    }
    append_publication_bytes(bytes, "],\"journal_record\":");
    append_publication_bytes(bytes, publication.journal_record.serialize_canonical());
    append_publication_bytes(bytes, ",\"migration_plan\":");
    if (publication.migration_plan) {
        append_publication_bytes(bytes, publication.migration_plan->serialize_canonical());
    } else {
        append_publication_bytes(bytes, "null");
    }
    if (publication.recorded_replay_source) {
        const auto& source = *publication.recorded_replay_source;
        append_publication_bytes(bytes, ",\"recorded_replay_source\":");
        append_publication_bytes(bytes, detail::canonical_json_bytes(json{
            {"run_id", source.run_id}, {"run_record_id", source.run_record_id},
            {"journal_head", source.journal_head}, {"lineage_head_id", source.lineage_head_id}}));
        append_publication_bytes(bytes, ",\"recorded_replay_source_lineage\":");
        append_publication_bytes(
            bytes, detail::RunLineageAccess::canonical_bytes(*publication.recorded_replay_source_lineage));
    }
    if (publication.run_lineage) {
        append_publication_bytes(bytes, ",\"run_generation\":");
        if (publication.run_generation) {
            append_publication_bytes(
                bytes, detail::RunGenerationAccess::canonical_bytes(*publication.run_generation));
        } else {
            append_publication_bytes(bytes, "null");
        }
        append_publication_bytes(bytes, ",\"run_lineage\":");
        append_publication_bytes(
            bytes, detail::RunLineageAccess::canonical_bytes(*publication.run_lineage));
    }
    append_publication_bytes(bytes, ",\"run_record\":");
    append_publication_bytes(bytes, detail::RunRecordAccess::canonical_bytes(publication.run_record));
    // Each version is written only by the publications that need it; version 8 adds the child relation part.
    append_publication_bytes(bytes, publication.child_relations
        ? ",\"storage_schema_version\":8}"
        : publication.recorded_replay_source
        ? ",\"storage_schema_version\":7}"
        : publication.child_synthesis_records.empty()
            ? ",\"storage_schema_version\":5}" : ",\"storage_schema_version\":6}");
    // Each part was checked on its own when it was written; the parts nest one or more levels inside this text and are
    // charged together, so the text is checked as the parser reads it: a publication the writer accepts parses back.
    const auto measure = neograph::detail::canonical_json_text_measure(bytes);
    return {std::move(bytes), measure};
}

std::string publication_bytes(const ProgramTransitionPublication& publication) {
    return publication_bytes_measured(publication).first;
}
}  // namespace
bool is_valid_program_recorded_replay_allocation(
    const ProgramTransitionPublication& publication,
    const ProgramRunLineage& previous,
    const ProgramRunRecord& source) {
    if (!publication.recorded_replay_source || !publication.recorded_replay_source_lineage)
        return false;
    const auto& receipt = *publication.recorded_replay_source;
    const auto& target = publication.run_record;
    const auto terminal = source.terminal_result();
    return receipt.run_id == source.run_id() && receipt.run_record_id == source.id() &&
        receipt.journal_head == source.journal_head() && receipt.lineage_head_id == previous.id() &&
        previous.active_run_record_id() == source.id() &&
        previous.active_journal_head() == source.journal_head() &&
        source.owner_scope() == target.owner_scope() && source.run_id() != target.run_id() &&
        source.program_version_id() == target.program_version_id() &&
        source.bundle_id() == target.bundle_id() &&
        source.binding_fingerprint() == target.binding_fingerprint() &&
        source.invocation().input == target.invocation().input &&
        source.invocation().budget == target.invocation().budget &&
        source.child_depth() == 0 && target.child_depth() == 0 &&
        source.invocation().parent_run_id.empty() && target.invocation().parent_run_id.empty() &&
        previous.committed_descendant_budget() == RunBudget{} &&
        previous.inflight_reservation() == RunBudget{} &&
        terminal && terminal->provider_budget_authority().has_value() &&
        terminal->status() != ProgramTerminalStatus::Interrupted &&
        terminal->status() != ProgramTerminalStatus::AmbiguousEffect &&
        target.recorded_binding_set_fingerprint().has_value() &&
        is_valid_program_run_lineage_transition(
            previous, *publication.recorded_replay_source_lineage) &&
        fork_allocation_fits(previous, *publication.recorded_replay_source_lineage,
                             publication.journal_record.remaining_budget);
}
bool does_program_child_generation_result_bind(const ProgramRunRecord&     parent,
                                               const ProgramChildRecord&   child,
                                               const ProgramRunGeneration& generation,
                                               const ProgramRunLineage&    lineage,
                                               const ProgramRunRecord&     result_run) noexcept {
    return does_program_child_generation_result_bind(parent.owner_scope(), parent.logical_run_id(), child,
                                                     generation, lineage, result_run);
}

bool does_program_child_generation_result_bind(std::string_view            parent_owner_scope,
                                               std::string_view            parent_logical_run_id,
                                               const ProgramChildRecord&   child,
                                               const ProgramRunGeneration& generation,
                                               const ProgramRunLineage&    lineage,
                                               const ProgramRunRecord&     result_run) noexcept {
    return child.terminal_result && result_run.terminal_result() &&
           parent_owner_scope == result_run.owner_scope() &&
           child.invocation.parent_run_id == parent_logical_run_id &&
           lineage.root_run_id() == child.child_run_id &&
           child.terminal_generation == generation.generation() && child.terminal_generation >= 2 &&
           generation.replacement_receipt().has_value() &&
           does_program_run_generation_bind(generation, lineage, result_run) &&
           result_run.invocation().parent_run_id == parent_logical_run_id &&
           result_run.child_depth() == child.invocation.child_depth &&
           child.terminal_result->id() == result_run.terminal_result()->id();
}

struct ProgramEffectOutboxEntry::Impl {
    Impl(std::uint64_t s, ProgramPendingEffect e) : sequence(s), effect(std::move(e)) {
        const std::string effect_bytes = effect.serialize_canonical();
        const std::string format_json =
            detail::canonical_json_bytes(json(std::string(EFFECT_FORMAT)));
        const std::string seq_str = std::to_string(sequence);
        const std::string ver_str = std::to_string(STORAGE_SCHEMA_VERSION);
        std::string       id_payload;
        id_payload.reserve(64 + effect_bytes.size() + format_json.size() + seq_str.size() +
                           ver_str.size());
        id_payload.append("{\"effect\":");
        id_payload.append(effect_bytes);
        id_payload.append(",\"format\":");
        id_payload.append(format_json);
        const std::size_t id_insert_pos = id_payload.size();
        id_payload.append(",\"sequence\":");
        id_payload.append(seq_str);
        id_payload.append(",\"storage_schema_version\":");
        id_payload.append(ver_str);
        id_payload.push_back('}');
        id = detail::sha256_identity("program-effect-outbox-entry/v1", id_payload);
        canonical_bytes.reserve(id_payload.size() + 8 + id.size());
        canonical_bytes.append(id_payload, 0, id_insert_pos);
        canonical_bytes.append(",\"id\":");
        canonical_bytes.append(detail::canonical_json_bytes(json(id)));
        canonical_bytes.append(id_payload, id_insert_pos, id_payload.size() - id_insert_pos);
        neograph::detail::validate_canonical_json_text_limits(canonical_bytes);
    }
    std::uint64_t        sequence;
    ProgramPendingEffect effect;
    std::string          id;
    std::string          canonical_bytes;
};
ProgramEffectOutboxEntry::ProgramEffectOutboxEntry(std::uint64_t s, ProgramPendingEffect e)
    : ProgramEffectOutboxEntry(std::make_shared<const Impl>(s, std::move(e))) {
    if (!s) throw std::invalid_argument("Program effect outbox sequence must be positive");
}
ProgramEffectOutboxEntry::ProgramEffectOutboxEntry(std::shared_ptr<const Impl> p)
    : impl_(std::move(p)) {}
std::uint64_t ProgramEffectOutboxEntry::sequence() const noexcept {
    return impl_->sequence;
}
const ProgramPendingEffect& ProgramEffectOutboxEntry::effect() const noexcept {
    return impl_->effect;
}
const std::string& ProgramEffectOutboxEntry::id() const noexcept {
    return impl_->id;
}
std::string ProgramEffectOutboxEntry::serialize_canonical() const {
    if (!impl_->sequence) throw std::invalid_argument("Program effect sequence must be positive");
    return impl_->canonical_bytes;
}
ProgramEffectOutboxEntry ProgramEffectOutboxEntry::parse_json(const json& v) {
    if (!v.is_object() || rs(v, "format") != EFFECT_FORMAT)
        throw std::invalid_argument("Stored Program effect outbox has unknown format");
    detail::reject_unknown_fields(v, "Stored Program effect outbox",
                                  {"format", "storage_schema_version", "id", "sequence", "effect"});
    const auto schema_version = r32(v, "storage_schema_version");
    if (schema_version < MIN_STORAGE_SCHEMA_VERSION || schema_version > STORAGE_SCHEMA_VERSION)
        throw std::invalid_argument("Stored Program effect schema unsupported");
    auto out = ProgramEffectOutboxEntry(
        ru(v, "sequence"),
        detail::ProgramPendingAccess::parse_effect_json(rv(v, "effect")));
    if (out.id() != rs(v, "id")) throw std::invalid_argument("Stored Program effect id mismatch");
    return out;
}
ProgramEffectOutboxEntry ProgramEffectOutboxEntry::parse(std::string_view bytes) {
    return parse_json(detail::parse_json_strict(bytes));
}
ProgramEffectOutboxEntry detail::ProgramEffectOutboxEntryAccess::parse_json(const json& value) {
    return ProgramEffectOutboxEntry::parse_json(value);
}
std::string_view detail::ProgramEffectOutboxEntryAccess::canonical_bytes(
    const ProgramEffectOutboxEntry& entry) {
    if (!entry.impl_->sequence) throw std::invalid_argument("Program effect sequence must be positive");
    return entry.impl_->canonical_bytes;
}
std::string ProgramTransitionPublication::serialize_canonical() const {
    validate_pub(*this, run_record.owner_scope());
    return publication_bytes(*this);
}
ProgramTransitionPublication ProgramTransitionPublication::parse(std::string_view bytes) {
    return parse_json(detail::parse_json_strict(bytes));
}
ProgramTransitionPublication ProgramTransitionPublication::parse_json(const json& v) {
    if (!v.is_object() || rs(v, "format") != PUBLICATION_FORMAT)
        throw std::invalid_argument("Stored Program publication has unknown format");
    const auto schema_version = r32(v, "storage_schema_version");
    if (schema_version < MIN_STORAGE_SCHEMA_VERSION || schema_version > STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored Program publication schema unsupported");
    }
    if (schema_version == MIN_STORAGE_SCHEMA_VERSION) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan"});
    } else if (schema_version == 2) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
              "effects", "commands", "migration_plan", "run_generation", "run_lineage"});
    } else if (schema_version == 3) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
              "fork_source_lineage"});
    } else if (schema_version == 4) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
              "fork_source_lineage", "context_publication"});
    } else if (schema_version == 5) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
             "fork_source_lineage", "context_publication", "hook_outbox_entries"});
    } else if (schema_version == 6) {
        detail::reject_unknown_fields(
            v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
             "fork_source_lineage", "context_publication", "hook_outbox_entries",
             "child_synthesis_records"});
    } else if (schema_version == 7) {
        detail::reject_unknown_fields(v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
             "fork_source_lineage", "context_publication", "hook_outbox_entries",
             "child_synthesis_records", "recorded_replay_source", "recorded_replay_source_lineage"});
    } else {
        detail::reject_unknown_fields(v, "Stored Program publication",
            {"format", "storage_schema_version", "run_record", "journal_record", "events",
             "effects", "commands", "migration_plan", "run_generation", "run_lineage",
             "fork_source_lineage", "context_publication", "hook_outbox_entries",
             "child_synthesis_records", "recorded_replay_source", "recorded_replay_source_lineage",
             "child_relations"});
    }
    auto run = ProgramRunRecord::parse(detail::canonical_json_bytes(rv(v, "run_record")));
    auto journal =
        ProgramJournalRecord::parse(detail::canonical_json_bytes(rv(v, "journal_record")));
    std::vector<ProgramEvent> events;
    auto                      ev = rv(v, "events");
    if (!ev.is_array()) throw std::invalid_argument("Program events must be array");
    for (const auto& e : ev)
        events.push_back(ProgramEvent::parse(detail::canonical_json_bytes(e)));
    std::vector<ProgramEffectOutboxEntry> effects;
    auto                                  fx = rv(v, "effects");
    if (!fx.is_array()) throw std::invalid_argument("Program effects must be array");
    for (const auto& e : fx)
        effects.push_back(ProgramEffectOutboxEntry::parse(detail::canonical_json_bytes(e)));
    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
    {
        const auto& encoded_commands = rv(v, "commands");
        if (!encoded_commands.is_array())
            throw std::invalid_argument("Program command journal must be array");
        for (const auto& entry : encoded_commands) {
            commands.push_back(ProgramJavaScriptCommandJournalEntry::parse(
                detail::canonical_json_bytes(entry)));
        }
    }
    std::optional<MigrationPlan> migration_plan;
    {
        const auto& plan = rv(v, "migration_plan");
        if (!plan.is_null()) migration_plan = MigrationPlan::parse(detail::canonical_json_bytes(plan));
    }
    std::optional<ProgramRunGeneration> run_generation;
    std::optional<ProgramRunLineage>    run_lineage;
    if (schema_version == 2 || schema_version == 3 ||
        (schema_version >= 4 && v.contains("run_lineage"))) {
        const auto& encoded_generation = rv(v, "run_generation");
        if (!encoded_generation.is_null()) {
            run_generation = ProgramRunGeneration::parse(
                detail::canonical_json_bytes(encoded_generation));
        }
        const auto& encoded_lineage = rv(v, "run_lineage");
        if (encoded_lineage.is_null())
            throw std::invalid_argument("Stored Program publication requires a lineage head");
        run_lineage = ProgramRunLineage::parse(detail::canonical_json_bytes(encoded_lineage));
    }
    std::optional<ProgramRunLineage> fork_source_lineage;
    if (schema_version == 3) {
        const auto& encoded_source = rv(v, "fork_source_lineage");
        if (encoded_source.is_null())
            throw std::invalid_argument("Stored Program fork publication requires a source debit");
        fork_source_lineage =
            ProgramRunLineage::parse(detail::canonical_json_bytes(encoded_source));
    } else if (schema_version >= 4 && v.contains("fork_source_lineage")) {
        const auto& encoded_source = rv(v, "fork_source_lineage");
        if (encoded_source.is_null()) {
            throw std::invalid_argument("Stored Program fork source debit must be non-null");
        }
        fork_source_lineage =
            ProgramRunLineage::parse(detail::canonical_json_bytes(encoded_source));
    }
    std::optional<ProgramContextPublication> context_publication;
    if (schema_version >= 4) {
        const auto& encoded_context = rv(v, "context_publication");
        if (!encoded_context.is_null()) {
            if (!encoded_context.is_object()) {
                throw std::invalid_argument("Program context publication must be object or null");
            }
            detail::reject_unknown_fields(encoded_context, "Stored Program context publication",
                                          {"epoch", "artifacts", "assembly_receipt"});
            const auto epoch = ContextEpoch::parse(
                detail::canonical_json_bytes(rv(encoded_context, "epoch")));
            const auto& encoded_artifacts = rv(encoded_context, "artifacts");
            if (!encoded_artifacts.is_array()) {
                throw std::invalid_argument("Program context artifacts must be array");
            }
            std::vector<ContextArtifact> artifacts;
            artifacts.reserve(encoded_artifacts.size());
            for (const auto& artifact : encoded_artifacts) {
                artifacts.push_back(ContextArtifact::parse(detail::canonical_json_bytes(artifact)));
            }
            auto receipt = ContextAssemblyReceipt::parse(
                detail::canonical_json_bytes(rv(encoded_context, "assembly_receipt")), epoch,
                artifacts);
            context_publication = ProgramContextPublication{
                epoch, std::move(artifacts), std::move(receipt)};
        }
    }
    std::vector<HookOutboxEntry> hook_outbox_entries;
    if (schema_version >= 5) {
        const auto& encoded_hooks = rv(v, "hook_outbox_entries");
        if (!encoded_hooks.is_array()) throw std::invalid_argument("Program hook outbox must be array");
        for (const auto& entry : encoded_hooks)
            hook_outbox_entries.push_back(HookOutboxEntry::parse(detail::canonical_json_bytes(entry)));
    }
    ProgramTransitionPublication out{std::move(run), std::move(journal), std::move(events),
                                        std::move(effects), std::move(migration_plan),
                                        std::move(commands), std::move(run_generation),
                                        std::move(run_lineage), std::move(fork_source_lineage),
                                         std::move(context_publication), std::move(hook_outbox_entries)};
    if (schema_version == 6 || v.contains("child_synthesis_records")) {
        const auto& entries = rv(v, "child_synthesis_records");
        if (!entries.is_array() || entries.size() != 1)
            throw std::invalid_argument("Program synthesis publication requires one record");
        for (const auto& entry : entries)
            out.child_synthesis_records.push_back(
                ProgramChildSynthesisRecord::parse(detail::canonical_json_bytes(entry)));
    }
    if (schema_version == 8) {
        out.child_relations = parse_relation_part(rv(v, "child_relations"));
    }
    if (schema_version == 7 || (schema_version == 8 && v.contains("recorded_replay_source"))) {
        const auto& source = rv(v, "recorded_replay_source");
        if (!source.is_object())
            throw std::invalid_argument("Recorded replay source receipt must be an object");
        detail::reject_unknown_fields(source, "Recorded replay source receipt",
                                      {"run_id", "run_record_id", "journal_head", "lineage_head_id"});
        out.recorded_replay_source = ProgramRecordedReplaySource{
            rs(source, "run_id"), rs(source, "run_record_id"),
            rs(source, "journal_head"), rs(source, "lineage_head_id")};
        out.recorded_replay_source_lineage = ProgramRunLineage::parse(
            detail::canonical_json_bytes(rv(v, "recorded_replay_source_lineage")));
    }
    return seal_parsed(std::move(out));
}
ProgramTransitionPublication ProgramTransitionPublication::seal_parsed(
    ProgramTransitionPublication publication) {
    validate_pub(publication, publication.run_record.owner_scope());
    return publication;
}
detail::TransitionPublicationAccess::TextMeasure detail::TransitionPublicationAccess::measure(
    const ProgramTransitionPublication& publication) {
    validate_pub(publication, publication.run_record.owner_scope());
    const auto measure = publication_bytes_measured(publication).second;
    return TextMeasure{measure.charge, measure.depth};
}

ProgramTransitionPublication detail::TransitionPublicationAccess::parse_json(const json& value) {
    return ProgramTransitionPublication::parse_json(value);
}
ProgramTransitionPublication detail::TransitionPublicationAccess::seal_parsed(
    ProgramTransitionPublication publication) {
    return ProgramTransitionPublication::seal_parsed(std::move(publication));
}
std::vector<ProgramJavaScriptCommandJournalEntry> SyncProgramTransitionStore::load_javascript_commands_sync(
    std::string_view, std::string_view, std::uint64_t) const {
    throw std::runtime_error(
        "ProgramTransitionStore does not support durable JavaScript command-history reads");
}

std::optional<ProgramRunPublicationHead> SyncProgramTransitionStore::load_run_publication_head_sync(
    std::string_view owner, std::string_view run_id) const {
    for (int retry = 0; retry < 3; ++retry) {
        auto run = load_sync(owner, run_id);
        if (!run) return std::nullopt;
        auto journal = latest_sync(owner, run_id);
        const auto after = load_sync(owner, run_id);
        if (!after) return std::nullopt;
        if (after->id() != run->id()) continue;
        if (!journal) return std::nullopt;
        detail::validate_run_publication_head(*run, *journal, owner, run_id);
        return ProgramRunPublicationHead{std::move(*run), std::move(*journal)};
    }
    return std::nullopt;
}

std::optional<ProgramCommandPublicationHead> SyncProgramTransitionStore::load_command_publication_head_sync(
    std::string_view owner, std::string_view run_id) const {
    const auto run = load_sync(owner, run_id);
    if (!run) return std::nullopt;
    const auto journal = latest_sync(owner, run_id);
    if (!journal || run->journal_head() != journal->id) return std::nullopt;
    const auto commands = load_javascript_commands_sync(owner, run_id);
    const auto after = load_sync(owner, run_id);
    if (!after || after->id() != run->id()) return std::nullopt;
    ProgramCommandPublicationHead head{
        *run, *journal, commands.empty() ? std::nullopt
                                        : std::optional<ProgramJavaScriptCommandJournalEntry>(commands.back())};
    detail::validate_command_publication_head(head, owner, run_id);
    return head;
}

std::vector<ProgramContextPublication> SyncProgramTransitionStore::load_context_publications_sync(
    std::string_view, std::string_view, std::uint64_t) const {
    throw std::runtime_error(
        "ProgramTransitionStore does not support durable context-publication reads");
}

std::vector<ProgramChildSynthesisRecord> SyncProgramTransitionStore::load_child_syntheses_sync(
    std::string_view, std::string_view) const {
    throw std::runtime_error(
        "ProgramTransitionStore does not support durable child synthesis reads");
}

std::vector<HookOutboxEntry> SyncProgramTransitionStore::load_hook_outbox_entries_sync(
    std::string_view, std::string_view) const {
    throw std::runtime_error(
        "ProgramTransitionStore does not support durable hook-outbox reads");
}

void validate_program_context_publication(const ProgramContextPublication& context,
                                          const ProgramRunRecord& run) {
    validate_context_publication(context, run);
}

bool is_valid_program_context_history_append(
    const std::vector<ProgramContextPublication>& old_context,
    const std::optional<ProgramContextPublication>& next_context) {
    return valid_context_history_append(old_context, next_context);
}

void validate_program_hook_outbox_entry(const HookOutboxEntry& entry,
                                        const ProgramRunRecord& run) {
    if (entry.data().event.owner_scope() != run.owner_scope() ||
        entry.data().event.run_id() != run.run_id()) {
        throw std::invalid_argument("Program hook outbox entry does not bind the run");
    }
    // Reparse validates the immutable id, embedded invocation, event, and receipt.
    if (HookOutboxEntry::parse(entry.serialize_canonical()).id() != entry.id()) {
        throw std::invalid_argument("Program hook outbox entry identity mismatch");
    }
}

bool is_valid_program_hook_history_append(const std::vector<HookOutboxEntry>& old_entries,
                                          const std::vector<HookOutboxEntry>& next_entries,
                                          const ProgramRunRecord& run) {
    return valid_hook_history_append(old_entries, next_entries, run);
}

bool is_valid_program_runtime_context_clone(
    const std::vector<ProgramContextPublication>& source_contexts,
    const ProgramRunRecord& target_run,
    const std::optional<ProgramContextPublication>& target_context) noexcept {
    try {
        if (source_contexts.empty()) return !target_context;
        if (!target_context) return false;
        const auto& source = source_contexts.back();
        const auto& target = *target_context;
        if (target.epoch.run_id() != target_run.run_id() || target.epoch.sequence() != 1 ||
            target.epoch.predecessor_id() || target.epoch.feed_id() != source.epoch.feed_id() ||
            target.epoch.raw_from_sequence() != source.epoch.raw_from_sequence() ||
            target.epoch.raw_through_sequence() != source.epoch.raw_through_sequence() ||
            target.epoch.raw_window_digest() != source.epoch.raw_window_digest() ||
            target.epoch.artifact_ids() != source.epoch.artifact_ids() ||
            target.epoch.ordered_artifact_ids() != source.epoch.ordered_artifact_ids() ||
            target.epoch.assembly_layout() != source.epoch.assembly_layout() ||
            target.epoch.prefix_claim() || target.assembly_receipt.break_reason() ||
            target.epoch.guarantee_profile() != source.epoch.guarantee_profile() ||
            target.assembly_receipt.normalized_request_digest() !=
                source.assembly_receipt.normalized_request_digest() ||
            target.assembly_receipt.message_window_digest() !=
                source.assembly_receipt.message_window_digest() ||
            target.assembly_receipt.artifact_ids() !=
                source.assembly_receipt.artifact_ids() ||
            target.assembly_receipt.required_skill_artifact_ids() !=
                source.assembly_receipt.required_skill_artifact_ids() ||
            target.assembly_receipt.raw_from_sequence() !=
                source.assembly_receipt.raw_from_sequence() ||
            target.assembly_receipt.raw_through_sequence() !=
                source.assembly_receipt.raw_through_sequence() ||
            target.assembly_receipt.estimated_input_tokens() !=
                source.assembly_receipt.estimated_input_tokens() ||
            target.assembly_receipt.mandatory_input_tokens() !=
                source.assembly_receipt.mandatory_input_tokens() ||
            target.assembly_receipt.assembled_artifact_ids() !=
                source.assembly_receipt.assembled_artifact_ids() ||
            target.assembly_receipt.artifact_classes() !=
                source.assembly_receipt.artifact_classes() ||
            target.assembly_receipt.class_sources() !=
                source.assembly_receipt.class_sources() ||
            target.assembly_receipt.class_rule_version() !=
                source.assembly_receipt.class_rule_version() ||
            target.assembly_receipt.encoder_family() !=
                source.assembly_receipt.encoder_family() ||
            target.assembly_receipt.stable_boundary() !=
                source.assembly_receipt.stable_boundary() ||
            target.assembly_receipt.prefix_boundary() !=
                source.assembly_receipt.prefix_boundary() ||
            target.assembly_receipt.prefix_digest() !=
                source.assembly_receipt.prefix_digest() ||
            target.assembly_receipt.tools_digest() !=
                source.assembly_receipt.tools_digest() ||
            target.artifacts.size() != source.artifacts.size()) {
            return false;
        }
        for (std::size_t index = 0; index < source.artifacts.size(); ++index) {
            if (source.artifacts[index].serialize_canonical() !=
                target.artifacts[index].serialize_canonical()) {
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

bool is_valid_program_runtime_state_transfer(
    const std::optional<ProgramRuntimeStateTransferReceipt>& receipt,
    const ProgramRunGeneration& source_generation,
    const ProgramRunLineage& source_lineage,
    const ProgramRunRecord& source_run,
    const std::vector<ProgramContextPublication>& source_contexts,
    const std::vector<HookOutboxEntry>& source_hooks,
    const ProgramRunGeneration& target_generation,
    const ProgramRunRecord& target_run,
    const std::optional<ProgramContextPublication>& target_context) noexcept {
    try {
        std::vector<const HookOutboxEntry*> unresolved;
        for (const auto& hook : source_hooks) {
            const auto state = hook.data().state;
            if (state != HookExecutionState::Succeeded && state != HookExecutionState::Cancelled) {
                unresolved.push_back(&hook);
            }
        }
        const auto prior_transfer = source_generation.runtime_state_transfer_receipt();
        if (!receipt) {
            return source_contexts.empty() && unresolved.empty() && !target_context &&
                   (!prior_transfer || prior_transfer->hook_references().empty());
        }
        const auto& value = *receipt;
        const auto target_receipt = target_generation.runtime_state_transfer_receipt();
        if (!target_receipt || target_receipt->id() != value.id() ||
            value.owner_scope() != source_generation.owner_scope() ||
            value.owner_scope() != target_generation.owner_scope() ||
            value.lineage_id() != source_generation.lineage_id() ||
            value.lineage_id() != target_generation.lineage_id() ||
            value.source_generation_id() != source_generation.id() ||
            value.source_lineage_head_id() != source_lineage.id() ||
            value.source_run_id() != source_run.run_id() ||
            value.source_run_record_id() != source_run.id() ||
            value.source_journal_head() != source_run.journal_head() ||
            value.target_generation() != target_generation.generation() ||
            value.target_run_id() != target_run.run_id() ||
            value.target_initial_run_record_id() != target_run.id() ||
            value.target_initial_journal_head() != target_run.journal_head() ||
            target_generation.generation() != source_generation.generation() + 1 ||
            !target_generation.predecessor_generation_id() ||
            *target_generation.predecessor_generation_id() != source_generation.id() ||
            source_lineage.active_generation_id() != source_generation.id() ||
            source_lineage.active_run_record_id() != source_run.id() ||
            source_lineage.active_journal_head() != source_run.journal_head() ||
            value.source_context_epoch_ids().size() != source_contexts.size()) {
            return false;
        }
        for (std::size_t index = 0; index < source_contexts.size(); ++index) {
            if (value.source_context_epoch_ids()[index] != source_contexts[index].epoch.id()) {
                return false;
            }
        }
        std::vector<ProgramRuntimeStateTransferHookReference> expected_hooks;
        if (prior_transfer) {
            expected_hooks = prior_transfer->hook_references();
        }
        for (const auto* hook : unresolved) {
            const auto duplicate = std::find_if(
                expected_hooks.begin(), expected_hooks.end(), [&](const auto& reference) {
                    return reference.invocation_id == hook->data().invocation.id();
                });
            if (duplicate != expected_hooks.end()) return false;
            expected_hooks.push_back(
                {hook->data().invocation.id(), hook->id(), hook->data().event.id()});
        }
        if (value.hook_references() != expected_hooks) {
            return false;
        }
        for (const auto* hook : unresolved) {
            if (hook->data().event.owner_scope() != source_run.owner_scope() ||
                hook->data().event.run_id() != source_run.run_id()) {
                return false;
            }
        }
        if (source_contexts.empty()) {
            return !value.target_context_epoch_id() && !target_context;
        }
        return value.target_context_epoch_id() && target_context &&
               *value.target_context_epoch_id() == target_context->epoch.id() &&
               is_valid_program_runtime_context_clone(
                   source_contexts, target_run, target_context);
    } catch (...) {
        return false;
    }
}

ProgramEffectiveRuntimeState SyncProgramTransitionStore::load_effective_runtime_state_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadEffectiveRuntimeState);
    ProgramEffectiveRuntimeState result;
    result.context_publications = load_context_publications_sync(owner_scope, run_id);
    result.hook_outbox_entries = load_hook_outbox_entries_sync(owner_scope, run_id);
    const auto target_run = load_sync(owner_scope, run_id);
    const auto lineage = target_run ? load_run_lineage_sync(owner_scope, run_id) : std::nullopt;
    std::optional<ProgramRunGeneration> target_generation;
    if (lineage) {
        for (auto generation = lineage->active_generation(); generation > 0; --generation) {
            auto candidate = load_generation_sync(owner_scope, lineage->lineage_id(), generation);
            if (candidate && candidate->run_id() == run_id) {
                target_generation = std::move(candidate);
                break;
            }
        }
    }
    if (!target_run || !lineage || !target_generation) {
        return result;
    }
    result.transfer_receipt = target_generation->runtime_state_transfer_receipt();
    if (!result.transfer_receipt) return result;
    const auto& receipt = *result.transfer_receipt;
    if (target_generation->generation() <= 1) {
        throw std::runtime_error("Runtime-state transfer target generation is invalid");
    }
    const auto source_generation = load_generation_sync(
        owner_scope, lineage->lineage_id(), target_generation->generation() - 1);
    const auto source_lineage = load_lineage_head_sync(
        owner_scope, lineage->lineage_id(), receipt.source_lineage_head_id());
    const auto source_run = load_sync(owner_scope, receipt.source_run_id());
    const auto target_initial = load_generation_initial_publication_sync(
        owner_scope, lineage->lineage_id(), target_generation->generation());
    if (!source_generation || !source_lineage || !source_run || !target_initial) {
        throw std::runtime_error("Runtime-state transfer source evidence is unavailable");
    }
    auto source_state = load_effective_runtime_state_sync(owner_scope, receipt.source_run_id());
    const auto& source_contexts = source_state.context_publications;
    const auto& source_hooks = source_state.hook_outbox_entries;
    const auto target_context = target_initial->context_publication;
    if (!is_valid_program_runtime_state_transfer(
            result.transfer_receipt, *source_generation, *source_lineage, *source_run,
            source_contexts, source_hooks, *target_generation, target_initial->run_record,
            target_context)) {
        throw std::runtime_error("Runtime-state transfer evidence is invalid");
    }
    std::vector<HookOutboxEntry> source_hook_heads = source_state.inherited_hook_outbox_entries;
    source_hook_heads.insert(source_hook_heads.end(), source_hooks.begin(), source_hooks.end());
    for (const auto& reference : receipt.hook_references()) {
        const auto found = std::find_if(
            source_hook_heads.begin(), source_hook_heads.end(), [&](const auto& hook) {
                return hook.data().invocation.id() == reference.invocation_id &&
                       hook.id() == reference.head_id &&
                       hook.data().event.id() == reference.event_id;
            });
        if (found == source_hook_heads.end()) {
            throw std::runtime_error("Transferred hook head is unavailable");
        }
        result.inherited_hook_outbox_entries.push_back(*found);
    }
    return result;
}

std::optional<ProgramTransitionPublication>
SyncProgramTransitionStore::load_generation_initial_publication_sync(
    std::string_view, std::string_view, std::uint64_t) const {
    throw std::runtime_error(
        "ProgramTransitionStore does not support generation publication-history reads");
}

std::optional<ProgramRunLineage> SyncProgramTransitionStore::load_run_lineage_sync(
    std::string_view, std::string_view) const {
    return std::nullopt;
}

// ---- ProgramTransitionStore : defaults of the awaitable interface (#556) ----

asio::awaitable<std::optional<ProgramRunPublicationHead>> ProgramTransitionStore::load_run_publication_head(
    std::string_view owner, std::string_view run_id) const {
    for (int retry = 0; retry < 3; ++retry) {
        auto run = co_await load(owner, run_id);
        if (!run) co_return std::nullopt;
        auto journal = co_await latest(owner, run_id);
        const auto after = co_await load(owner, run_id);
        if (!after) co_return std::nullopt;
        if (after->id() != run->id()) continue;
        if (!journal) co_return std::nullopt;
        detail::validate_run_publication_head(*run, *journal, owner, run_id);
        co_return ProgramRunPublicationHead{std::move(*run), std::move(*journal)};
    }
    co_return std::nullopt;
}

asio::awaitable<std::optional<ProgramCommandPublicationHead>> ProgramTransitionStore::load_command_publication_head(
    std::string_view owner, std::string_view run_id) const {
    const auto run = co_await load(owner, run_id);
    if (!run) co_return std::nullopt;
    const auto journal = co_await latest(owner, run_id);
    if (!journal || run->journal_head() != journal->id) co_return std::nullopt;
    const auto commands = co_await load_javascript_commands(owner, run_id);
    const auto after = co_await load(owner, run_id);
    if (!after || after->id() != run->id()) co_return std::nullopt;
    ProgramCommandPublicationHead head{
        *run, *journal, commands.empty() ? std::nullopt
                                        : std::optional<ProgramJavaScriptCommandJournalEntry>(commands.back())};
    detail::validate_command_publication_head(head, owner, run_id);
    co_return head;
}

asio::awaitable<ProgramEffectiveRuntimeState> ProgramTransitionStore::load_effective_runtime_state(
    std::string_view owner_scope, std::string_view run_id) const {
    ProgramEffectiveRuntimeState result;
    result.context_publications = co_await load_context_publications(owner_scope, run_id);
    result.hook_outbox_entries = co_await load_hook_outbox_entries(owner_scope, run_id);
    const auto target_run = co_await load(owner_scope, run_id);
    const auto lineage = target_run ? co_await load_run_lineage(owner_scope, run_id) : std::nullopt;
    std::optional<ProgramRunGeneration> target_generation;
    if (lineage) {
        for (auto generation = lineage->active_generation(); generation > 0; --generation) {
            auto candidate = co_await load_generation(owner_scope, lineage->lineage_id(), generation);
            if (candidate && candidate->run_id() == run_id) {
                target_generation = std::move(candidate);
                break;
            }
        }
    }
    if (!target_run || !lineage || !target_generation) {
        co_return result;
    }
    result.transfer_receipt = target_generation->runtime_state_transfer_receipt();
    if (!result.transfer_receipt) co_return result;
    const auto& receipt = *result.transfer_receipt;
    if (target_generation->generation() <= 1) {
        throw std::runtime_error("Runtime-state transfer target generation is invalid");
    }
    const auto source_generation = co_await load_generation(
        owner_scope, lineage->lineage_id(), target_generation->generation() - 1);
    const auto source_lineage = co_await load_lineage_head(
        owner_scope, lineage->lineage_id(), receipt.source_lineage_head_id());
    const auto source_run = co_await load(owner_scope, receipt.source_run_id());
    const auto target_initial = co_await load_generation_initial_publication(
        owner_scope, lineage->lineage_id(), target_generation->generation());
    if (!source_generation || !source_lineage || !source_run || !target_initial) {
        throw std::runtime_error("Runtime-state transfer source evidence is unavailable");
    }
    auto source_state = co_await load_effective_runtime_state(owner_scope, receipt.source_run_id());
    const auto& source_contexts = source_state.context_publications;
    const auto& source_hooks = source_state.hook_outbox_entries;
    const auto target_context = target_initial->context_publication;
    if (!is_valid_program_runtime_state_transfer(
            result.transfer_receipt, *source_generation, *source_lineage, *source_run,
            source_contexts, source_hooks, *target_generation, target_initial->run_record,
            target_context)) {
        throw std::runtime_error("Runtime-state transfer evidence is invalid");
    }
    std::vector<HookOutboxEntry> source_hook_heads = source_state.inherited_hook_outbox_entries;
    source_hook_heads.insert(source_hook_heads.end(), source_hooks.begin(), source_hooks.end());
    for (const auto& reference : receipt.hook_references()) {
        const auto found = std::find_if(
            source_hook_heads.begin(), source_hook_heads.end(), [&](const auto& hook) {
                return hook.data().invocation.id() == reference.invocation_id &&
                       hook.id() == reference.head_id &&
                       hook.data().event.id() == reference.event_id;
            });
        if (found == source_hook_heads.end()) {
            throw std::runtime_error("Transferred hook head is unavailable");
        }
        result.inherited_hook_outbox_entries.push_back(*found);
    }
    co_return result;
}

asio::awaitable<std::vector<ProgramJavaScriptCommandJournalEntry>>
ProgramTransitionStore::load_javascript_commands(std::string_view, std::string_view, std::uint64_t) const {
    return detail::failed_store_call<std::vector<ProgramJavaScriptCommandJournalEntry>>(std::make_exception_ptr(
        std::runtime_error("ProgramTransitionStore does not support durable JavaScript command-history reads")));
}

asio::awaitable<std::vector<ProgramContextPublication>> ProgramTransitionStore::load_context_publications(
    std::string_view, std::string_view, std::uint64_t) const {
    return detail::failed_store_call<std::vector<ProgramContextPublication>>(std::make_exception_ptr(
        std::runtime_error("ProgramTransitionStore does not support durable context-publication reads")));
}

asio::awaitable<std::vector<ProgramChildSynthesisRecord>> ProgramTransitionStore::load_child_syntheses(
    std::string_view, std::string_view) const {
    return detail::failed_store_call<std::vector<ProgramChildSynthesisRecord>>(std::make_exception_ptr(
        std::runtime_error("ProgramTransitionStore does not support durable child synthesis reads")));
}

asio::awaitable<std::vector<HookOutboxEntry>> ProgramTransitionStore::load_hook_outbox_entries(
    std::string_view, std::string_view) const {
    return detail::failed_store_call<std::vector<HookOutboxEntry>>(std::make_exception_ptr(
        std::runtime_error("ProgramTransitionStore does not support durable hook-outbox reads")));
}

asio::awaitable<std::optional<ProgramRunLineage>> ProgramTransitionStore::load_run_lineage(
    std::string_view, std::string_view) const {
    co_return std::nullopt;
}

asio::awaitable<std::optional<ProgramTransitionPublication>>
ProgramTransitionStore::load_generation_initial_publication(std::string_view, std::string_view, std::uint64_t) const {
    return detail::failed_store_call<std::optional<ProgramTransitionPublication>>(std::make_exception_ptr(
        std::runtime_error("ProgramTransitionStore does not support generation publication-history reads")));
}

// ---- ProgramTransitionStore : the synchronous implementer base and the blocking facade (#556) ----

asio::awaitable<std::optional<ProgramRunRecord>> SyncProgramTransitionStore::load(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load");
    if (!detail::offload_store_call(offloads())) co_return load_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunRecord>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramRunRecord> {
        return load_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<ProgramJournalRecord>> SyncProgramTransitionStore::latest(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::latest");
    if (!detail::offload_store_call(offloads())) co_return latest_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramJournalRecord>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramJournalRecord> {
        return latest_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<ProgramRunPublicationHead>> SyncProgramTransitionStore::load_run_publication_head(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_run_publication_head");
    if (!detail::offload_store_call(offloads())) co_return load_run_publication_head_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunPublicationHead>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramRunPublicationHead> {
        return load_run_publication_head_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::vector<ProgramEvent>> SyncProgramTransitionStore::load_events(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_events");
    if (!detail::offload_store_call(offloads())) co_return load_events_sync(owner_scope, run_id, after_sequence);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramEvent>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), after_sequence]() mutable -> std::vector<ProgramEvent> {
        return load_events_sync(owner_scope, run_id, after_sequence);
    });
}

asio::awaitable<std::vector<ProgramEffectOutboxEntry>> SyncProgramTransitionStore::load_effects(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_effects");
    if (!detail::offload_store_call(offloads())) co_return load_effects_sync(owner_scope, run_id, after_sequence);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramEffectOutboxEntry>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), after_sequence]() mutable -> std::vector<ProgramEffectOutboxEntry> {
        return load_effects_sync(owner_scope, run_id, after_sequence);
    });
}

asio::awaitable<std::vector<ProgramJavaScriptCommandJournalEntry>> SyncProgramTransitionStore::load_javascript_commands(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_javascript_commands");
    if (!detail::offload_store_call(offloads())) co_return load_javascript_commands_sync(owner_scope, run_id, after_sequence);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramJavaScriptCommandJournalEntry>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), after_sequence]() mutable -> std::vector<ProgramJavaScriptCommandJournalEntry> {
        return load_javascript_commands_sync(owner_scope, run_id, after_sequence);
    });
}

asio::awaitable<std::optional<ProgramCommandPublicationHead>> SyncProgramTransitionStore::load_command_publication_head(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_command_publication_head");
    if (!detail::offload_store_call(offloads())) co_return load_command_publication_head_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramCommandPublicationHead>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramCommandPublicationHead> {
        return load_command_publication_head_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::vector<ProgramContextPublication>> SyncProgramTransitionStore::load_context_publications(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_context_publications");
    if (!detail::offload_store_call(offloads())) co_return load_context_publications_sync(owner_scope, run_id, after_sequence);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramContextPublication>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), after_sequence]() mutable -> std::vector<ProgramContextPublication> {
        return load_context_publications_sync(owner_scope, run_id, after_sequence);
    });
}

asio::awaitable<std::vector<HookOutboxEntry>> SyncProgramTransitionStore::load_hook_outbox_entries(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_hook_outbox_entries");
    if (!detail::offload_store_call(offloads())) co_return load_hook_outbox_entries_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<HookOutboxEntry>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::vector<HookOutboxEntry> {
        return load_hook_outbox_entries_sync(owner_scope, run_id);
    });
}

asio::awaitable<void> SyncProgramTransitionStore::verify_stored_history(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::verify_stored_history");
    if (!detail::offload_store_call(offloads())) {
        verify_stored_history_sync(owner_scope, run_id);
        co_return;
    }
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_await detail::offload_sync_call<void>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable {
        verify_stored_history_sync(owner_scope, run_id);
    });
}

asio::awaitable<ProgramEffectiveRuntimeState> SyncProgramTransitionStore::load_effective_runtime_state(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_effective_runtime_state");
    if (!detail::offload_store_call(offloads())) co_return load_effective_runtime_state_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramEffectiveRuntimeState>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> ProgramEffectiveRuntimeState {
        return load_effective_runtime_state_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::vector<ProgramChildSynthesisRecord>> SyncProgramTransitionStore::load_child_syntheses(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_syntheses");
    if (!detail::offload_store_call(offloads())) co_return load_child_syntheses_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramChildSynthesisRecord>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::vector<ProgramChildSynthesisRecord> {
        return load_child_syntheses_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<MigrationPlan>> SyncProgramTransitionStore::load_migration_plan(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_migration_plan");
    if (!detail::offload_store_call(offloads())) co_return load_migration_plan_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<MigrationPlan>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<MigrationPlan> {
        return load_migration_plan_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<ProgramRunLineage>> SyncProgramTransitionStore::load_lineage(
    std::string_view owner_scope,
    std::string_view lineage_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_lineage");
    if (!detail::offload_store_call(offloads())) co_return load_lineage_sync(owner_scope, lineage_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunLineage>>([this, owner_scope = std::string(owner_scope), lineage_id = std::string(lineage_id)]() mutable -> std::optional<ProgramRunLineage> {
        return load_lineage_sync(owner_scope, lineage_id);
    });
}

asio::awaitable<std::optional<ProgramRunLineage>> SyncProgramTransitionStore::load_run_lineage(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_run_lineage");
    if (!detail::offload_store_call(offloads())) co_return load_run_lineage_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunLineage>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramRunLineage> {
        return load_run_lineage_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<ProgramRunLineage>> SyncProgramTransitionStore::load_lineage_head(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::string_view head_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_lineage_head");
    if (!detail::offload_store_call(offloads())) co_return load_lineage_head_sync(owner_scope, lineage_id, head_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunLineage>>([this, owner_scope = std::string(owner_scope), lineage_id = std::string(lineage_id), head_id = std::string(head_id)]() mutable -> std::optional<ProgramRunLineage> {
        return load_lineage_head_sync(owner_scope, lineage_id, head_id);
    });
}

asio::awaitable<std::optional<ProgramRunGeneration>> SyncProgramTransitionStore::load_generation(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::uint64_t generation) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_generation");
    if (!detail::offload_store_call(offloads())) co_return load_generation_sync(owner_scope, lineage_id, generation);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramRunGeneration>>([this, owner_scope = std::string(owner_scope), lineage_id = std::string(lineage_id), generation]() mutable -> std::optional<ProgramRunGeneration> {
        return load_generation_sync(owner_scope, lineage_id, generation);
    });
}

asio::awaitable<std::optional<ProgramTransitionPublication>> SyncProgramTransitionStore::load_generation_initial_publication(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::uint64_t generation) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_generation_initial_publication");
    if (!detail::offload_store_call(offloads())) co_return load_generation_initial_publication_sync(owner_scope, lineage_id, generation);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramTransitionPublication>>([this, owner_scope = std::string(owner_scope), lineage_id = std::string(lineage_id), generation]() mutable -> std::optional<ProgramTransitionPublication> {
        return load_generation_initial_publication_sync(owner_scope, lineage_id, generation);
    });
}

asio::awaitable<std::optional<GraphMigrationCapsule>> SyncProgramTransitionStore::load_graph_migration_capsule(
    std::string_view owner_scope,
    std::string_view source_run_id,
    std::string_view source_lineage_head_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_graph_migration_capsule");
    if (!detail::offload_store_call(offloads())) co_return load_graph_migration_capsule_sync(owner_scope, source_run_id, source_lineage_head_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<GraphMigrationCapsule>>([this, owner_scope = std::string(owner_scope), source_run_id = std::string(source_run_id), source_lineage_head_id = std::string(source_lineage_head_id)]() mutable -> std::optional<GraphMigrationCapsule> {
        return load_graph_migration_capsule_sync(owner_scope, source_run_id, source_lineage_head_id);
    });
}

asio::awaitable<std::optional<ProgramExecutionLease>> SyncProgramTransitionStore::load_execution_lease(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_execution_lease");
    if (!detail::offload_store_call(offloads())) co_return load_execution_lease_sync(owner_scope, run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramExecutionLease>>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id)]() mutable -> std::optional<ProgramExecutionLease> {
        return load_execution_lease_sync(owner_scope, run_id);
    });
}

asio::awaitable<std::optional<ProgramChildRelationHead>> SyncProgramTransitionStore::load_child_relation_head(
    std::string_view owner_scope,
    std::string_view parent_run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relation_head");
    if (!detail::offload_store_call(offloads())) co_return load_child_relation_head_sync(owner_scope, parent_run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramChildRelationHead>>([this, owner_scope = std::string(owner_scope), parent_run_id = std::string(parent_run_id)]() mutable -> std::optional<ProgramChildRelationHead> {
        return load_child_relation_head_sync(owner_scope, parent_run_id);
    });
}

asio::awaitable<std::optional<ProgramChildRelation>> SyncProgramTransitionStore::load_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::string_view child_run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relation");
    if (!detail::offload_store_call(offloads())) co_return load_child_relation_sync(owner_scope, parent_run_id, child_run_id);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::optional<ProgramChildRelation>>([this, owner_scope = std::string(owner_scope), parent_run_id = std::string(parent_run_id), child_run_id = std::string(child_run_id)]() mutable -> std::optional<ProgramChildRelation> {
        return load_child_relation_sync(owner_scope, parent_run_id, child_run_id);
    });
}

asio::awaitable<std::vector<ProgramChildRelation>> SyncProgramTransitionStore::load_child_relations(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    bool open_only) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relations");
    if (!detail::offload_store_call(offloads())) co_return load_child_relations_sync(owner_scope, parent_run_id, open_only);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<std::vector<ProgramChildRelation>>([this, owner_scope = std::string(owner_scope), parent_run_id = std::string(parent_run_id), open_only]() mutable -> std::vector<ProgramChildRelation> {
        return load_child_relations_sync(owner_scope, parent_run_id, open_only);
    });
}

asio::awaitable<ProgramChildRelationOutcome> SyncProgramTransitionStore::insert_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::uint64_t expected_parent_fence,
    ProgramChildRecord child) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::insert_child_relation");
    if (!detail::offload_store_call(offloads())) co_return insert_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, std::move(child));
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramChildRelationOutcome>([this, owner_scope = std::string(owner_scope), parent_run_id = std::string(parent_run_id), expected_parent_fence, child = std::move(child)]() mutable -> ProgramChildRelationOutcome {
        return insert_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, std::move(child));
    });
}

asio::awaitable<ProgramChildRelationOutcome> SyncProgramTransitionStore::update_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version,
    ProgramChildRecord next) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::update_child_relation");
    if (!detail::offload_store_call(offloads())) co_return update_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, expected_row_version, std::move(next));
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramChildRelationOutcome>([this, owner_scope = std::string(owner_scope), parent_run_id = std::string(parent_run_id), expected_parent_fence, expected_row_version, next = std::move(next)]() mutable -> ProgramChildRelationOutcome {
        return update_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, expected_row_version, std::move(next));
    });
}

asio::awaitable<ProgramTransitionPublishResult> SyncProgramTransitionStore::compare_publish(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish");
    if (auto* queue = publication_queue_; queue != nullptr && !detail::InlineStoreCalls::active())
        co_return co_await queue->publish(ProgramPublicationCall{std::string(owner_scope), std::string(expected_journal_head),
                                                                 expected_fence, std::move(publication), std::nullopt,
                                                                 std::nullopt});
    if (!detail::offload_store_call(offloads())) co_return compare_publish_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication));
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramTransitionPublishResult>([this, owner_scope = std::string(owner_scope), expected_journal_head = std::string(expected_journal_head), expected_fence, publication = std::move(publication)]() mutable -> ProgramTransitionPublishResult {
        return compare_publish_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication));
    });
}

asio::awaitable<ProgramTransitionPublishResult> SyncProgramTransitionStore::compare_publish_execution(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    std::optional<ProgramExecutionLease> expected_lease,
    std::optional<ProgramExecutionLease> next_lease) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_execution");
    if (auto* queue = publication_queue_; queue != nullptr && !detail::InlineStoreCalls::active())
        co_return co_await queue->publish(ProgramPublicationCall{std::string(owner_scope), std::string(expected_journal_head),
                                                                 expected_fence, std::move(publication),
                                                                 std::move(expected_lease), std::move(next_lease)});
    if (!detail::offload_store_call(offloads())) co_return compare_publish_execution_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease));
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramTransitionPublishResult>([this, owner_scope = std::string(owner_scope), expected_journal_head = std::string(expected_journal_head), expected_fence, publication = std::move(publication), expected_lease = std::move(expected_lease), next_lease = std::move(next_lease)]() mutable -> ProgramTransitionPublishResult {
        return compare_publish_execution_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease));
    });
}

asio::awaitable<ProgramTransitionPublishResult> SyncProgramTransitionStore::compare_publish_graph_safe_point(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence& evidence,
    const GraphMigrationCapsule& capsule,
    const ProgramExecutionLease& execution_lease) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_graph_safe_point");
    if (!detail::offload_store_call(offloads())) co_return compare_publish_graph_safe_point_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramTransitionPublishResult>([this, owner_scope = std::string(owner_scope), expected_journal_head = std::string(expected_journal_head), expected_fence, publication = std::move(publication), evidence = evidence, capsule = capsule, execution_lease = execution_lease]() mutable -> ProgramTransitionPublishResult {
        return compare_publish_graph_safe_point_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease);
    });
}

asio::awaitable<ProgramTransitionPublishResult> SyncProgramTransitionStore::compare_publish_takeover(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_takeover");
    if (!detail::offload_store_call(offloads())) co_return compare_publish_takeover_sync(owner_scope, run_id, expected_journal_head, expected_fence);
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramTransitionPublishResult>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), expected_journal_head = std::string(expected_journal_head), expected_fence]() mutable -> ProgramTransitionPublishResult {
        return compare_publish_takeover_sync(owner_scope, run_id, expected_journal_head, expected_fence);
    });
}

asio::awaitable<ProgramTransitionPublishResult> SyncProgramTransitionStore::compare_publish_takeover_execution(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramExecutionLease expected_lease) {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_takeover_execution");
    if (!detail::offload_store_call(offloads())) co_return compare_publish_takeover_execution_sync(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
    // The work runs on a pool thread and may outlive this frame: it owns its arguments.
    co_return co_await detail::offload_sync_call<ProgramTransitionPublishResult>([this, owner_scope = std::string(owner_scope), run_id = std::string(run_id), expected_journal_head = std::string(expected_journal_head), expected_fence, expected_lease = std::move(expected_lease)]() mutable -> ProgramTransitionPublishResult {
        return compare_publish_takeover_execution_sync(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
    });
}

std::vector<ProgramPublicationMemberResult> SyncProgramTransitionStore::compare_publish_batch_sync(
    std::vector<ProgramPublicationCall> calls) {
    detail::note_store_method(detail::StoreMethod::ComparePublishBatch);
    if (calls.empty()) throw std::invalid_argument("A publication batch needs at least one member");
    std::set<std::pair<std::string, std::string>> runs;
    for (const auto& call : calls) {
        if (!runs.emplace(call.owner_scope, call.publication.run_record.run_id()).second)
            throw std::invalid_argument("A publication batch publishes each run at most once");
    }
    if (calls.size() >= 2) {
        if (auto batched = detail::try_dispatch_postgres_batch(*this, calls)) return std::move(*batched);
    }
    std::vector<ProgramPublicationMemberResult> results(calls.size());
    for (std::size_t i = 0; i < calls.size(); ++i) {
        auto& call = calls[i];
        try {
            results[i].result =
                (call.expected_lease || call.next_lease)
                    ? compare_publish_execution_sync(call.owner_scope, call.expected_journal_head, call.expected_fence,
                                                     std::move(call.publication), std::move(call.expected_lease),
                                                     std::move(call.next_lease))
                    : compare_publish_sync(call.owner_scope, call.expected_journal_head, call.expected_fence,
                                           std::move(call.publication));
        } catch (...) {
            results[i].error = std::current_exception();
        }
    }
    return results;
}

BlockingProgramTransitionStore::BlockingProgramTransitionStore(std::shared_ptr<ProgramTransitionStore> store, BlockingStorePolicy policy)
    : store_(std::move(store)), policy_(std::move(policy)) {
    if (!store_) throw std::invalid_argument("BlockingProgramTransitionStore requires a store");
    if (!policy_.await_synchronous_stores) sync_ = dynamic_cast<SyncProgramTransitionStore*>(store_.get());
}

BlockingProgramTransitionStore::BlockingProgramTransitionStore(ProgramTransitionStore& store, BlockingStorePolicy policy)
    : BlockingProgramTransitionStore(std::shared_ptr<ProgramTransitionStore>(std::shared_ptr<ProgramTransitionStore>{}, &store), std::move(policy)) {}

std::string BlockingProgramTransitionStore::process_coordination_key() const {
    return store_->process_coordination_key();
}

std::optional<ProgramRunRecord> BlockingProgramTransitionStore::load(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load");
    if (sync_) return sync_->load_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load(owner_scope, run_id), policy_, "ProgramTransitionStore::load");
}

std::optional<ProgramJournalRecord> BlockingProgramTransitionStore::latest(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::latest");
    if (sync_) return sync_->latest_sync(owner_scope, run_id);
    return detail::block_on_store(store_->latest(owner_scope, run_id), policy_, "ProgramTransitionStore::latest");
}

std::optional<ProgramRunPublicationHead> BlockingProgramTransitionStore::load_run_publication_head(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_run_publication_head");
    if (sync_) return sync_->load_run_publication_head_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_run_publication_head(owner_scope, run_id), policy_, "ProgramTransitionStore::load_run_publication_head");
}

std::vector<ProgramEvent> BlockingProgramTransitionStore::load_events(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_events");
    if (sync_) return sync_->load_events_sync(owner_scope, run_id, after_sequence);
    return detail::block_on_store(store_->load_events(owner_scope, run_id, after_sequence), policy_, "ProgramTransitionStore::load_events");
}

std::vector<ProgramEffectOutboxEntry> BlockingProgramTransitionStore::load_effects(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_effects");
    if (sync_) return sync_->load_effects_sync(owner_scope, run_id, after_sequence);
    return detail::block_on_store(store_->load_effects(owner_scope, run_id, after_sequence), policy_, "ProgramTransitionStore::load_effects");
}

std::vector<ProgramJavaScriptCommandJournalEntry> BlockingProgramTransitionStore::load_javascript_commands(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_javascript_commands");
    if (sync_) return sync_->load_javascript_commands_sync(owner_scope, run_id, after_sequence);
    return detail::block_on_store(store_->load_javascript_commands(owner_scope, run_id, after_sequence), policy_, "ProgramTransitionStore::load_javascript_commands");
}

std::optional<ProgramCommandPublicationHead> BlockingProgramTransitionStore::load_command_publication_head(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_command_publication_head");
    if (sync_) return sync_->load_command_publication_head_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_command_publication_head(owner_scope, run_id), policy_, "ProgramTransitionStore::load_command_publication_head");
}

std::vector<ProgramContextPublication> BlockingProgramTransitionStore::load_context_publications(
    std::string_view owner_scope,
    std::string_view run_id,
    std::uint64_t after_sequence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_context_publications");
    if (sync_) return sync_->load_context_publications_sync(owner_scope, run_id, after_sequence);
    return detail::block_on_store(store_->load_context_publications(owner_scope, run_id, after_sequence), policy_, "ProgramTransitionStore::load_context_publications");
}

std::vector<HookOutboxEntry> BlockingProgramTransitionStore::load_hook_outbox_entries(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_hook_outbox_entries");
    if (sync_) return sync_->load_hook_outbox_entries_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_hook_outbox_entries(owner_scope, run_id), policy_, "ProgramTransitionStore::load_hook_outbox_entries");
}

void BlockingProgramTransitionStore::verify_stored_history(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::verify_stored_history");
    if (sync_) {
        sync_->verify_stored_history_sync(owner_scope, run_id);
        return;
    }
    detail::block_on_store(store_->verify_stored_history(owner_scope, run_id), policy_, "ProgramTransitionStore::verify_stored_history");
}

ProgramEffectiveRuntimeState BlockingProgramTransitionStore::load_effective_runtime_state(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_effective_runtime_state");
    if (sync_) return sync_->load_effective_runtime_state_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_effective_runtime_state(owner_scope, run_id), policy_, "ProgramTransitionStore::load_effective_runtime_state");
}

std::vector<ProgramChildSynthesisRecord> BlockingProgramTransitionStore::load_child_syntheses(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_syntheses");
    if (sync_) return sync_->load_child_syntheses_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_child_syntheses(owner_scope, run_id), policy_, "ProgramTransitionStore::load_child_syntheses");
}

std::optional<MigrationPlan> BlockingProgramTransitionStore::load_migration_plan(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_migration_plan");
    if (sync_) return sync_->load_migration_plan_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_migration_plan(owner_scope, run_id), policy_, "ProgramTransitionStore::load_migration_plan");
}

std::optional<ProgramRunLineage> BlockingProgramTransitionStore::load_lineage(
    std::string_view owner_scope,
    std::string_view lineage_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_lineage");
    if (sync_) return sync_->load_lineage_sync(owner_scope, lineage_id);
    return detail::block_on_store(store_->load_lineage(owner_scope, lineage_id), policy_, "ProgramTransitionStore::load_lineage");
}

std::optional<ProgramRunLineage> BlockingProgramTransitionStore::load_run_lineage(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_run_lineage");
    if (sync_) return sync_->load_run_lineage_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_run_lineage(owner_scope, run_id), policy_, "ProgramTransitionStore::load_run_lineage");
}

std::optional<ProgramRunLineage> BlockingProgramTransitionStore::load_lineage_head(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::string_view head_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_lineage_head");
    if (sync_) return sync_->load_lineage_head_sync(owner_scope, lineage_id, head_id);
    return detail::block_on_store(store_->load_lineage_head(owner_scope, lineage_id, head_id), policy_, "ProgramTransitionStore::load_lineage_head");
}

std::optional<ProgramRunGeneration> BlockingProgramTransitionStore::load_generation(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::uint64_t generation) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_generation");
    if (sync_) return sync_->load_generation_sync(owner_scope, lineage_id, generation);
    return detail::block_on_store(store_->load_generation(owner_scope, lineage_id, generation), policy_, "ProgramTransitionStore::load_generation");
}

std::optional<ProgramTransitionPublication> BlockingProgramTransitionStore::load_generation_initial_publication(
    std::string_view owner_scope,
    std::string_view lineage_id,
    std::uint64_t generation) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_generation_initial_publication");
    if (sync_) return sync_->load_generation_initial_publication_sync(owner_scope, lineage_id, generation);
    return detail::block_on_store(store_->load_generation_initial_publication(owner_scope, lineage_id, generation), policy_, "ProgramTransitionStore::load_generation_initial_publication");
}

std::optional<GraphMigrationCapsule> BlockingProgramTransitionStore::load_graph_migration_capsule(
    std::string_view owner_scope,
    std::string_view source_run_id,
    std::string_view source_lineage_head_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_graph_migration_capsule");
    if (sync_) return sync_->load_graph_migration_capsule_sync(owner_scope, source_run_id, source_lineage_head_id);
    return detail::block_on_store(store_->load_graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id), policy_, "ProgramTransitionStore::load_graph_migration_capsule");
}

std::optional<ProgramExecutionLease> BlockingProgramTransitionStore::load_execution_lease(
    std::string_view owner_scope,
    std::string_view run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_execution_lease");
    if (sync_) return sync_->load_execution_lease_sync(owner_scope, run_id);
    return detail::block_on_store(store_->load_execution_lease(owner_scope, run_id), policy_, "ProgramTransitionStore::load_execution_lease");
}

std::optional<ProgramChildRelationHead> BlockingProgramTransitionStore::load_child_relation_head(
    std::string_view owner_scope,
    std::string_view parent_run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relation_head");
    if (sync_) return sync_->load_child_relation_head_sync(owner_scope, parent_run_id);
    return detail::block_on_store(store_->load_child_relation_head(owner_scope, parent_run_id), policy_, "ProgramTransitionStore::load_child_relation_head");
}

std::optional<ProgramChildRelation> BlockingProgramTransitionStore::load_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::string_view child_run_id) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relation");
    if (sync_) return sync_->load_child_relation_sync(owner_scope, parent_run_id, child_run_id);
    return detail::block_on_store(store_->load_child_relation(owner_scope, parent_run_id, child_run_id), policy_, "ProgramTransitionStore::load_child_relation");
}

std::vector<ProgramChildRelation> BlockingProgramTransitionStore::load_child_relations(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    bool open_only) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::load_child_relations");
    if (sync_) return sync_->load_child_relations_sync(owner_scope, parent_run_id, open_only);
    return detail::block_on_store(store_->load_child_relations(owner_scope, parent_run_id, open_only), policy_, "ProgramTransitionStore::load_child_relations");
}

ProgramChildRelationOutcome BlockingProgramTransitionStore::insert_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::uint64_t expected_parent_fence,
    ProgramChildRecord child) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::insert_child_relation");
    if (sync_) return sync_->insert_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, std::move(child));
    return detail::block_on_store(store_->insert_child_relation(owner_scope, parent_run_id, expected_parent_fence, std::move(child)), policy_, "ProgramTransitionStore::insert_child_relation");
}

ProgramChildRelationOutcome BlockingProgramTransitionStore::update_child_relation(
    std::string_view owner_scope,
    std::string_view parent_run_id,
    std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version,
    ProgramChildRecord next) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::update_child_relation");
    if (sync_) return sync_->update_child_relation_sync(owner_scope, parent_run_id, expected_parent_fence, expected_row_version, std::move(next));
    return detail::block_on_store(store_->update_child_relation(owner_scope, parent_run_id, expected_parent_fence, expected_row_version, std::move(next)), policy_, "ProgramTransitionStore::update_child_relation");
}

ProgramTransitionPublishResult BlockingProgramTransitionStore::compare_publish(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish");
    if (sync_) return sync_->compare_publish_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication));
    return detail::block_on_store(store_->compare_publish(owner_scope, expected_journal_head, expected_fence, std::move(publication)), policy_, "ProgramTransitionStore::compare_publish");
}

ProgramTransitionPublishResult BlockingProgramTransitionStore::compare_publish_execution(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    std::optional<ProgramExecutionLease> expected_lease,
    std::optional<ProgramExecutionLease> next_lease) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_execution");
    if (sync_) return sync_->compare_publish_execution_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease));
    return detail::block_on_store(store_->compare_publish_execution(owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease), std::move(next_lease)), policy_, "ProgramTransitionStore::compare_publish_execution");
}

ProgramTransitionPublishResult BlockingProgramTransitionStore::compare_publish_graph_safe_point(
    std::string_view owner_scope,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence& evidence,
    const GraphMigrationCapsule& capsule,
    const ProgramExecutionLease& execution_lease) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_graph_safe_point");
    if (sync_) return sync_->compare_publish_graph_safe_point_sync(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease);
    return detail::block_on_store(store_->compare_publish_graph_safe_point(owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule, execution_lease), policy_, "ProgramTransitionStore::compare_publish_graph_safe_point");
}

ProgramTransitionPublishResult BlockingProgramTransitionStore::compare_publish_takeover(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_takeover");
    if (sync_) return sync_->compare_publish_takeover_sync(owner_scope, run_id, expected_journal_head, expected_fence);
    return detail::block_on_store(store_->compare_publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence), policy_, "ProgramTransitionStore::compare_publish_takeover");
}

ProgramTransitionPublishResult BlockingProgramTransitionStore::compare_publish_takeover_execution(
    std::string_view owner_scope,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramExecutionLease expected_lease) const {
    detail::assert_no_pure_lock_held("ProgramTransitionStore::compare_publish_takeover_execution");
    if (sync_) return sync_->compare_publish_takeover_execution_sync(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
    return detail::block_on_store(store_->compare_publish_takeover_execution(owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease)), policy_, "ProgramTransitionStore::compare_publish_takeover_execution");
}


// ── The commit queue ─────────────────────────────────────────────────────────────────────────────────────────────
//
// Shape (the store's lock is the store's own, taken inside its batch call; the queue's lock is mutex_; no thread holds
// both):
//   - A caller queues its publication under the queue's lock. The one that finds nothing in flight sets "in flight"
//     and, in the same critical section, starts the drain's thread if there is none (the first publication) and wakes
//     it. It never waits for a thread, and after that unlock it touches nothing of the queue or the store.
//   - The drain takes the publications queued so far, in arrival order, up to the caps and before a run that would
//     repeat, and makes the store's batch call with copies of them. When the call returned (the store released its
//     lock), it answers every member of the batch by a post, in member order. It repeats until it finds the queue
//     empty, and then clears "in flight" under the queue's lock, so that a publication queued after that starts the
//     drain again.

namespace detail {

struct PublicationQueue::Entry {
    Entry(ProgramPublicationCall queued, record_v3::VouchedText text)
        : call(std::move(queued)), vouched(std::move(text)), bytes(vouched.text().size()) {}

    ProgramPublicationCall call;
    record_v3::VouchedText vouched;  // made on the caller's thread; the batch does not make it again
    std::size_t            bytes = 0;

    // The answer (a verdict, or the error) and how the caller is resumed. A caller on a HostLoop gets a handoff; any
    // other caller is resumed by a post to its executor, whose work its own frame keeps.
    struct Outcome {
        ProgramTransitionPublishResult result = ProgramTransitionPublishResult::Conflict;
        std::exception_ptr             error;
    };
    std::shared_ptr<Outcome>                    outcome;
    std::shared_ptr<async::detail::LoopHandoff> handoff;
    asio::any_io_executor                       executor;
    std::shared_ptr<async::detail::Resume>      resume;

    // Who releases what the entry carries, agreed under this lock (never the queue's). A caller's frame that ends after
    // its answer was marked takes it out of the entry and releases it on its own thread. A frame that ends before its
    // answer marks the entry, and the queue, which then holds the last reference, keeps the entry and what it carries
    // off the drain's thread (orphans_).
    std::mutex             release_lock;
    bool                   answered   = false;
    bool                   frame_gone = false;
    std::shared_ptr<Entry> next_orphan;
};

// What the frame's end takes out of an answered entry is moved under the entry's lock in a destructor: no move may throw.
static_assert(std::is_nothrow_move_constructible_v<ProgramPublicationCall>);
static_assert(std::is_nothrow_move_constructible_v<record_v3::VouchedText>);

namespace {

// Resumes a caller that is not on a HostLoop. As for a call handed to the pool: the poster drops its executor before the
// caller may run, because the resumed coroutine may end its run and destroy the context.
void post_queued_publication_answer(asio::any_io_executor& executor, std::shared_ptr<async::detail::Resume> resume) {
    struct PostBarrier {
        std::condition_variable cv;
        std::mutex              mutex;
        bool                    post_returned = false;
    };
    auto barrier = std::make_shared<PostBarrier>();
    asio::post(executor, [resume = std::move(resume), barrier]() mutable {
        std::unique_lock lock(barrier->mutex);
        barrier->cv.wait(lock, [&] { return barrier->post_returned; });
        lock.unlock();
        (*resume)();
    });
    executor = {};
    {
        std::lock_guard lock(barrier->mutex);
        barrier->post_returned = true;
    }
    barrier->cv.notify_one();
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
// A hook the drain calls where a throw would have no publication to answer it with: a throw ends the process, as the
// hooks' documentation says.
void call_queue_hook_that_must_not_throw(const std::function<void()>& hook) noexcept {
    if (hook) hook();
}

void call_queue_hook_that_must_not_throw(const std::function<void(std::size_t)>& hook, std::size_t members) noexcept {
    if (hook) hook(members);
}

void call_queue_hook_that_must_not_throw(const std::function<void(const ProgramPublicationCall&)>& hook,
                                         const ProgramPublicationCall&                             call) noexcept {
    if (hook) hook(call);
}
#endif

}  // namespace

PublicationQueue::PublicationQueue(SyncProgramTransitionStore& store, PublicationQueueCaps caps, PreparedBatch batch)
    : store_(&store), caps_(caps), batch_(batch) {
    if (batch == nullptr) throw std::invalid_argument("A commit queue needs the store's batch");
    if (caps.max_batch_members == 0 || caps.max_batch_bytes == 0)
        throw std::invalid_argument("A commit queue cap must be at least 1");
#if defined(NEOGRAPH_PROGRAM_TESTING)
    // A count per batch size, 1 to the member cap: the record never grows after this.
    batch_size_counts_.assign(caps.max_batch_members, 0);
#endif
    closed_ = std::make_exception_ptr(ProgramTransitionStoreClosed());
}

PublicationQueue::~PublicationQueue() { close(); }

void PublicationQueue::rebind(SyncProgramTransitionStore& store) noexcept {
    if (opened_.inherited()) return;
    std::lock_guard lock(mutex_);
    store_ = &store;
}

asio::awaitable<ProgramTransitionPublishResult> PublicationQueue::publish(ProgramPublicationCall call) {
    opened_.check("SQLiteProgramTransitionStore");
    // The queue and the drain let go of the entry before they answer it, and this frame's end releases what the entry
    // carries (the publication, its leases, its error) here, on the caller's side, never on the drain's thread or under
    // the queue's lock.
    // The checks a publication passes before any state is read, and its vouched text: made here, once. One refused here
    // is answered as the batch would answer it (Conflict, nothing read) and never queued; a throw here is this caller's.
#if defined(NEOGRAPH_PROGRAM_TESTING)
    preparations_.fetch_add(1, std::memory_order_relaxed);
#endif
    auto vouched = transition::prepare_vouched_transition(
        call.owner_scope, call.expected_journal_head, call.expected_fence, call.publication, nullptr, nullptr,
        call.expected_lease ? &*call.expected_lease : nullptr, call.next_lease ? &*call.next_lease : nullptr);
    if (!vouched) co_return ProgramTransitionPublishResult::Conflict;
    auto entry = std::make_shared<Entry>(std::move(call), std::move(*vouched));
    // When this frame ends (resumed with its answer, or destroyed by a HostLoop that was destroyed), before it lets go
    // of the entry. An entry not yet answered is marked, so that the queue keeps it, and what it carries, off the
    // drain's thread. From an answered entry this frame takes what it carries (the call, the vouched text, the entry's
    // reference to the outcome) under the entry's lock and releases it here, after the unlock: the drain may still hold
    // the entry and let go of it after this frame (a HostLoop destroyed the frame right after the answer was marked),
    // and then releases an entry that holds none of it.
    struct FrameEnd {
        explicit FrameEnd(Entry& entry_of_frame) noexcept : ended(entry_of_frame) {}
        Entry& ended;
        ~FrameEnd() {
            std::optional<ProgramPublicationCall> carried_call;
            std::optional<record_v3::VouchedText> carried_text;
            std::shared_ptr<Entry::Outcome>       carried_outcome;
            const std::lock_guard                 lock(ended.release_lock);
            if (!ended.answered) {
                ended.frame_gone = true;
                return;
            }
            carried_call.emplace(std::move(ended.call));
            carried_text.emplace(std::move(ended.vouched));
            carried_outcome = std::move(ended.outcome);
        }
        FrameEnd(const FrameEnd&)            = delete;
        FrameEnd& operator=(const FrameEnd&) = delete;
    };
    const FrameEnd frame_end{*entry};
    auto outcome   = std::make_shared<Entry::Outcome>();
    entry->outcome = outcome;
    auto caller_executor = co_await asio::this_coro::executor;
    // As a call handed to the pool does: a native caller's context keeps running until its answer is posted; a
    // HostLoop destroys this frame itself if it is closed first.
    std::optional<asio::executor_work_guard<asio::any_io_executor>> caller_work;
    if (!async::is_host_pumped(caller_executor)) caller_work.emplace(caller_executor);
    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
    co_await asio::async_initiate<decltype(completion_token), void()>(
        [this, &entry, caller_executor](auto handler) mutable {
            if (async::is_host_pumped(caller_executor)) {
                entry->handoff =
                    async::detail::LoopHandoff::open(caller_executor, async::detail::Resume(std::move(handler)));
            } else {
                entry->executor = caller_executor;
                entry->resume   = std::make_shared<async::detail::Resume>(std::move(handler));
            }
            enqueue(entry);
        },
        completion_token);
    if (outcome->error) std::rethrow_exception(outcome->error);
    co_return outcome->result;
}

void PublicationQueue::enqueue(std::shared_ptr<Entry> entry) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::function<void()> visible;
    std::function<void()> enqueued;
#endif
    // What a failed start answers, declared before the lock so that nothing of it is released while the lock is held
    // (the callers' frames hold those entries anyway). Empty unless the start fails.
    std::optional<std::deque<std::shared_ptr<Entry>>> failed;
    // The entries of frames that ended before their answer: taken under the lock, released by this thread after it.
    std::shared_ptr<Entry> orphans;
    {
        // One critical section queues the publication, decides who leads, makes sure the drain's thread exists and
        // wakes it. Once this lock is released the drain may take the publication and answer it, and its caller,
        // resumed on another thread, may destroy the store: this thread touches nothing of the queue after the unlock.
        std::lock_guard lock(mutex_);
        orphans     = take_orphans();
        bool queued = false;
        try {
#if defined(NEOGRAPH_PROGRAM_TESTING)
            visible  = hooks_.visible;
            enqueued = hooks_.enqueued;
#endif
            if (!closing_) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
                if (hooks_.push) hooks_.push();
#endif
                queue_.push_back(std::move(entry));
                queued = true;
            }
        } catch (...) {
            // Nothing was queued (the queue's container could not grow, and is as it was): the publication is answered
            // with that error, while the lock is held as after a failed start, and its caller resumes with it.
            entry->outcome->error = std::current_exception();
            answer(std::move(entry), hooks_);
        }
        if (entry) {
            // The store is being destroyed and waits for the drain: this publication is answered with the closed error
            // and starts nothing.
            entry->outcome->error = closed_;
            answer(std::move(entry), hooks_);
        } else if (queued) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
            call_queue_hook_that_must_not_throw(hooks_.queued, queue_.back()->call);
#endif
            if (!in_flight_) {
                in_flight_ = true;
                try {
#if defined(NEOGRAPH_PROGRAM_TESTING)
                    if (hooks_.start) hooks_.start();
#endif
                    if (!drain_.joinable()) drain_ = std::thread([this] { drain(); });
                    // The wake-up and its seam belong together.
                    wake_.notify_one();
#if defined(NEOGRAPH_PROGRAM_TESTING)
                    if (hooks_.woken) hooks_.woken();
#endif
                } catch (...) {
                    // Nothing will take what is queued (while the queue is open, "in flight" is cleared only with the
                    // queue empty, so that is this publication alone): it gets the error, and the next publication
                    // starts the drain again. It is answered while the lock is held, so that its caller cannot destroy
                    // the store before this thread is done.
                    const auto error = std::current_exception();
                    failed.emplace();
                    failed->swap(queue_);
                    in_flight_ = false;
                    for (auto& unstarted : *failed) {
                        unstarted->outcome->error = error;
                        answer(std::move(unstarted), hooks_);
                    }
                }
            }
        }
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (visible) visible();
#endif
    release_orphans(std::move(orphans));
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (enqueued) enqueued();
#endif
}

void PublicationQueue::drain() noexcept {
    // Made when the drain starts, so that the close allocates nothing for the publications it answers but their posts.
    std::deque<std::shared_ptr<Entry>> unstarted;
    std::unique_lock                   lock(mutex_);
    for (;;) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (!in_flight_ && !closing_) call_queue_hook_that_must_not_throw(hooks_.waiting);
#endif
        wake_.wait(lock, [&] { return in_flight_ || closing_; });
        if (closing_) break;
        lock.unlock();
        drain_batches();
        lock.lock();
    }
    // Closed: the batch in flight has ended; what is still queued never started. Each gets the one closed error.
    unstarted.swap(queue_);
    in_flight_       = false;
    const Seams seams = hooks_;
    lock.unlock();
    for (auto& queued : unstarted) {
        queued->outcome->error = closed_;
        answer(std::move(queued), seams);
    }
}

void PublicationQueue::drain_batches() noexcept {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::function<void()> idle;
#endif
    std::vector<std::shared_ptr<Entry>> batch;
    std::exception_ptr                  drain_error;
    try {
        for (;;) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
            std::size_t queued = 0;
#endif
            {
                std::lock_guard lock(mutex_);
                // A closed queue is left to drain(), which answers what is still in it.
                if (queue_.empty() || closing_) {
                    in_flight_ = false;
#if defined(NEOGRAPH_PROGRAM_TESTING)
                    idle = hooks_.idle;
#endif
                    break;
                }
#if defined(NEOGRAPH_PROGRAM_TESTING)
                drain_hooks_ = hooks_;
                queued       = queue_.size();
#endif
            }
#if defined(NEOGRAPH_PROGRAM_TESTING)
            if (drain_hooks_.before_batch) drain_hooks_.before_batch(queued);
#endif
            {
                // Only the drain takes from the queue, so it still holds at least the publication it saw.
                std::lock_guard lock(mutex_);
                if (closing_) {
                    in_flight_ = false;
                    break;
                }
                std::size_t                                   bytes = 0;
                std::set<std::pair<std::string, std::string>> runs;
                while (!queue_.empty() && batch.size() < caps_.max_batch_members) {
                    const auto& next = *queue_.front();
                    if (!batch.empty() &&
                        (bytes > caps_.max_batch_bytes || next.bytes > caps_.max_batch_bytes - bytes))
                        break;
                    // A batch publishes each run at most once: it ends before a run that would repeat.
                    if (!runs.emplace(next.call.owner_scope, next.call.publication.run_record.run_id()).second) break;
                    bytes += next.bytes;
#if defined(NEOGRAPH_PROGRAM_TESTING)
                    call_queue_hook_that_must_not_throw(drain_hooks_.taken, next.call);
#endif
                    batch.push_back(std::move(queue_.front()));
                    queue_.pop_front();
                }
#if defined(NEOGRAPH_PROGRAM_TESTING)
                // A batch holds 1 to the member cap publications: its count was allocated with the queue.
                ++batch_size_counts_[batch.size() - 1];
#endif
            }
            run_batch(batch);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            // The members' answers are set: a hook here cannot change one.
            call_queue_hook_that_must_not_throw(drain_hooks_.after_batch, batch.size());
#endif
            // An answered entry leaves the batch at once (the answer takes it), so a throw below answers each once.
            for (auto& entry : batch) answer(std::move(entry), drain_hooks_);
            batch.clear();
        }
    } catch (...) {
        drain_error = std::current_exception();
    }
    if (drain_error) {
        // A throw of the drain itself (not of a batch call, which answers its own errors): every publication it holds
        // or that is queued gets the error, and "in flight" is released so that the next publication starts it again.
        // Answered once the drain dropped its own reference to the error, so that the error is released on a caller's
        // side too.
        std::deque<std::shared_ptr<Entry>> queued;
        {
            std::lock_guard lock(mutex_);
            queued.swap(queue_);
            in_flight_ = false;
#if defined(NEOGRAPH_PROGRAM_TESTING)
            idle = hooks_.idle;
#endif
        }
        for (auto& entry : batch) {
            if (entry) entry->outcome->error = drain_error;
        }
        for (auto& entry : queued) entry->outcome->error = drain_error;
        drain_error = nullptr;
        for (auto& entry : batch) {
            if (entry) answer(std::move(entry), drain_hooks_);
        }
        for (auto& entry : queued) answer(std::move(entry), drain_hooks_);
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    call_queue_hook_that_must_not_throw(idle);
#endif
}

void PublicationQueue::run_batch(std::vector<std::shared_ptr<Entry>>& batch) {
    // The batch call takes its members by value: it gets copies, so that what the callers' calls hold is released on
    // their side. Its results take their errors to the entries, and the drain keeps no reference to any of them.
    std::vector<PreparedPublicationCall> calls;
    calls.reserve(batch.size());
    for (const auto& entry : batch) calls.push_back(PreparedPublicationCall{entry->call, entry->vouched, nullptr});
    std::vector<ProgramPublicationMemberResult> results;
    try {
        results = batch_(*store_, std::move(calls));
        // One result per member, in member order. A call that answered another number broke that: every member gets
        // the one typed error, and none is answered from a result that may be another member's.
        if (results.size() != batch.size()) throw PublicationBatchAnswerCountMismatch();
    } catch (...) {
        // The call itself refused (it answers no member): every member gets its error.
        const auto error = std::current_exception();
        for (auto& entry : batch) entry->outcome->error = error;
        return;
    }
    for (std::size_t i = 0; i < batch.size(); ++i) {
        batch[i]->outcome->result = results[i].result;
        batch[i]->outcome->error  = std::move(results[i].error);
    }
}

void PublicationQueue::answer(std::shared_ptr<Entry> entry, [[maybe_unused]] const Seams& seams) noexcept {
    // The answer is taken out first. Then, under the entry's lock, the entry is marked answered, and the queue learns
    // whether the caller's frame ended before: then it no longer holds the entry, and the entry, with what it carries,
    // is kept for a caller's thread or close() to release. A frame that ends after the mark takes what the entry
    // carries out of it on its own thread (FrameEnd in publish()), so that this reference, when it is dropped last (a
    // HostLoop destroyed the frame right after the mark), releases an entry that holds none of it.
    auto handoff  = std::move(entry->handoff);
    auto executor = std::move(entry->executor);
    auto resume   = std::move(entry->resume);
    bool frame_gone = false;
    {
        const std::lock_guard lock(entry->release_lock);
        entry->answered = true;
        frame_gone      = entry->frame_gone;
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    call_queue_hook_that_must_not_throw(seams.answer_marked);
#endif
    if (frame_gone) keep_orphan(std::move(entry));
    entry.reset();
#if defined(NEOGRAPH_PROGRAM_TESTING)
    answered_.fetch_add(1, std::memory_order_acq_rel);
#endif
    if (handoff) {
        handoff->finish();
        handoff.reset();
        return;
    }
    try {
#if defined(NEOGRAPH_PROGRAM_TESTING)
        if (seams.post) seams.post();
#endif
        post_queued_publication_answer(executor, std::move(resume));
    } catch (...) {
        // The answer cannot be posted (only an allocation fails there): the caller is not resumed. Dropping its
        // continuation unwinds its coroutine through the caller's own executor (asio posts that unwinding), so a frame
        // holding the last reference to the store never ends on the drain's thread.
        executor = {};
        resume.reset();
    }
}

void PublicationQueue::close() noexcept {
    if (opened_.inherited()) return;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    std::function<void()> closing;
#endif
    std::thread drain;
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
#if defined(NEOGRAPH_PROGRAM_TESTING)
        closing = hooks_.closing;
#endif
        drain = std::move(drain_);
    }
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (closing) closing();
#endif
    wake_.notify_all();
    if (drain.joinable()) drain.join();
    release_orphans(take_orphans());
}

void PublicationQueue::keep_orphan(std::shared_ptr<Entry> entry) noexcept {
    const std::lock_guard lock(orphans_mutex_);
    entry->next_orphan = std::move(orphans_);
    orphans_           = std::move(entry);
}

std::shared_ptr<PublicationQueue::Entry> PublicationQueue::take_orphans() noexcept {
    const std::lock_guard lock(orphans_mutex_);
    return std::move(orphans_);
}

void PublicationQueue::release_orphans(std::shared_ptr<Entry> orphans) noexcept {
    // One at a time, so that a long list is not released by recursion.
    while (orphans) {
        auto next = std::move(orphans->next_orphan);
        orphans   = std::move(next);
    }
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
void PublicationQueue::set_hooks(const PublicationQueueTestHooks& hooks) {
    std::lock_guard lock(mutex_);
    hooks_ = hooks;
}

std::map<std::size_t, std::uint64_t> PublicationQueue::batch_sizes() const {
    std::lock_guard                      lock(mutex_);
    std::map<std::size_t, std::uint64_t> sizes;
    for (std::size_t i = 0; i < batch_size_counts_.size(); ++i) {
        if (batch_size_counts_[i] != 0) sizes.emplace(i + 1, batch_size_counts_[i]);
    }
    return sizes;
}

std::size_t PublicationQueue::batch_size_record_bytes() const {
    std::lock_guard lock(mutex_);
    return batch_size_counts_.capacity() * sizeof(std::uint64_t);
}

std::uint64_t PublicationQueue::answered() const noexcept { return answered_.load(std::memory_order_acquire); }

std::uint64_t PublicationQueue::preparations() const noexcept {
    return preparations_.load(std::memory_order_relaxed);
}

bool PublicationQueue::drain_started() const {
    std::lock_guard lock(mutex_);
    return drain_.joinable();
}

std::unique_lock<std::mutex> PublicationQueue::hold_lock() { return std::unique_lock<std::mutex>(mutex_); }

bool PublicationQueue::lock_is_free() {
    const std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    return lock.owns_lock();
}
#endif

// ── Runtime publication coalescing ──────────────────────────────────────────────────────────────────────────────

namespace {

std::atomic<RuntimeBatchEligibilityFn>       g_sqlite_runtime_batch_check{nullptr};
std::atomic<RuntimeBatchEligibilityFn>       g_postgres_runtime_batch_check{nullptr};
std::atomic<PostgresBatchDispatchFn>          g_postgres_batch_dispatch{nullptr};
std::atomic<PostgresPreparedBatchDispatchFn>  g_postgres_prepared_batch_dispatch{nullptr};
std::atomic<PostgresPreparedSingleDispatchFn> g_postgres_prepared_single_dispatch{nullptr};

constexpr std::size_t kRuntimeMaxBatchMembers = 32;
constexpr std::size_t kRuntimeMaxBatchBytes   = 4 * 1024 * 1024;

std::size_t estimate_publication_bytes(const ProgramPublicationCall& call) noexcept {
    const auto& p = call.publication;
    std::size_t bytes = 512 + call.owner_scope.size() + call.expected_journal_head.size() +
                        p.run_record.run_id().size() + p.journal_record.id.size();
    bytes += p.events.size() * 256U;
    bytes += p.effects.size() * 256U;
    bytes += p.commands.size() * 256U;
    bytes += p.hook_outbox_entries.size() * 256U;
    bytes += p.child_synthesis_records.size() * 256U;
    if (p.migration_plan) bytes += 512U;
    if (p.context_publication) bytes += 512U;
    if (p.child_relations) bytes += 512U;
    return bytes;
}

}  // namespace

void register_sqlite_runtime_batch_check(RuntimeBatchEligibilityFn fn) noexcept {
    g_sqlite_runtime_batch_check.store(fn, std::memory_order_release);
}

void register_postgres_runtime_batch_check(RuntimeBatchEligibilityFn fn) noexcept {
    g_postgres_runtime_batch_check.store(fn, std::memory_order_release);
}

void register_postgres_batch_dispatch(PostgresBatchDispatchFn fn) noexcept {
    g_postgres_batch_dispatch.store(fn, std::memory_order_release);
}

void register_postgres_prepared_batch_dispatch(PostgresPreparedBatchDispatchFn fn) noexcept {
    g_postgres_prepared_batch_dispatch.store(fn, std::memory_order_release);
}

void register_postgres_prepared_single_dispatch(PostgresPreparedSingleDispatchFn fn) noexcept {
    g_postgres_prepared_single_dispatch.store(fn, std::memory_order_release);
}

std::optional<std::vector<ProgramPublicationMemberResult>> try_dispatch_postgres_batch(
    SyncProgramTransitionStore& store, std::vector<ProgramPublicationCall>& calls) {
    if (auto* fn = g_postgres_batch_dispatch.load(std::memory_order_acquire)) {
        return fn(store, calls);
    }
    return std::nullopt;
}

std::optional<std::vector<ProgramPublicationMemberResult>> try_dispatch_postgres_prepared_batch(
    SyncProgramTransitionStore& store, std::vector<PreparedPublicationCall>& calls) {
    if (auto* fn = g_postgres_prepared_batch_dispatch.load(std::memory_order_acquire)) {
        return fn(store, calls);
    }
    return std::nullopt;
}

std::optional<ProgramPublicationMemberResult> try_dispatch_postgres_prepared_single(
    SyncProgramTransitionStore& store, PreparedPublicationCall& call) {
    if (auto* fn = g_postgres_prepared_single_dispatch.load(std::memory_order_acquire)) {
        return fn(store, call);
    }
    return std::nullopt;
}

class RuntimePublicationCoalescer : public std::enable_shared_from_this<RuntimePublicationCoalescer> {
public:
    RuntimePublicationCoalescer(SyncProgramTransitionStore& store, bool is_postgres)
        : store_(&store),
          is_postgres_(is_postgres),
          closed_(std::make_exception_ptr(ProgramTransitionStoreClosed())) {}

    ~RuntimePublicationCoalescer() { close(); }
    RuntimePublicationCoalescer(const RuntimePublicationCoalescer&)            = delete;
    RuntimePublicationCoalescer& operator=(const RuntimePublicationCoalescer&) = delete;

    void add_active_writer() noexcept {
        std::lock_guard lock(mutex_);
        runtime_tracked_ = true;
        ++active_writers_;
        runtime_tracked_hint_.store(true, std::memory_order_relaxed);
        active_writers_hint_.store(active_writers_, std::memory_order_relaxed);
    }

    void remove_active_writer() noexcept {
        {
            std::lock_guard lock(mutex_);
            if (active_writers_ > 0) --active_writers_;
            active_writers_hint_.store(active_writers_, std::memory_order_relaxed);
        }
        wake_.notify_one();
    }

    bool pause_active_writer() noexcept {
        bool paused = false;
        {
            std::lock_guard lock(mutex_);
            if (active_writers_ > 0) {
                --active_writers_;
                active_writers_hint_.store(active_writers_, std::memory_order_relaxed);
                paused = true;
            }
        }
        if (paused) wake_.notify_one();
        return paused;
    }

    void close() noexcept {
        if (opened_.inherited()) return;
        std::thread drain;
        {
            std::lock_guard lock(mutex_);
            closing_ = true;
            drain    = std::move(drain_);
        }
        wake_.notify_all();
        if (drain.joinable()) drain.join();
        release_orphans(take_orphans());
    }

    asio::awaitable<ProgramTransitionPublishResult> publish(std::shared_ptr<ProgramTransitionStore> store,
                                                            ProgramPublicationCall                  call) {
        opened_.check("ProgramTransitionStore");
        std::optional<record_v3::VouchedText> prepped_vouched;
        std::exception_ptr                    prepped_error;
        bool                                  prepped_done = false;
        const bool                            should_preprepare =
            is_postgres_ && (!runtime_tracked_hint_.load(std::memory_order_relaxed) ||
                             active_writers_hint_.load(std::memory_order_relaxed) > 1);
        if (should_preprepare) {
            try {
                prepped_vouched = detail::transition::prepare_vouched_transition(
                    call.owner_scope, call.expected_journal_head, call.expected_fence, call.publication, nullptr,
                    nullptr, call.expected_lease ? &*call.expected_lease : nullptr,
                    call.next_lease ? &*call.next_lease : nullptr);
                if (prepped_vouched && preparsed_in_flight_) {
                    std::size_t cur      = preparsed_in_flight_->load(std::memory_order_relaxed);
                    bool        reserved = false;
                    while (cur < kMaxPreparsedInFlight) {
                        if (preparsed_in_flight_->compare_exchange_weak(
                                cur, cur + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                            reserved = true;
                            break;
                        }
                    }
                    if (reserved) {
                        prepped_vouched->preparse_best_effort(preparsed_in_flight_);
                    }
                }
            } catch (...) {
                prepped_error = std::current_exception();
            }
            prepped_done = true;
        }
        const std::size_t bytes =
            prepped_vouched ? prepped_vouched->text().size() : estimate_publication_bytes(call);
        auto entry        = std::make_shared<Entry>(std::move(store), std::move(call), bytes);
        entry->vouched    = std::move(prepped_vouched);
        entry->prep_error = std::move(prepped_error);
        entry->prep_done  = prepped_done;
        struct FrameEnd {
            explicit FrameEnd(Entry& entry_of_frame) noexcept : ended(entry_of_frame) {}
            Entry& ended;
            ~FrameEnd() {
                std::shared_ptr<ProgramTransitionStore> carried_store;
                std::optional<ProgramPublicationCall>   carried_call;
                std::optional<record_v3::VouchedText>   carried_vouched;
                std::exception_ptr                      carried_prep_error;
                std::shared_ptr<Entry::Outcome>         carried_outcome;
                const std::lock_guard                   lock(ended.release_lock);
                if (!ended.answered) {
                    ended.frame_gone = true;
                    return;
                }
                carried_store = std::move(ended.store);
                carried_call.emplace(std::move(ended.call));
                carried_vouched    = std::move(ended.vouched);
                carried_prep_error = std::move(ended.prep_error);
                carried_outcome    = std::move(ended.outcome);
            }
            FrameEnd(const FrameEnd&)            = delete;
            FrameEnd& operator=(const FrameEnd&) = delete;
        };
        const FrameEnd frame_end{*entry};
        auto           outcome = std::make_shared<Entry::Outcome>();
        entry->outcome         = outcome;
        auto caller_executor   = co_await asio::this_coro::executor;
        std::optional<asio::executor_work_guard<asio::any_io_executor>> caller_work;
        if (!async::is_host_pumped(caller_executor)) caller_work.emplace(caller_executor);
        auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
        co_await asio::async_initiate<decltype(completion_token), void()>(
            [this, self = shared_from_this(), entry, caller_executor](auto handler) mutable {
                auto slot = asio::get_associated_cancellation_slot(handler);
                if (async::is_host_pumped(caller_executor)) {
                    entry->handoff =
                        async::detail::LoopHandoff::open(caller_executor, async::detail::Resume(std::move(handler)));
                } else {
                    entry->executor = caller_executor;
                    entry->resume   = std::make_shared<async::detail::Resume>(std::move(handler));
                }
                if (slot.is_connected()) {
                    std::weak_ptr<RuntimePublicationCoalescer> weak_self  = self;
                    std::weak_ptr<Entry>                       weak_entry = entry;
                    slot.assign([weak_self, weak_entry](asio::cancellation_type type) {
                        if (type == asio::cancellation_type::none) return;
                        auto coalescer = weak_self.lock();
                        auto target    = weak_entry.lock();
                        if (!coalescer || !target) return;
                        bool notify_empty = false;
                        {
                            std::lock_guard lock(coalescer->mutex_);
                            if (target->queue_state != Entry::QueueState::Pending &&
                                target->queue_state != Entry::QueueState::Queued) {
                                return;
                            }
                            if (target->queue_state == Entry::QueueState::Queued) {
                                auto it = std::find(coalescer->queue_.begin(), coalescer->queue_.end(), target);
                                if (it != coalescer->queue_.end()) coalescer->queue_.erase(it);
                                notify_empty = coalescer->queue_.empty();
                            }
                            target->queue_state = Entry::QueueState::Answered;
                        }
                        if (notify_empty) coalescer->wake_.notify_one();
                        target->outcome->error =
                            std::make_exception_ptr(asio::system_error(asio::error::operation_aborted));
                        coalescer->answer(std::move(target));
                    });
                }
                enqueue(entry);
            },
            completion_token);
        if (outcome->error) std::rethrow_exception(outcome->error);
        co_return outcome->result;
    }

private:
    struct Entry {
        enum class QueueState : std::uint8_t { Pending, Queued, Dispatched, Answered };

        Entry(std::shared_ptr<ProgramTransitionStore> owning_store, ProgramPublicationCall queued, std::size_t sz)
            : store(std::move(owning_store)), call(std::move(queued)), bytes(sz) {}

        struct Outcome {
            ProgramTransitionPublishResult result = ProgramTransitionPublishResult::Conflict;
            std::exception_ptr             error;
        };

        std::shared_ptr<ProgramTransitionStore>     store;
        ProgramPublicationCall                      call;
        std::optional<record_v3::VouchedText>       vouched;
        std::exception_ptr                          prep_error;
        bool                                        prep_done   = false;
        std::size_t                                 bytes       = 0;
        QueueState                                  queue_state = QueueState::Pending;
        std::shared_ptr<Outcome>                    outcome;
        std::shared_ptr<async::detail::LoopHandoff> handoff;
        asio::any_io_executor                       executor;
        std::shared_ptr<async::detail::Resume>      resume;

        std::mutex             release_lock;
        bool                   answered   = false;
        bool                   frame_gone = false;
        std::shared_ptr<Entry> next_orphan;
    };

    void enqueue(std::shared_ptr<Entry> entry) {
        std::optional<std::deque<std::shared_ptr<Entry>>> failed;
        std::shared_ptr<Entry>                            closed_entry;
        std::shared_ptr<Entry>                            orphans;
        {
            std::lock_guard lock(mutex_);
            orphans = take_orphans();
            if (entry->queue_state != Entry::QueueState::Answered) {
                bool queued = false;
                try {
                    if (!closing_) {
                        entry->queue_state = Entry::QueueState::Queued;
                        queue_.push_back(entry);
                        queued = true;
                    }
                } catch (...) {
                    entry->queue_state    = Entry::QueueState::Answered;
                    entry->outcome->error = std::current_exception();
                    closed_entry          = std::move(entry);
                }
                if (!queued && !closed_entry) {
                    entry->queue_state    = Entry::QueueState::Answered;
                    entry->outcome->error = closed_;
                    closed_entry          = std::move(entry);
                } else if (queued && !in_flight_) {
                    in_flight_ = true;
                    try {
                        if (!drain_.joinable()) drain_ = std::thread([this] { drain(); });
                        wake_.notify_one();
                    } catch (...) {
                        const auto error = std::current_exception();
                        failed.emplace();
                        failed->swap(queue_);
                        in_flight_ = false;
                        for (auto& unstarted : *failed) {
                            unstarted->queue_state    = Entry::QueueState::Answered;
                            unstarted->outcome->error = error;
                        }
                    }
                } else if (queued) {
                    wake_.notify_one();
                }
            }
        }
        release_orphans(std::move(orphans));
        if (closed_entry) answer(std::move(closed_entry));
        if (failed) {
            for (auto& unstarted : *failed) answer(std::move(unstarted));
        }
    }

    void drain() noexcept {
        std::deque<std::shared_ptr<Entry>> unstarted;
        std::unique_lock                   lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return in_flight_ || closing_; });
            if (closing_) break;
            lock.unlock();
            drain_batches();
            lock.lock();
        }
        unstarted.swap(queue_);
        for (auto& queued : unstarted) {
            queued->queue_state    = Entry::QueueState::Answered;
            queued->outcome->error = closed_;
        }
        in_flight_ = false;
        lock.unlock();
        for (auto& queued : unstarted) answer(std::move(queued));
    }

    void drain_batches() noexcept {
        std::vector<std::shared_ptr<Entry>> batch;
        std::exception_ptr                  drain_error;
        try {
            for (;;) {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    const auto current_target = [&]() noexcept -> std::size_t {
                        if (!runtime_tracked_) return kRuntimeMaxBatchMembers;
                        if (active_writers_ <= 1) return 1;
                        return std::min<std::size_t>(kRuntimeMaxBatchMembers, active_writers_);
                    };
                    const auto step_us = (!runtime_tracked_ || !is_postgres_)
                                             ? std::chrono::microseconds(150)
                                             : std::chrono::microseconds(1200);
                    const auto cap_us  = (!runtime_tracked_ || !is_postgres_)
                                             ? std::chrono::microseconds(1000)
                                             : std::chrono::microseconds(5000);
                    if (!closing_ && !queue_.empty() && queue_.size() < current_target()) {
                        const auto deadline = std::chrono::steady_clock::now() + cap_us;
                        while (!closing_ && !queue_.empty() && queue_.size() < current_target()) {
                            const std::size_t prev_size = queue_.size();
                            const auto        now       = std::chrono::steady_clock::now();
                            if (now >= deadline) break;
                            const auto step_deadline = std::min(deadline, now + step_us);
                            wake_.wait_until(lock, step_deadline, [&] {
                                return closing_ || queue_.size() != prev_size ||
                                       queue_.size() >= current_target();
                            });
                            if (closing_ || queue_.size() >= current_target() || queue_.size() == prev_size) break;
                        }
                    }
                    if (queue_.empty() || closing_) {
                        in_flight_ = false;
                        break;
                    }
                    std::string                                   batch_owner;
                    std::size_t                                   bytes = 0;
                    std::set<std::pair<std::string, std::string>> runs;
                    while (!queue_.empty() && batch.size() < kRuntimeMaxBatchMembers) {
                        const auto& next = *queue_.front();
                        if (!batch.empty()) {
                            if (next.call.owner_scope != batch_owner) break;
                            if (bytes > kRuntimeMaxBatchBytes || next.bytes > kRuntimeMaxBatchBytes - bytes) break;
                        } else {
                            batch_owner = next.call.owner_scope;
                        }
                        if (!runs.emplace(next.call.owner_scope, next.call.publication.run_record.run_id()).second) {
                            break;
                        }
                        bytes += next.bytes;
                        queue_.front()->queue_state = Entry::QueueState::Dispatched;
                        batch.push_back(std::move(queue_.front()));
                        queue_.pop_front();
                    }
                }
                run_batch(batch);
                for (auto& entry : batch) answer(std::move(entry));
                batch.clear();
            }
        } catch (...) {
            drain_error = std::current_exception();
        }
        if (drain_error) {
            std::deque<std::shared_ptr<Entry>> queued;
            {
                std::lock_guard lock(mutex_);
                queued.swap(queue_);
                for (auto& entry : queued) entry->queue_state = Entry::QueueState::Answered;
                in_flight_ = false;
            }
            for (auto& entry : batch) {
                if (entry) entry->outcome->error = drain_error;
            }
            for (auto& entry : queued) entry->outcome->error = drain_error;
            drain_error = nullptr;
            for (auto& entry : batch) {
                if (entry) answer(std::move(entry));
            }
            for (auto& entry : queued) answer(std::move(entry));
        }
    }

    void run_batch(std::vector<std::shared_ptr<Entry>>& batch) {
        if (batch.size() == 1) {
            auto& entry = batch[0];
            try {
                if (is_postgres_ && entry->prep_done) {
                    PreparedPublicationCall prepared{std::move(entry->call), std::move(entry->vouched),
                                                     std::move(entry->prep_error)};
                    if (auto pg_result = try_dispatch_postgres_prepared_single(*store_, prepared)) {
                        entry->outcome->result = pg_result->result;
                        entry->outcome->error  = std::move(pg_result->error);
                        return;
                    }
                    entry->call = std::move(prepared.call);
                }
                auto& call = entry->call;
                if (call.expected_lease || call.next_lease) {
                    entry->outcome->result = store_->compare_publish_execution_sync(
                        call.owner_scope, call.expected_journal_head, call.expected_fence,
                        std::move(call.publication), std::move(call.expected_lease), std::move(call.next_lease));
                } else {
                    entry->outcome->result = store_->compare_publish_sync(
                        call.owner_scope, call.expected_journal_head, call.expected_fence,
                        std::move(call.publication));
                }
            } catch (...) {
                entry->outcome->error = std::current_exception();
            }
            return;
        }
        const bool all_prepped = is_postgres_ && std::all_of(batch.begin(), batch.end(), [](const auto& e) {
                                     return e->prep_done;
                                 });
        std::vector<ProgramPublicationMemberResult> results;
        try {
            if (all_prepped) {
                std::vector<PreparedPublicationCall> prepared;
                prepared.reserve(batch.size());
                for (auto& entry : batch) {
                    prepared.push_back(PreparedPublicationCall{std::move(entry->call), std::move(entry->vouched),
                                                               std::move(entry->prep_error)});
                }
                if (auto pg_results = try_dispatch_postgres_prepared_batch(*store_, prepared)) {
                    detail::note_store_method(detail::StoreMethod::ComparePublishBatch);
                    results = std::move(*pg_results);
                } else {
                    std::vector<ProgramPublicationCall> calls;
                    calls.reserve(prepared.size());
                    for (auto& item : prepared) calls.push_back(std::move(item.call));
                    results = store_->compare_publish_batch_sync(std::move(calls));
                }
            } else {
                std::vector<ProgramPublicationCall> calls;
                calls.reserve(batch.size());
                for (auto& entry : batch) {
                    entry->vouched.reset();
                    calls.push_back(std::move(entry->call));
                }
                results = store_->compare_publish_batch_sync(std::move(calls));
            }
            if (results.size() != batch.size()) throw PublicationBatchAnswerCountMismatch();
        } catch (...) {
            const auto error = std::current_exception();
            for (auto& entry : batch) entry->outcome->error = error;
            return;
        }
        for (std::size_t i = 0; i < batch.size(); ++i) {
            batch[i]->outcome->result = results[i].result;
            batch[i]->outcome->error  = std::move(results[i].error);
        }
    }

    void answer(std::shared_ptr<Entry> entry) noexcept {
        auto handoff    = std::move(entry->handoff);
        auto executor   = std::move(entry->executor);
        auto resume     = std::move(entry->resume);
        bool frame_gone = false;
        {
            const std::lock_guard lock(entry->release_lock);
            entry->answered = true;
            frame_gone      = entry->frame_gone;
        }
        if (frame_gone) keep_orphan(std::move(entry));
        entry.reset();
        if (handoff) {
            handoff->finish();
            handoff.reset();
            return;
        }
        try {
            post_queued_publication_answer(executor, std::move(resume));
        } catch (...) {
            executor = {};
            resume.reset();
        }
    }

    void keep_orphan(std::shared_ptr<Entry> entry) noexcept {
        const std::lock_guard lock(orphans_mutex_);
        entry->next_orphan = std::move(orphans_);
        orphans_           = std::move(entry);
    }

    std::shared_ptr<Entry> take_orphans() noexcept {
        const std::lock_guard lock(orphans_mutex_);
        return std::move(orphans_);
    }

    static void release_orphans(std::shared_ptr<Entry> orphans) noexcept {
        while (orphans) {
            auto next = std::move(orphans->next_orphan);
            orphans   = std::move(next);
        }
    }

    neograph::detail::OpenedInProcess   opened_;
    SyncProgramTransitionStore*         store_;
    bool                                is_postgres_     = false;
    mutable std::mutex                  mutex_;
    std::condition_variable             wake_;
    std::deque<std::shared_ptr<Entry>>  queue_;
    bool                                in_flight_       = false;
    bool                                closing_         = false;
    bool                                runtime_tracked_ = false;
    std::size_t                         active_writers_  = 0;
    static constexpr std::size_t              kMaxPreparsedInFlight = 16;
    std::atomic<bool>                         runtime_tracked_hint_{false};
    std::atomic<std::size_t>                  active_writers_hint_{0};
    std::shared_ptr<std::atomic<std::size_t>> preparsed_in_flight_ = std::make_shared<std::atomic<std::size_t>>(0);
    std::exception_ptr                  closed_;
    std::thread                         drain_;
    std::mutex                          orphans_mutex_;
    std::shared_ptr<Entry>              orphans_;
};

std::shared_ptr<RuntimePublicationCoalescer> make_runtime_publication_coalescer(
    const std::shared_ptr<ProgramTransitionStore>& store) {
#if !NEOGRAPH_BUILD_THREADS
    (void)store;
    return nullptr;
#else
    if (!store) return nullptr;
    auto* sync = dynamic_cast<SyncProgramTransitionStore*>(store.get());
    if (!sync) return nullptr;
    const auto sqlite_check = g_sqlite_runtime_batch_check.load(std::memory_order_acquire);
    const auto pg_check     = g_postgres_runtime_batch_check.load(std::memory_order_acquire);
    const bool is_sqlite    = sqlite_check && sqlite_check(*store);
    const bool is_pg        = pg_check && pg_check(*store);
    if (!is_sqlite && !is_pg) return nullptr;
    return std::make_shared<RuntimePublicationCoalescer>(*sync, is_pg);
#endif
}

void coalescer_add_active_writer(const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept {
    if (coalescer) coalescer->add_active_writer();
}

void coalescer_remove_active_writer(const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept {
    if (coalescer) coalescer->remove_active_writer();
}

bool coalescer_pause_active_writer(const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept {
    return coalescer ? coalescer->pause_active_writer() : false;
}

asio::awaitable<ProgramTransitionPublishResult> coalesced_compare_publish(
    const std::shared_ptr<RuntimePublicationCoalescer>& coalescer,
    std::shared_ptr<ProgramTransitionStore>            store,
    ProgramPublicationCall                             call) {
    const std::shared_ptr<RuntimePublicationCoalescer> keep_coalescer = coalescer;
    if (!keep_coalescer) {
        if (call.expected_lease || call.next_lease) {
            co_return co_await store->compare_publish_execution(
                call.owner_scope, call.expected_journal_head, call.expected_fence,
                std::move(call.publication), std::move(call.expected_lease), std::move(call.next_lease));
        }
        co_return co_await store->compare_publish(
            call.owner_scope, call.expected_journal_head, call.expected_fence, std::move(call.publication));
    }
    co_return co_await keep_coalescer->publish(std::move(store), std::move(call));
}

}  // namespace detail

}  // namespace neograph::program

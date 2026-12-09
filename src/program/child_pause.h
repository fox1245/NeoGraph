#pragma once

// A run that waits on a child which paused on an interrupt or ambiguous effect.
//
// A parent whose JavaScript command or typed plan awaits a child ends Interrupted when the child does,
// or AmbiguousEffect when an awaited child leaves an effect ambiguous. The question or ambiguous effect
// belongs to the child, whose run is the one to resume or reconcile; the parent is matched to the
// child(ren) it awaits by the identity of the awaited spawn operation and child run id, never by
// comparing interrupt payloads.

#include <neograph/program/child_relation.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>

#include "canonical_json.h"
#include "transition_validator.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace neograph::program::detail {

inline void collect_awaited_spawn_operations(
    const JavaScriptCommand&         command,
    const std::string&               operation_id,
    const std::optional<json>&       settled_members,
    bool                             under_await,
    std::vector<std::string>&        out,
    std::size_t                      depth = 0) {
    if (depth > 32) return;
    if (command.kind() == JavaScriptCommandKind::Spawn) {
        if (under_await) out.push_back(operation_id);
        return;
    }
    const auto arguments = command.arguments();
    if (command.kind() == JavaScriptCommandKind::Await) {
        if (arguments.contains("command")) {
            collect_awaited_spawn_operations(
                JavaScriptCommand::from_json(arguments.at("command")),
                operation_id + "/await", settled_members, true, out, depth + 1);
        }
        return;
    }
    if (command.kind() == JavaScriptCommandKind::Join) {
        if (!arguments.contains("members") || !arguments.at("members").is_array()) return;
        const auto& members = arguments.at("members");
        for (std::size_t index = 0; index < members.size(); ++index) {
            const auto member_op = operation_id + "/member/" + std::to_string(index);
            if (settled_members && settled_members->is_object() &&
                settled_members->contains(member_op))
                continue;
            collect_awaited_spawn_operations(
                JavaScriptCommand::from_json(members.at(index)),
                member_op, settled_members, under_await, out, depth + 1);
        }
    }
}

inline bool child_matches_spawn_operation(const ProgramRunRecord&   run,
                                          const ProgramChildRecord& child,
                                          std::string_view          operation_id) {
    const auto expected_run_id = sha256_identity(
        "program-dsl-child/v1",
        canonical_json_bytes(json{{"owner_scope", run.owner_scope()},
                                  {"parent_run_id", run.run_id()},
                                  {"parent_program_version_id", run.program_version_id()},
                                  {"link_id", child.link_id},
                                  {"operation_id", std::string(operation_id)},
                                  {"execution_key", std::string(operation_id)}}));
    if (child.child_run_id == expected_run_id) return true;
    const auto expected_trace = run.invocation().correlation_id + ":" +
                                std::string(operation_id) + ":" + std::string(operation_id);
    if (child.invocation.trace_id == expected_trace) return true;
    const auto trace_prefix = run.invocation().correlation_id + ":" +
                              std::string(operation_id) + ":";
    const auto trace_suffix = ":" + std::string(operation_id) + ":0";
    return child.invocation.trace_id.starts_with(trace_prefix) &&
           child.invocation.trace_id.ends_with(trace_suffix);
}

inline bool is_paused_continuation_state(ContinuationState state) noexcept {
    return state == ContinuationState::Interrupted || state == ContinuationState::AmbiguousEffect;
}

inline std::vector<ProgramChildRecord> match_js_awaited_children(
    const ProgramRunRecord&                      run,
    const ProgramJavaScriptCommandJournalEntry&  latest_command,
    const std::vector<ProgramChildRelation>&     rows) {
    std::vector<ProgramChildRecord> paused;
    std::vector<std::string>        awaited_spawns;
    collect_awaited_spawn_operations(
        latest_command.command(),
        "root.javascript." + std::to_string(latest_command.command_ordinal()),
        latest_command.settled_members(), false, awaited_spawns);
    if (awaited_spawns.empty() || rows.empty()) return paused;
    std::unordered_set<std::string_view> awaited_ops(awaited_spawns.begin(), awaited_spawns.end());
    const std::string                    corr_colon = run.invocation().correlation_id + ":";
    const auto trace_matches_awaited = [&](std::string_view trace_id) -> bool {
        if (!trace_id.starts_with(corr_colon)) return false;
        const auto rest = trace_id.substr(corr_colon.size());
        // Path 2: trace_id == corr + ":" + op + ":" + op
        if ((rest.size() & 1U) == 1U) {
            const std::size_t half = rest.size() / 2;
            if (rest[half] == ':' && rest.substr(0, half) == rest.substr(half + 1) &&
                awaited_ops.contains(rest.substr(0, half))) {
                return true;
            }
        }
        // Path 3: trace_id.starts_with(corr + ":" + op + ":") && ends_with(":" + op + ":0")
        if (rest.size() >= 2 && rest.ends_with(":0")) {
            const auto inner = rest.substr(0, rest.size() - 2);
            if (awaited_ops.contains(inner)) return true;
            for (std::size_t pos = inner.find(':'); pos != std::string_view::npos;
                 pos             = inner.find(':', pos + 1)) {
                if (inner.size() > pos && inner[inner.size() - pos - 1] == ':' &&
                    inner.substr(inner.size() - pos) == inner.substr(0, pos) &&
                    awaited_ops.contains(inner.substr(0, pos))) {
                    return true;
                }
            }
        }
        return false;
    };
    std::unordered_map<std::string_view, std::unordered_set<std::string>> expected_ids_by_link;
    for (const auto& row : rows) {
        const auto& child = row.child();
        if (trace_matches_awaited(child.invocation.trace_id)) {
            paused.push_back(child);
            continue;
        }
        if (!is_sha256_identity(child.child_run_id)) continue;
        auto link_it = expected_ids_by_link.find(child.link_id);
        if (link_it == expected_ids_by_link.end()) {
            std::unordered_set<std::string> ids;
            ids.reserve(awaited_spawns.size());
            for (const auto& op : awaited_spawns) {
                ids.emplace(sha256_identity(
                    "program-dsl-child/v1",
                    canonical_json_bytes(json{
                        {"owner_scope", run.owner_scope()},
                        {"parent_run_id", run.run_id()},
                        {"parent_program_version_id", run.program_version_id()},
                        {"link_id", child.link_id},
                        {"operation_id", op},
                        {"execution_key", op}})));
            }
            link_it = expected_ids_by_link.emplace(child.link_id, std::move(ids)).first;
        }
        if (link_it->second.contains(child.child_run_id)) paused.push_back(child);
    }
    return paused;
}

inline std::vector<ProgramChildRecord> match_settled_entered_children(
    const ProgramRunRecord&                  run,
    const std::vector<ProgramChildRelation>& rows) {
    std::vector<ProgramChildRecord> paused;
    const auto                      settled = run.settled_branches();
    if (!settled || !settled->is_object()) return paused;
    std::unordered_map<std::string_view, const ProgramChildRecord*> first_row_by_child_id;
    first_row_by_child_id.reserve(rows.size());
    for (const auto& row : rows) {
        first_row_by_child_id.emplace(row.child_run_id(), &row.child());
    }
    std::unordered_set<std::string_view> seen_child_ids;
    seen_child_ids.reserve(settled->size());
    for (const auto& [operation_id, entry] : settled->items()) {
        (void)operation_id;
        if (!entry.is_object() || entry.value("kind", std::string{}) != "entered" ||
            !entry.contains("child_run_id") || !entry.at("child_run_id").is_string()) {
            continue;
        }
        const auto awaited_id = entry.at("child_run_id").get<std::string>();
        if (const auto found = first_row_by_child_id.find(awaited_id);
            found != first_row_by_child_id.end() &&
            seen_child_ids.insert(found->second->child_run_id).second) {
            paused.push_back(*found->second);
        }
    }
    return paused;
}

inline bool has_unsettled_matching_call_core(
    std::string_view                            run_id,
    const ProgramJavaScriptCommandJournalEntry& pending,
    const CoreCheckpointIdentity&               checkpoint) {
    const auto thread_for = [&](std::string_view operation_id) {
        std::string identity(run_id);
        identity.push_back('\0');
        identity.append(operation_id);
        identity.push_back('\0');
        identity.append(checkpoint.core_generation_id);
        return detail::sha256_identity("program-core-thread/v1", identity);
    };
    const auto& settled = pending.settled_members();
    const auto  matches = [&](const auto& self, const JavaScriptCommand& node,
                              const std::string& operation_id, std::size_t depth) -> bool {
        if (depth > 32) return false;
        if (node.kind() == JavaScriptCommandKind::CallCore) {
            const auto arguments = node.arguments();
            return arguments.contains("name") && arguments.at("name").is_string() &&
                   arguments.at("name").get<std::string>() == checkpoint.core_name &&
                   thread_for(operation_id) == checkpoint.core_thread_id;
        }
        const auto arguments = node.arguments();
        if (node.kind() == JavaScriptCommandKind::Await) {
            if (!arguments.contains("command")) return false;
            return self(self, JavaScriptCommand::from_json(arguments.at("command")),
                        operation_id + "/await", depth + 1);
        }
        if (node.kind() == JavaScriptCommandKind::Join) {
            if (!arguments.contains("members") || !arguments.at("members").is_array()) return false;
            const auto& members = arguments.at("members");
            for (std::size_t index = 0; index < members.size(); ++index) {
                const auto member_op = operation_id + "/member/" + std::to_string(index);
                if (settled && settled->is_object() && settled->contains(member_op)) continue;
                if (self(self, JavaScriptCommand::from_json(members.at(index)), member_op, depth + 1))
                    return true;
            }
        }
        return false;
    };
    return matches(matches, pending.command(),
                   "root.javascript." + std::to_string(pending.command_ordinal()), 0);
}

/// The children of `run` that its paused await waits on, matched by command/child identity among the relation
/// rows `rows` of the run. Empty for a run paused on a question or ambiguous effect of its own unless
/// `include_call_core_co_awaited` is true (used by cancellation guards).
inline std::vector<ProgramChildRecord> children_paused_on(
    const ProgramRunRecord&                                  run,
    const std::vector<ProgramChildRelation>&                 rows,
    const std::vector<ProgramJavaScriptCommandJournalEntry>& commands                    = {},
    const std::optional<ProgramJournalRecord>&               latest_journal              = std::nullopt,
    bool                                                     include_call_core_co_awaited = false) {
    if (!is_paused_continuation_state(run.continuation().state)) return {};
    if (run.continuation().state == ContinuationState::Interrupted && !commands.empty()) {
        const auto& latest_command = commands.back();
        if (!latest_command.pending()) return {};
        const bool reservation_released =
            latest_journal && latest_journal->inflight_reservation == RunBudget{};
        if (!include_call_core_co_awaited && reservation_released && run.exact_checkpoint() &&
            has_unsettled_matching_call_core(
                run.run_id(), latest_command, *run.exact_checkpoint())) {
            return {};
        }
        return match_js_awaited_children(run, latest_command, rows);
    }

    // Typed orchestration plan (or a JavaScript run that ended AmbiguousEffect waiting on awaited
    // child(ren)): an entered await records each child_run_id it waits on in settled_branches.
    // A JavaScript run whose own command ended AmbiguousEffect leaves settled_branches empty.
    return match_settled_entered_children(run, rows);
}

/// The children that a `Running` record currently awaits (for transitive ambiguous-descendant cancellation checks).
inline std::vector<ProgramChildRecord> children_awaited_by_running_record(
    const ProgramRunRecord&                                  run,
    const std::vector<ProgramChildRelation>&                 rows,
    const std::vector<ProgramJavaScriptCommandJournalEntry>& commands = {}) {
    if (run.continuation().state != ContinuationState::Running || rows.empty()) return {};
    if (!commands.empty()) {
        const auto& latest_command = commands.back();
        if (!latest_command.pending()) return {};
        return match_js_awaited_children(run, latest_command, rows);
    }
    std::vector<ProgramChildRecord>    awaited;
    std::unordered_set<std::string_view> seen_child_ids;
    seen_child_ids.reserve(rows.size());
    for (const auto& row : rows) {
        const auto& child = row.child();
        if (child.state == ProgramChildState::Dispatched &&
            seen_child_ids.insert(child.child_run_id).second) {
            awaited.push_back(child);
        }
    }
    for (auto& entered : match_settled_entered_children(run, rows)) {
        if (seen_child_ids.insert(entered.child_run_id).second) {
            awaited.push_back(std::move(entered));
        }
    }
    return awaited;
}

}  // namespace neograph::program::detail

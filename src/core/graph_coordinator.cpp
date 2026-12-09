#include <neograph/graph/coordinator.h>
#include <neograph/graph/state.h>
#include <neograph/hook_runtime.h>

#include "canonical_json.h"
#include "channel_write_codec.h"
#include "checkpoint_delta_internal.h"
#include "coordinator_delta_internal.h"
#include "graph_state_internal.h"
#include "run_context_runtime.h"
#include "managed_budget_journal.h"

#include <chrono>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <typeinfo>
#include <unordered_set>

namespace neograph::graph {

namespace detail {

struct CoordinatorDeltaState {
    std::mutex mutex;
    std::string parent_id;
    std::uint64_t parent_token = 0;
    std::uint64_t state_id     = 0;
    DurableChannelRevisions durable_revisions;
    std::string last_loaded_id;
    std::uint64_t last_loaded_token = 0;
};

}  // namespace detail

json detail::managed_budget_scope_metadata(const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    if (!lease) throw std::invalid_argument("Managed budget scope requires an owned lease");
    const auto& scope = lease->scope();
    return {{"schema", "neograph.graph-managed-bank-scope/v1"},
        {"owner_scope", scope.owner_scope}, {"thread_id", scope.thread_id},
        {"graph_identity", scope.graph_identity}, {"original_ceiling", scope.original_ceiling},
        {"original_deadline_ticks", scope.original_deadline_ticks ? json(*scope.original_deadline_ticks) : json()},
        {"deadline_clock_identity", scope.deadline_clock_identity}, {"bank_generation", lease->bank_generation()}};
}

namespace {

bool is_fenced_checkpoint_store(const CheckpointStore* store) noexcept {
    return store != nullptr && typeid(*store) == typeid(FencedCheckpointStore);
}

template <typename Fn>
decltype(auto) run_checkpoint_store_write(const CheckpointStore* store, Fn&& fn) {
    if (!is_fenced_checkpoint_store(store)) {
        return std::forward<Fn>(fn)();
    }
    try {
        return std::forward<Fn>(fn)();
    } catch (...) {
        detail::rethrow_as_checkpoint_write_store_error_if_transient(store);
    }
}

}  // namespace

[[noreturn]] void detail::rethrow_as_checkpoint_write_store_error_if_transient(
    const CheckpointStore* store) {
    try {
        throw;
    } catch (const CheckpointWriteFenceError&) {
        throw;
    } catch (const detail::CheckpointWriteStoreError&) {
        throw;
    } catch (const CancelledException&) {
        throw;
    } catch (const ::neograph::detail::JsonLimitExceeded&) {
        throw;
    } catch (const std::logic_error&) {
        throw;
    } catch (const std::bad_alloc&) {
        throw;
    } catch (const std::exception& error) {
        if (!is_fenced_checkpoint_store(store)) throw;
        throw detail::CheckpointWriteStoreError(error.what());
    } catch (...) {
        throw;
    }
}

namespace {

// ── PendingWrite <-> NodeResult serialization ─────────────────────────
// These helpers previously lived as file-local inlines inside
// graph_engine.cpp. They are the wire format between an in-memory
// NodeResult and the on-store PendingWrite record; moved here because
// only the coordinator drives both directions now.

inline json serialize_command(const std::optional<Command>& cmd, const std::shared_ptr<sp::NativeArchive>& archive,
                              bool native_custody = false, bool portable_without_archive = false) {
    if (!cmd) return json();
    return {{"goto_node", cmd->goto_node},
            {"updates", detail::serialize_channel_writes(
                cmd->updates, archive, native_custody, portable_without_archive)}};
}
inline std::optional<Command> deserialize_command(const json& j, const std::shared_ptr<sp::NativeArchive>& archive) {
    if (j.is_null() || !j.is_object()) return std::nullopt;
    Command c;
    c.goto_node = j.value("goto_node", std::string{});
    c.updates = detail::deserialize_channel_writes(j.value("updates", json::array()), archive);
    return c;
}

inline json serialize_sends(const std::vector<Send>& sends) {
    json arr = json::array();
    for (const auto& s : sends) {
        arr.push_back({{"target_node", s.target_node}, {"input", s.input}});
    }
    return arr;
}
inline std::vector<Send> deserialize_sends(const json& arr) {
    std::vector<Send> out;
    if (!arr.is_array()) return out;
    out.reserve(arr.size());
    for (const auto& item : arr) {
        Send s;
        s.target_node = item.value("target_node", std::string{});
        s.input       = item.contains("input") ? item["input"] : json();
        out.push_back(std::move(s));
    }
    return out;
}

inline PendingWrite make_pending_write(const std::string& task_id,
                                       const std::string& task_path,
                                       const std::string& node_name,
                                       const NodeResult&  nr,
                                       int step, const std::shared_ptr<sp::NativeArchive>& archive,
                                       bool native_custody, bool portable_without_archive = false) {
    PendingWrite pw;
    pw.task_id   = task_id;
    pw.task_path = task_path;
    pw.node_name = node_name;
    pw.writes = detail::serialize_channel_writes(nr.writes, archive, native_custody, portable_without_archive);
    pw.command = serialize_command(nr.command, archive, native_custody, portable_without_archive);
    if (native_custody) pw.native_result = std::make_shared<const NodeResult>(nr);
    pw.sends     = serialize_sends(nr.sends);
    pw.step      = step;
    pw.timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
    return pw;
}

inline NodeResult pending_to_node_result(const PendingWrite& pw, const std::shared_ptr<sp::NativeArchive>& archive) {
    if (pw.native_result) {
        const auto& original = *pw.native_result;
        if (pw.writes != detail::serialize_channel_writes(original.writes, {}, true) ||
            pw.command != serialize_command(original.command, {}, true) ||
            pw.sends != serialize_sends(original.sends))
            throw std::invalid_argument("Pending write projection differs from original typed custody");
        return original;
    }
    NodeResult nr;
    nr.writes = detail::deserialize_channel_writes(pw.writes, archive);
    nr.command = deserialize_command(pw.command, archive);
    nr.sends   = deserialize_sends(pw.sends);
    return nr;
}

inline int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

json with_ephemeral_guard(json metadata, const GraphState& state) {
    const auto guard = state.ephemeral_checkpoint_guard();
    if (guard.is_null()) return metadata;
    if (metadata.is_null()) metadata = json::object();
    if (!metadata.is_object() || metadata.contains("_neograph_ephemeral_guard"))
        throw std::runtime_error("Checkpoint metadata conflicts with ephemeral channel guard");
    metadata["_neograph_ephemeral_guard"] = guard;
    return metadata;
}

int resume_start_step(const Checkpoint& checkpoint) {
    if (checkpoint.step < 0) {
        throw std::runtime_error("Checkpoint step must not be negative");
    }
    const auto phase = detail::checkpoint_resume_phase(checkpoint);
    const bool advances =
        phase == CheckpointPhase::After ||
        phase == CheckpointPhase::Completed ||
        phase == CheckpointPhase::Updated;
    const auto maximum = static_cast<std::int64_t>(
        std::numeric_limits<int>::max());
    if (checkpoint.step >= maximum) {
        throw std::runtime_error("Checkpoint step exceeds the executable range");
    }
    const auto start = checkpoint.step + (advances ? 1 : 0);
    return static_cast<int>(start);
}

bool is_external_resume_boundary(const Checkpoint& checkpoint,
                                 const std::string& thread_id) {
    if (!checkpoint.metadata.is_object() || checkpoint.parent_id.empty()) return false;
    if (checkpoint.metadata.contains("forked_from")) {
        const auto& forked = checkpoint.metadata.at("forked_from");
        if (!forked.is_object()) return false;
        const auto source_thread = forked.value("thread_id", std::string{});
        return forked.value("checkpoint_id", std::string{}) == checkpoint.parent_id &&
               !source_thread.empty() && source_thread != thread_id;
    }
    // A migrated checkpoint retains its source ID for provenance, but starts
    // a new thread whose pending writes must be replayed independently.
    return checkpoint.metadata.contains("migrated_from") &&
           checkpoint.metadata.at("migrated_from").is_string() &&
           !checkpoint.metadata.at("migrated_from").get<std::string>().empty();
}

// A resume of a NodeInterrupt checkpoint replays the writes of its super-step.
// The pauses of one super-step form a chain, newest first: a pause, and the
// earlier pauses of the same step it was resumed from (a step in which several
// nodes ask is answered one at a time, and each answer saves the next pause).
// The writes of the siblings that finished sit under those pauses and under the
// checkpoint the step started from.
//
// The walk ends at the first checkpoint that is not a pause of the selected
// step, after reading the writes recorded under it:
//   - a checkpoint of another phase: the checkpoint the step started from;
//   - a pause of an earlier step: a pause that was never resumed, with a run
//     started on the thread after it. A run that continues a thread starts at
//     the step after the checkpoint it continues from and, until one of its
//     steps completes, saves every checkpoint and records every pending write
//     with that checkpoint as the parent, so the earlier pause is where the
//     step started from. The writes recorded under it for the selected step
//     are read; its own writes carry its own step and are not.
// The steps of a chain of resumes are equal: a resume re-enters the step of the
// pause it answers. A run that continues a thread never starts at the step of
// the checkpoint it continues from, so its first pause is never of an earlier
// pause's step.
bool pause_chain_continues(const Checkpoint& current, std::int64_t selected_step,
                           const std::string& thread_id) {
    if (detail::checkpoint_resume_phase(current) != CheckpointPhase::NodeInterrupt ||
        current.parent_id.empty()) return false;
    if (current.parent_id == current.id) {
        throw std::runtime_error("Cycle in NodeInterrupt checkpoint ancestry");
    }
    if (is_external_resume_boundary(current, thread_id)) return false;
    return current.step == selected_step;
}

void require_visitable(const Checkpoint& current, const std::string& thread_id,
                       bool node_interrupt_resume,
                       std::unordered_set<std::string>& visited) {
    if (!visited.insert(current.id).second) {
        throw std::runtime_error("Cycle in NodeInterrupt checkpoint ancestry");
    }
    if (current.id.empty() || current.thread_id != thread_id ||
        (node_interrupt_resume &&
         current.schema_version != CHECKPOINT_SCHEMA_VERSION)) {
        throw std::runtime_error("Incompatible checkpoint in NodeInterrupt ancestry");
    }
}

void require_parent(const std::optional<Checkpoint>& parent, const Checkpoint& current,
                    const std::string& thread_id, std::int64_t selected_step) {
    if (!parent || parent->id != current.parent_id || parent->thread_id != thread_id ||
        parent->schema_version != CHECKPOINT_SCHEMA_VERSION) {
        throw std::runtime_error("Missing or incompatible parent checkpoint in NodeInterrupt ancestry");
    }
    // Checkpoints are saved in step order along a thread: a pause is never the
    // child of a later step's pause.
    if (detail::checkpoint_resume_phase(*parent) == CheckpointPhase::NodeInterrupt &&
        parent->step > selected_step) {
        throw std::runtime_error("NodeInterrupt ancestry runs backwards across super-steps");
    }
}

// Offers the rows stored under one checkpoint to the selection of a resume:
// the newest row of each task id that no nearer checkpoint of the walk has
// supplied, in the order they are found. A store returns a checkpoint's rows in
// insertion order. A step that was started again from the same checkpoint (an
// earlier attempt failed or was cancelled before it saved its pause) leaves the
// rows of every attempt under it, all with the same task ids, and the attempt
// whose pause is resumed recorded last.
void select_newest_rows(std::vector<PendingWrite>& rows, bool node_interrupt_resume,
                        std::int64_t selected_step, std::unordered_set<std::string>& task_ids,
                        std::vector<PendingWrite>& selected) {
    for (auto row = rows.rbegin(); row != rows.rend(); ++row) {
        if (node_interrupt_resume && row->step != selected_step) continue;
        if (task_ids.insert(row->task_id).second) selected.push_back(std::move(*row));
    }
}

// The pending writes a resume of `checkpoint` replays, nearest first and one
// per task id: the rows under it, and for a NodeInterrupt checkpoint the rows
// of its super-step under its ancestors (an earlier interrupt of the same step,
// the checkpoint the step started from). Within a checkpoint the newest row of
// a task id is the one replayed.
std::vector<PendingWrite> collect_resume_writes(CheckpointStore& store, const std::string& thread_id,
                                                const Checkpoint& checkpoint) {
    std::vector<PendingWrite> results;
    std::unordered_set<std::string> task_ids;
    Checkpoint current = checkpoint;
    const bool node_interrupt_resume =
        detail::checkpoint_resume_phase(checkpoint) == CheckpointPhase::NodeInterrupt;
    // A NodeInterrupt resume takes only the rows of the paused super-step from
    // the checkpoint and its ancestors; the earlier pause that the walk can end
    // at (see pause_chain_continues) holds rows of its own step too, which are
    // skipped. Ordinary Completed checkpoints keep their historical behavior:
    // replay every row under the selected ID.
    std::unordered_set<std::string> visited;
    while (true) {
        require_visitable(current, thread_id, node_interrupt_resume, visited);
        auto rows = store.get_writes(thread_id, current.id);
        select_newest_rows(rows, node_interrupt_resume, checkpoint.step, task_ids, results);
        if (!pause_chain_continues(current, checkpoint.step, thread_id)) break;
        auto parent = store.load_by_id(current.parent_id);
        require_parent(parent, current, thread_id, checkpoint.step);
        current = std::move(*parent);
    }
    return results;
}

std::unordered_map<std::string, NodeResult> load_resume_writes(
    CheckpointStore& store, const std::string& thread_id, const Checkpoint& checkpoint,
    const std::shared_ptr<sp::NativeArchive>& archive) {
    std::unordered_map<std::string, NodeResult> results;
    for (const auto& pw : collect_resume_writes(store, thread_id, checkpoint))
        results.emplace(pw.task_id, pending_to_node_result(pw, archive));
    return results;
}

// The awaitable twin of collect_resume_writes: the same walk and selection
// over the asynchronous store calls.
asio::awaitable<std::vector<PendingWrite>> collect_resume_writes_async(
    std::shared_ptr<CheckpointStore> store, std::string thread_id, Checkpoint checkpoint) {
    std::vector<PendingWrite> results;
    std::unordered_set<std::string> task_ids;
    std::unordered_set<std::string> visited;
    const bool node_interrupt_resume =
        detail::checkpoint_resume_phase(checkpoint) == CheckpointPhase::NodeInterrupt;
    const auto selected_step = checkpoint.step;
    // Preserve Completed-checkpoint replay semantics; only inherited rows
    // for a NodeInterrupt resume are scoped to the selected super-step.
    Checkpoint current = std::move(checkpoint);
    while (true) {
        require_visitable(current, thread_id, node_interrupt_resume, visited);
        auto rows = co_await store->get_writes_async(thread_id, current.id);
        select_newest_rows(rows, node_interrupt_resume, selected_step, task_ids, results);
        if (!pause_chain_continues(current, selected_step, thread_id)) break;
        auto parent = co_await store->load_by_id_async(current.parent_id);
        require_parent(parent, current, thread_id, selected_step);
        current = std::move(*parent);
    }
    co_return results;
}

asio::awaitable<std::unordered_map<std::string, NodeResult>> load_resume_writes_async(
    std::shared_ptr<CheckpointStore> store, std::string thread_id, Checkpoint checkpoint,
    std::shared_ptr<sp::NativeArchive> archive) {
    // GCC-13: await outside the range-for initializer.
    const auto rows = co_await collect_resume_writes_async(std::move(store), std::move(thread_id),
                                                           std::move(checkpoint));
    std::unordered_map<std::string, NodeResult> results;
    for (const auto& pw : rows) results.emplace(pw.task_id, pending_to_node_result(pw, archive));
    co_return results;
}

}  // namespace

std::vector<PendingWrite> resume_pending_writes(CheckpointStore& store, const Checkpoint& checkpoint) {
    return collect_resume_writes(store, checkpoint.thread_id, checkpoint);
}

void copy_resume_pending_writes(CheckpointStore& store, const Checkpoint& source,
                                const Checkpoint& target) {
    if (target.id.empty() || target.thread_id.empty())
        throw std::invalid_argument("Pending writes need a target checkpoint with an id and a thread");
    if (target.step != source.step)
        throw std::invalid_argument("Pending writes belong to the source checkpoint's super-step");
    for (const auto& write : resume_pending_writes(store, source))
        store.put_writes(target.thread_id, target.id, write);
}

asio::awaitable<void> copy_resume_pending_writes_async(std::shared_ptr<CheckpointStore> store,
                                                       Checkpoint source, Checkpoint target) {
    if (target.id.empty() || target.thread_id.empty())
        throw std::invalid_argument("Pending writes need a target checkpoint with an id and a thread");
    if (target.step != source.step)
        throw std::invalid_argument("Pending writes belong to the source checkpoint's super-step");
    const auto source_thread = source.thread_id;
    // GCC-13: await outside the range-for initializer.
    const auto rows = co_await collect_resume_writes_async(store, source_thread, std::move(source));
    for (const auto& write : rows) co_await store->put_writes_async(target.thread_id, target.id, write);
}

namespace detail {

namespace {

void record_loaded_lineage(const std::shared_ptr<CoordinatorDeltaState>& delta_state,
                           const std::string& checkpoint_id,
                           std::uint64_t token) {
    if (!delta_state) return;
    std::lock_guard lock(delta_state->mutex);
    if (token != 0 && !checkpoint_id.empty()) {
        delta_state->last_loaded_id    = checkpoint_id;
        delta_state->last_loaded_token = token;
    } else {
        delta_state->last_loaded_id.clear();
        delta_state->last_loaded_token = 0;
    }
}

void record_saved_lineage(
    const std::shared_ptr<CoordinatorDeltaState>& delta_state,
    std::string checkpoint_id,
    std::uint64_t token,
    std::uint64_t state_id,
    DurableChannelRevisions&& revisions) {
    if (!delta_state) return;
    std::lock_guard lock(delta_state->mutex);
    if (token != 0 && !checkpoint_id.empty()) {
        delta_state->parent_id         = std::move(checkpoint_id);
        delta_state->parent_token      = token;
        delta_state->state_id          = state_id;
        delta_state->durable_revisions = std::move(revisions);
    } else {
        delta_state->parent_id.clear();
        delta_state->parent_token = 0;
        delta_state->durable_revisions.clear();
    }
}

struct PreparedCoordinatorSave {
    Checkpoint checkpoint;
    std::uint64_t state_id = 0;
    DurableChannelRevisions revisions;
    std::shared_ptr<const CheckpointSaveDelta> delta;
    bool has_subgraph_journal = false;
    std::size_t journal_committed_count = 0;
};

}  // namespace

std::uint64_t CoordinatorDeltaAccess::last_loaded_token(
    const CheckpointCoordinator& coordinator,
    const std::string& checkpoint_id) noexcept {
    if (!coordinator.delta_state_ || checkpoint_id.empty()) return 0;
    std::lock_guard lock(coordinator.delta_state_->mutex);
    if (coordinator.delta_state_->last_loaded_id == checkpoint_id) {
        return coordinator.delta_state_->last_loaded_token;
    }
    return 0;
}

void CoordinatorDeltaAccess::note_restored_checkpoint(
    const CheckpointCoordinator& coordinator,
    const GraphState& state,
    const std::string& checkpoint_id,
    std::uint64_t token,
    const json& restored_channel_values) {
    if (!coordinator.delta_state_ || checkpoint_id.empty() || token == 0) return;
    std::uint64_t state_id = 0;
    DurableChannelRevisions revisions;
    GraphStateInternalAccess::capture_restored_revisions(
        state, restored_channel_values, state_id, revisions);
    std::lock_guard lock(coordinator.delta_state_->mutex);
    coordinator.delta_state_->parent_id         = checkpoint_id;
    coordinator.delta_state_->parent_token      = token;
    coordinator.delta_state_->state_id          = state_id;
    coordinator.delta_state_->durable_revisions = std::move(revisions);
}

}  // namespace detail

// =========================================================================
// CheckpointCoordinator
// =========================================================================

CheckpointCoordinator::CheckpointCoordinator(std::shared_ptr<CheckpointStore> store,
                                             std::string                      thread_id,
                                             std::shared_ptr<::neograph::HookRuntime> hook_runtime,
                                             CheckpointHookContext hook_context,
                                             std::shared_ptr<sp::NativeArchive> native_archive,
                                             std::shared_ptr<detail::SubgraphWriteJournal> native_journal,
                                             bool portable_provider_history_without_archive)
    : store_(std::move(store)), thread_id_(std::move(thread_id)),
      hook_runtime_(std::move(hook_runtime)), hook_context_(std::move(hook_context)),
      native_archive_(std::move(native_archive)),
      portable_provider_history_without_archive_(portable_provider_history_without_archive),
      native_journal_(std::move(native_journal)),
      delta_state_(enabled() ? std::make_shared<detail::CoordinatorDeltaState>() : nullptr),
      native_memory_(store_ && store_->retains_native_checkpoint()) {}

void CheckpointCoordinator::set_managed_budget_lease(std::shared_ptr<OwnedManagedBudgetLease> lease) {
    managed_budget_lease_ = std::move(lease);
}

void CheckpointCoordinator::capture_state(Checkpoint& checkpoint, const GraphState& state) const {
    const bool native_custody = managed_budget_lease_
        ? detail::ManagedBudgetJournalAccess::retains_native_checkpoint(managed_budget_lease_)
        : native_memory_;
    if (native_custody) {
        auto snapshot = state.checkpoint_snapshot();
        checkpoint.channel_values = std::move(snapshot.first);
        checkpoint.native_history = std::move(snapshot.second);
        if (native_journal_)
            checkpoint.native_subgraph_writes = std::make_shared<const std::vector<ChannelWrite>>(native_journal_->writes);
    } else checkpoint.channel_values = state.serialize();
    if (managed_budget_lease_) {
        if (checkpoint.metadata.is_null()) checkpoint.metadata = json::object();
        if (!checkpoint.metadata.is_object() || checkpoint.metadata.contains("_neograph_managed_budget_scope"))
            throw std::invalid_argument("Checkpoint metadata conflicts with original managed budget scope");
        checkpoint.metadata["_neograph_managed_budget_scope"] = detail::managed_budget_scope_metadata(managed_budget_lease_);
    }
}

namespace {

void mark_journal_persisted(const std::shared_ptr<detail::SubgraphWriteJournal>& journal,
                            bool has_subgraph_journal,
                            const std::string& checkpoint_id,
                            std::size_t committed_count) {
    if (!journal || !has_subgraph_journal || checkpoint_id.empty()) return;
    if (committed_count > journal->writes.size()) return;
    journal->persisted_checkpoint_id = checkpoint_id;
    journal->persisted_write_count   = committed_count;
}

detail::PreparedCoordinatorSave prepare_save(
    const std::string& thread_id,
    bool native_memory,
    const std::shared_ptr<detail::SubgraphWriteJournal>& native_journal,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::shared_ptr<detail::CoordinatorDeltaState>& delta_state,
    const GraphState& state,
    const std::string& current_node,
    const std::vector<std::string>& next_nodes,
    CheckpointPhase phase,
    int step,
    const std::string& parent_id,
    const BarrierState& barrier_state,
    const json& metadata) {
    detail::PreparedCoordinatorSave out;
    Checkpoint& cp     = out.checkpoint;
    cp.id              = Checkpoint::generate_id();
    cp.thread_id       = thread_id;
    cp.metadata        = with_ephemeral_guard(metadata, state);
    const bool native_custody = managed_budget_lease
        ? detail::ManagedBudgetJournalAccess::retains_native_checkpoint(managed_budget_lease)
        : native_memory;
    detail::GraphStateInternalAccess::capture_checkpoint_snapshot(
        state, native_custody, cp.channel_values, cp.native_history, out.state_id, out.revisions);
    if (native_journal) {
        const bool has_ns =
            cp.metadata.is_object() && cp.metadata.contains("_neograph") &&
            cp.metadata["_neograph"].is_object();
        const json ns = has_ns ? cp.metadata["_neograph"] : json();
        if (has_ns && (ns.contains("subgraph_write_journal_version") ||
                       ns.contains("subgraph_write_journal") ||
                       ns.contains("subgraph_write_journal_base"))) {
            if (!ns.contains("subgraph_write_journal_version") ||
                !ns["subgraph_write_journal_version"].is_number_integer() ||
                !ns.contains("subgraph_write_journal") ||
                !ns["subgraph_write_journal"].is_array()) {
                throw std::runtime_error("Subgraph write journal metadata is malformed");
            }
            const auto version = ns["subgraph_write_journal_version"].get<std::int64_t>();
            std::size_t begin_index = 0;
            if (version == 2) {
                if (!ns.contains("subgraph_write_journal_base") ||
                    !ns["subgraph_write_journal_base"].is_string() ||
                    native_journal->persisted_checkpoint_id.empty() ||
                    ns["subgraph_write_journal_base"].get<std::string>() !=
                        native_journal->persisted_checkpoint_id ||
                    native_journal->persisted_write_count > native_journal->writes.size()) {
                    throw std::runtime_error(
                        "v2 subgraph write journal metadata does not match coordinator journal state");
                }
                begin_index = native_journal->persisted_write_count;
            } else if (version == 1) {
                if (ns.contains("subgraph_write_journal_base")) {
                    throw std::runtime_error(
                        "v1 subgraph write journal metadata cannot carry a base checkpoint");
                }
            } else {
                throw std::runtime_error("Unsupported subgraph write journal version");
            }
            const std::size_t expected_count = native_journal->writes.size() - begin_index;
            if (ns["subgraph_write_journal"].size() != expected_count) {
                throw std::runtime_error(
                    "Subgraph write journal slice length does not match coordinator journal state");
            }
            if (native_custody) {
                const auto first = native_journal->writes.begin() +
                                   static_cast<std::ptrdiff_t>(begin_index);
                cp.native_subgraph_writes = std::make_shared<const std::vector<ChannelWrite>>(
                    first, native_journal->writes.end());
            }
            out.has_subgraph_journal    = true;
            out.journal_committed_count = native_journal->writes.size();
        } else if (native_custody) {
            cp.native_subgraph_writes =
                std::make_shared<const std::vector<ChannelWrite>>(native_journal->writes);
        }
    }
    if (managed_budget_lease) {
        if (cp.metadata.is_null()) cp.metadata = json::object();
        if (!cp.metadata.is_object() || cp.metadata.contains("_neograph_managed_budget_scope")) {
            throw std::invalid_argument("Checkpoint metadata conflicts with original managed budget scope");
        }
        cp.metadata["_neograph_managed_budget_scope"] =
            detail::managed_budget_scope_metadata(managed_budget_lease);
    }
    cp.parent_id       = parent_id;
    cp.current_node    = current_node;
    cp.next_nodes      = next_nodes;
    cp.interrupt_phase = phase;
    cp.barrier_state   = barrier_state;
    cp.step            = step;
    cp.timestamp       = now_ms();

    if (delta_state && !parent_id.empty()) {
        std::lock_guard lock(delta_state->mutex);
        if (delta_state->parent_id == parent_id &&
            delta_state->parent_token != 0 &&
            out.state_id == delta_state->state_id) {
            std::shared_ptr<detail::CheckpointSaveDelta> delta;
            const auto& prev   = delta_state->durable_revisions;
            const std::size_t cur_n  = out.revisions.size();
            const std::size_t prev_n = prev.size();
            std::size_t i = 0;
            std::size_t j = 0;
            while (i < cur_n && j < prev_n) {
                const auto& cur_item  = out.revisions[i];
                const auto& prev_item = prev[j];
                if (cur_item.name < prev_item.name) {
                    ++i;
                } else if (prev_item.name < cur_item.name) {
                    ++j;
                } else {
                    if (cur_item.version == prev_item.version &&
                        cur_item.revision == prev_item.revision) {
                        if (!delta) {
                            delta = std::make_shared<detail::CheckpointSaveDelta>();
                            delta->parent_id    = parent_id;
                            delta->parent_token = delta_state->parent_token;
                        }
                        delta->inherited_channels.insert(cur_item.name);
                    }
                    ++i;
                    ++j;
                }
            }
            if (delta) {
                out.delta = std::move(delta);
            }
        }
    }
    return out;
}

}  // namespace

asio::awaitable<void> CheckpointCoordinator::publish_checkpoint_async(
    const Checkpoint& checkpoint) const {
    if (!hook_runtime_) co_return;
    json data;
    data["checkpoint_id"] = checkpoint.id;
    data["thread_id"] = checkpoint.thread_id;
    data["run_id"] = hook_context_.run_id;
    data["checkpoint_parent_id"] = checkpoint.parent_id;
    data["checkpoint_current_node"] = checkpoint.current_node;
    data["checkpoint_next_nodes"] = checkpoint.next_nodes;
    data["checkpoint_phase"] = to_string(checkpoint.interrupt_phase);
    data["checkpoint_step"] = checkpoint.step;
    data["checkpoint_timestamp"] = checkpoint.timestamp;
    data["checkpoint_schema_version"] = checkpoint.schema_version;
    data["checkpoint_metadata"] = checkpoint.metadata;
    data["run_metadata"] = json{{"owner_scope", hook_context_.owner_scope},
                                {"run_id", hook_context_.run_id},
                                {"trace_id", hook_context_.trace_id}};
    // GCC 13 ICEs when the returned awaitable is consumed as a temporary.
    auto emission = hook_runtime_->emit_async(
        HookPhase::CheckpointPublished, "checkpoint_published",
        hook_context_.owner_scope, hook_context_.run_id, std::move(data),
        hook_context_.cancellation, hook_context_.parent_deadline);
    co_await std::move(emission);
}

std::string CheckpointCoordinator::save_super_step(const GraphState&               state,
                                                   const std::string&              current_node,
                                                   const std::vector<std::string>& next_nodes,
                                                   CheckpointPhase                 phase,
                                                   int                             step,
                                                   const std::string&              parent_id,
                                                   const BarrierState& barrier_state) const {
    if (!enabled()) return {};

    auto prepared = prepare_save(thread_id_, native_memory_, native_journal_,
                                 managed_budget_lease_, delta_state_, state, current_node,
                                 next_nodes, phase, step, parent_id, barrier_state, json());
    std::uint64_t token = run_checkpoint_store_write(store_.get(), [&]() -> std::uint64_t {
        if (phase == CheckpointPhase::After) {
            return detail::CheckpointDeltaAccess::commit_step_with_delta(
                *store_, prepared.checkpoint, managed_budget_lease_, parent_id, prepared.delta.get());
        }
        if (managed_budget_lease_) {
            return detail::CheckpointDeltaAccess::publish_managed_budget_with_delta(
                *store_, managed_budget_lease_, prepared.checkpoint, prepared.delta.get());
        }
        return detail::CheckpointDeltaAccess::save_with_delta(
            *store_, prepared.checkpoint, prepared.delta.get());
    });
    detail::record_saved_lineage(delta_state_, prepared.checkpoint.id, token, prepared.state_id,
                                 std::move(prepared.revisions));
    mark_journal_persisted(native_journal_, prepared.has_subgraph_journal,
                           prepared.checkpoint.id, prepared.journal_committed_count);
    return prepared.checkpoint.id;
}

ResumeContext CheckpointCoordinator::load_for_resume() const {
    ResumeContext ctx;
    if (!enabled()) return ctx;

    auto [cp_opt, loaded_token] =
        detail::CheckpointDeltaAccess::load_latest_with_token(*store_, thread_id_);
    if (!cp_opt) return ctx;

    detail::record_loaded_lineage(delta_state_, cp_opt->id, loaded_token);

    ctx.have_cp        = true;
    ctx.checkpoint_id  = cp_opt->id;
    ctx.channel_values = cp_opt->channel_values;
    ctx.native_history = cp_opt->native_history;
    ctx.metadata       = cp_opt->metadata;
    ctx.phase          = detail::checkpoint_resume_phase(*cp_opt);
    ctx.current_node   = cp_opt->current_node;
    ctx.next_nodes     = cp_opt->next_nodes;
    ctx.barrier_state  = cp_opt->barrier_state;

    // Phase-aware step offset:
    //   Before / NodeInterrupt → cp was saved *before* the node in this
    //     step ran, so resume re-enters AT cp.step.
    //   After / Completed      → cp was saved *after* the step's work
    //     finished, so resume starts at the NEXT step.
    //   Updated                → keeps the original continuation phase;
    //     explicit as_node updates still substitute for a committed step.
    ctx.start_step = resume_start_step(*cp_opt);

    // Rehydrate in-flight super-step writes so the engine can replay
    // completed tasks instead of re-executing them.
    ctx.replay_results = load_resume_writes(*store_, thread_id_, *cp_opt, native_archive_);

    ctx.managed_budget_source = std::make_shared<const Checkpoint>(std::move(*cp_opt));
    return ctx;
}

void CheckpointCoordinator::record_pending_write(const std::string& parent_cp_id,
                                                 const std::string& task_id,
                                                 const std::string& task_path,
                                                 const std::string& node_name,
                                                 const NodeResult&  nr,
                                                 int                step) const {
    if (!enabled()) return;
    // Symmetric with clear_pending_writes: an empty parent_cp_id means
    // we're inside the very first super-step, before any checkpoint has
    // been committed. Pending writes are only useful as a replay log
    // anchored to a parent cp — without one, resume() would return
    // "no checkpoint found" and the user has to restart from scratch
    // anyway. Recording a leak-by-design bucket keyed at parent="" was
    // the source of a single dead row per thread observed in PG.
    if (parent_cp_id.empty()) return;
    auto write = make_pending_write(
        task_id, task_path, node_name, nr, step, native_archive_,
        managed_budget_lease_
            ? detail::ManagedBudgetJournalAccess::retains_native_checkpoint(managed_budget_lease_)
            : native_memory_,
        portable_provider_history_without_archive_);
    run_checkpoint_store_write(store_.get(), [&] {
        store_->put_writes(thread_id_, parent_cp_id, write);
    });
}

void CheckpointCoordinator::clear_pending_writes(const std::string& parent_cp_id) const {
    if (!enabled()) return;
    if (parent_cp_id.empty()) return;
    run_checkpoint_store_write(store_.get(), [&] {
        store_->clear_writes(thread_id_, parent_cp_id);
    });
}

// ── Async peers (Sem 3.6 incremental) ────────────────────────────────
//
// Each builds the same Checkpoint / PendingWrite shape as the sync
// peer above, then dispatches to the matching CheckpointStore::*_async
// via co_await. The cp/write construction is pure CPU; only the store
// I/O suspends.

asio::awaitable<std::string> CheckpointCoordinator::save_super_step_async(
    const GraphState&               state,
    const std::string&              current_node,
    const std::vector<std::string>& next_nodes,
    CheckpointPhase                 phase,
    int                             step,
    const std::string&              parent_id,
    const BarrierState&             barrier_state) const {
    co_return co_await save_super_step_async(state, current_node, next_nodes, phase, step,
                                             parent_id, barrier_state, json());
}

asio::awaitable<std::string> CheckpointCoordinator::save_super_step_async(
    const GraphState&               state,
    const std::string&              current_node,
    const std::vector<std::string>& next_nodes,
    CheckpointPhase                 phase,
    int                             step,
    const std::string&              parent_id,
    const BarrierState&             barrier_state,
    const json&                     metadata,
    bool*                           store_committed) const {
    if (!enabled()) co_return std::string{};

    auto prepared = prepare_save(thread_id_, native_memory_, native_journal_,
                                 managed_budget_lease_, delta_state_, state, current_node,
                                 next_nodes, phase, step, parent_id, barrier_state, metadata);
    auto id          = prepared.checkpoint.id;
    auto delta_state = delta_state_;
    auto native_journal = native_journal_;
    const bool has_subgraph_journal = prepared.has_subgraph_journal;
    const std::size_t journal_committed_count = prepared.journal_committed_count;
    std::uint64_t token = 0;
    try {
        if (phase == CheckpointPhase::After) {
            if (!detail::CheckpointDeltaAccess::try_commit_step_with_delta_inline(
                    *store_, prepared.checkpoint, managed_budget_lease_, parent_id,
                    prepared.delta.get(), token)) {
                if (hook_runtime_) {
                    token = co_await detail::CheckpointDeltaAccess::commit_step_with_delta_async(
                        store_, prepared.checkpoint, managed_budget_lease_, parent_id, prepared.delta);
                } else {
                    token = co_await detail::CheckpointDeltaAccess::commit_step_with_delta_async(
                        store_, std::move(prepared.checkpoint), managed_budget_lease_, parent_id,
                        std::move(prepared.delta));
                }
            }
        } else if (managed_budget_lease_) {
            if (!detail::CheckpointDeltaAccess::try_publish_managed_budget_with_delta_inline(
                    *store_, managed_budget_lease_, prepared.checkpoint, prepared.delta.get(), token)) {
                if (hook_runtime_) {
                    token = co_await detail::CheckpointDeltaAccess::publish_managed_budget_with_delta_async(
                        store_, managed_budget_lease_, prepared.checkpoint, prepared.delta);
                } else {
                    token = co_await detail::CheckpointDeltaAccess::publish_managed_budget_with_delta_async(
                        store_, managed_budget_lease_, std::move(prepared.checkpoint),
                        std::move(prepared.delta));
                }
            }
        } else {
            if (!detail::CheckpointDeltaAccess::try_save_with_delta_inline(
                    *store_, prepared.checkpoint, prepared.delta.get(), token)) {
                if (hook_runtime_) {
                    token = co_await detail::CheckpointDeltaAccess::save_with_delta_async(
                        store_, prepared.checkpoint, prepared.delta);
                } else {
                    token = co_await detail::CheckpointDeltaAccess::save_with_delta_async(
                        store_, std::move(prepared.checkpoint), std::move(prepared.delta));
                }
            }
        }
    } catch (...) {
        detail::rethrow_as_checkpoint_write_store_error_if_transient(store_.get());
    }
    if (store_committed) *store_committed = true;
    detail::record_saved_lineage(delta_state, id, token, prepared.state_id,
                                 std::move(prepared.revisions));
    mark_journal_persisted(native_journal, has_subgraph_journal, id, journal_committed_count);
    if (hook_runtime_) co_await publish_checkpoint_async(prepared.checkpoint);
    co_return id;
}

asio::awaitable<Checkpoint> CheckpointCoordinator::commit_super_step_async(
    const GraphState&               state,
    const std::string&              current_node,
    const std::vector<std::string>& next_nodes,
    int                             step,
    const std::string&              parent_id,
    const BarrierState&             barrier_state,
    const json&                     metadata,
    bool*                           store_committed,
    bool                            barrier) const {
    Checkpoint  committed;
    std::string checkpoint_id;
    co_await commit_super_step_id_async(state, current_node, next_nodes, step, parent_id, barrier_state,
                                        metadata, store_committed, checkpoint_id, &committed, barrier);
    co_return committed;
}

asio::awaitable<void> CheckpointCoordinator::commit_super_step_id_async(
    const GraphState&               state,
    const std::string&              current_node,
    const std::vector<std::string>& next_nodes,
    int                             step,
    const std::string&              parent_id,
    const BarrierState&             barrier_state,
    const json&                     metadata,
    bool*                           store_committed,
    std::string&                    checkpoint_id,
    Checkpoint*                     retained,
    bool                            barrier) const {
    // The id is assigned before the parent id is last read: one string for both would clear the wrong parent.
    if (&parent_id == &checkpoint_id) {
        throw std::logic_error(
            "Completed super-step commit requires separate strings for the parent id and the checkpoint id");
    }
    if (!enabled()) {
        throw std::logic_error(
            "Completed super-step commit requires a checkpoint store and thread id");
    }

    auto prepared = prepare_save(thread_id_, native_memory_, native_journal_,
                                 managed_budget_lease_, delta_state_, state, current_node,
                                 next_nodes, CheckpointPhase::Completed, step, parent_id,
                                 barrier_state, metadata);
    checkpoint_id    = prepared.checkpoint.id;
    auto delta_state = delta_state_;
    auto native_journal = native_journal_;
    const bool has_subgraph_journal = prepared.has_subgraph_journal;
    const std::size_t journal_committed_count = prepared.journal_committed_count;
    // B6: publishing to CheckpointPublished observers makes the checkpoint id
    // visible outside the store, so it must be durable before hooks run.
    const bool effective_barrier =
        barrier || (hook_runtime_ && hook_runtime_->has_hooks_for(HookPhase::CheckpointPublished));
    std::uint64_t token = 0;
    try {
        if (!detail::CheckpointDeltaAccess::try_commit_step_with_delta_inline(
                *store_, prepared.checkpoint, managed_budget_lease_, parent_id,
                prepared.delta.get(), token)) {
            if (hook_runtime_ || retained) {
                // The Hook and the caller read the checkpoint after the commit: the store gets a copy.
                token = co_await detail::CheckpointDeltaAccess::commit_step_with_delta_async(
                    store_, prepared.checkpoint, managed_budget_lease_, parent_id,
                    std::move(prepared.delta), effective_barrier);
            } else {
                // Nothing reads the checkpoint after the commit: the store takes it as it was built.
                token = co_await detail::CheckpointDeltaAccess::commit_step_with_delta_async(
                    store_, std::move(prepared.checkpoint), managed_budget_lease_, parent_id,
                    std::move(prepared.delta), effective_barrier);
            }
        }
    } catch (...) {
        detail::rethrow_as_checkpoint_write_store_error_if_transient(store_.get());
    }
    if (store_committed) *store_committed = true;
    detail::record_saved_lineage(delta_state, checkpoint_id, token, prepared.state_id,
                                 std::move(prepared.revisions));
    mark_journal_persisted(native_journal, has_subgraph_journal, checkpoint_id,
                           journal_committed_count);
    if (hook_runtime_) co_await publish_checkpoint_async(prepared.checkpoint);
    if (retained) *retained = std::move(prepared.checkpoint);
}

asio::awaitable<void> CheckpointCoordinator::record_pending_write_async(
    const std::string& parent_cp_id,
    const std::string& task_id,
    const std::string& task_path,
    const std::string& node_name,
    const NodeResult&  nr,
    int                step) const {
    if (!records_pending_writes(parent_cp_id)) co_return;
    auto write = make_pending_write(
        task_id, task_path, node_name, nr, step, native_archive_,
        managed_budget_lease_
            ? detail::ManagedBudgetJournalAccess::retains_native_checkpoint(managed_budget_lease_)
            : native_memory_,
        portable_provider_history_without_archive_);
    try {
        co_await store_->put_writes_async(thread_id_, parent_cp_id, std::move(write));
    } catch (...) {
        detail::rethrow_as_checkpoint_write_store_error_if_transient(store_.get());
    }
}

asio::awaitable<void> CheckpointCoordinator::clear_pending_writes_async(
    const std::string& parent_cp_id) const {
    if (!enabled() || parent_cp_id.empty()) co_return;
    try {
        co_await store_->clear_writes_async(thread_id_, parent_cp_id);
    } catch (...) {
        detail::rethrow_as_checkpoint_write_store_error_if_transient(store_.get());
    }
}

asio::awaitable<ResumeContext> CheckpointCoordinator::load_for_resume_async() const {
    ResumeContext ctx;
    if (!enabled()) co_return ctx;

    auto [cp_opt, loaded_token] =
        co_await detail::CheckpointDeltaAccess::load_latest_with_token_async(store_, thread_id_);
    if (!cp_opt) co_return ctx;

    detail::record_loaded_lineage(delta_state_, cp_opt->id, loaded_token);

    ctx.have_cp        = true;
    ctx.checkpoint_id  = cp_opt->id;
    ctx.channel_values = cp_opt->channel_values;
    ctx.native_history = cp_opt->native_history;
    ctx.metadata       = cp_opt->metadata;
    ctx.phase          = detail::checkpoint_resume_phase(*cp_opt);
    ctx.current_node   = cp_opt->current_node;
    ctx.next_nodes     = cp_opt->next_nodes;
    ctx.barrier_state  = cp_opt->barrier_state;

    // Same phase-aware step offset as load_for_resume.
    ctx.start_step = resume_start_step(*cp_opt);

    ctx.replay_results = co_await load_resume_writes_async(store_, thread_id_, *cp_opt, native_archive_);

    ctx.managed_budget_source = std::make_shared<const Checkpoint>(std::move(*cp_opt));
    co_return ctx;
}

asio::awaitable<ResumeContext> CheckpointCoordinator::load_for_resume_by_id_async(
    std::string checkpoint_id) const {
    ResumeContext ctx;
    if (!enabled()) co_return ctx;

    auto [cp_opt, loaded_token] =
        co_await detail::CheckpointDeltaAccess::load_by_id_with_token_async(store_, checkpoint_id);
    if (!cp_opt) co_return ctx;
    if (cp_opt->id != checkpoint_id) {
        throw std::runtime_error("Checkpoint store returned a different checkpoint id");
    }
    if (cp_opt->thread_id != thread_id_) {
        throw std::runtime_error("Checkpoint does not belong to resume thread: " + thread_id_);
    }
    if (cp_opt->schema_version != CHECKPOINT_SCHEMA_VERSION) {
        throw std::runtime_error("Checkpoint schema version is incompatible");
    }

    detail::record_loaded_lineage(delta_state_, cp_opt->id, loaded_token);

    ctx.have_cp        = true;
    ctx.checkpoint_id  = cp_opt->id;
    ctx.channel_values = cp_opt->channel_values;
    ctx.native_history = cp_opt->native_history;
    ctx.metadata       = cp_opt->metadata;
    ctx.phase          = detail::checkpoint_resume_phase(*cp_opt);
    ctx.current_node   = cp_opt->current_node;
    ctx.next_nodes     = cp_opt->next_nodes;
    ctx.barrier_state  = cp_opt->barrier_state;

    ctx.start_step = resume_start_step(*cp_opt);

    ctx.replay_results = co_await load_resume_writes_async(store_, thread_id_, *cp_opt, native_archive_);

    ctx.managed_budget_source = std::make_shared<const Checkpoint>(std::move(*cp_opt));
    co_return ctx;
}

}  // namespace neograph::graph

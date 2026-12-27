#include "run_context_runtime.h"

#include "channel_write_codec.h"
#include "managed_budget_journal.h"
#include "failure_routing.h"

#include <neograph/tool_effect_broker.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <mutex>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

namespace neograph::graph::detail {

namespace {

constexpr const char* kMetadataNamespace = "_neograph";
constexpr const char* kJournalVersion = "subgraph_write_journal_version";
constexpr const char* kJournalBase = "subgraph_write_journal_base";
constexpr const char* kJournal = "subgraph_write_journal";
constexpr const char* kGraphInvocation = "subgraph_invocation_id";
constexpr const char* kBarrierStalled = "barrier_stalled";
constexpr const char* kFailureExit = "failure_exit";
constexpr const char* kNodeVisits = "node_visits";

// Checkpoint metadata without "_neograph.node_visits" (#364); "_neograph"
// goes too when nothing else is in it.
json without_node_visits(const json& metadata) {
    json owned = json::object();
    for (const auto& [key, value] : metadata[kMetadataNamespace].items())
        if (key != kNodeVisits) owned[key] = value;
    json result = json::object();
    for (const auto& [key, value] : metadata.items()) {
        if (key != kMetadataNamespace)
            result[key] = value;
        else if (!owned.empty())
            result[key] = owned;
    }
    return result;
}

/// Maps a live RunContext to its binding. Every node invocation registers and
/// unregisters one entry, and invocations of unrelated runs overlap on many
/// threads. One lock for the whole process would serialise all of them and bounce
/// its cache line between cores, so the map is split into shards chosen by the
/// context's address: a thread normally touches only the shards of its own
/// contexts. Each shard is open-addressed over a flat array (no allocation per
/// entry, one lock round trip per operation). Entries point at bindings owned by
/// their scope objects, which unregister before they die. The registry itself is
/// never destroyed, so a scope that outlives static destruction still finds it.
class BindingRegistry {
public:
    const RuntimeBinding* find(const RunContext* key) const {
        const std::uint64_t hash = hash_of(key);
        return shard_for(hash).find(key, hash);
    }

    void install(const RunContext* key, RuntimeBinding& binding) {
        const std::uint64_t hash = hash_of(key);
        shard_for(hash).install(key, hash, binding);
    }

    /// The run-wide state `key` is bound to, or null.
    std::shared_ptr<const RunContextRuntime> run_of(const RunContext* key) const {
        const std::uint64_t hash = hash_of(key);
        return shard_for(hash).run_of(key, hash);
    }

    void uninstall(const RunContext* key, const RuntimeBinding& binding) {
        const std::uint64_t hash = hash_of(key);
        shard_for(hash).uninstall(key, hash, binding);
    }

private:
    static constexpr std::size_t kShards = 64;  // power of two

    static std::uint64_t hash_of(const RunContext* key) noexcept {
        auto x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(key) >> 4);
        x *= 0x9E3779B97F4A7C15ull;
        return x ^ (x >> 31);
    }

    /// One independently locked table. Aligned so that neighbouring shards do
    /// not share a cache line.
    class alignas(64) Shard {
    public:
        const RuntimeBinding* find(const RunContext* key, std::uint64_t hash) const {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::size_t index = locate(key, hash);
            return index == npos ? nullptr : slots_[index].binding;
        }

        std::shared_ptr<const RunContextRuntime> run_of(const RunContext* key, std::uint64_t hash) const {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::size_t index = locate(key, hash);
            return index == npos ? nullptr : slots_[index].binding->run;
        }

        void install(const RunContext* key, std::uint64_t hash, RuntimeBinding& binding) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (slots_.empty()) slots_.resize(kInitialCapacity);
            if ((used_ + 1) * 2 > slots_.size()) grow();
            const std::size_t mask = slots_.size() - 1;
            std::size_t i = slot_of(hash, mask);
            while (slots_[i].key != nullptr && slots_[i].key != key) i = (i + 1) & mask;
            if (slots_[i].key == key) {
                binding.previous = slots_[i].binding;
            } else {
                binding.previous = nullptr;
                slots_[i].key = key;
                ++used_;
            }
            slots_[i].binding = &binding;
        }

        void uninstall(const RunContext* key, std::uint64_t hash, const RuntimeBinding& binding) {
            std::lock_guard<std::mutex> lock(mutex_);
            const std::size_t index = locate(key, hash);
            if (index == npos || slots_[index].binding != &binding) return;
            if (binding.previous != nullptr) {
                slots_[index].binding = binding.previous;
            } else {
                erase_at(index);
                // A burst of concurrent invocations must not leave its table behind.
                if (used_ == 0 && slots_.size() > kRetainedCapacity) std::vector<Slot>().swap(slots_);
            }
        }

    private:
        struct Slot {
            const RunContext* key = nullptr;
            const RuntimeBinding* binding = nullptr;
        };
        static constexpr std::size_t npos = static_cast<std::size_t>(-1);
        static std::size_t slot_of(std::uint64_t hash, std::size_t mask) noexcept {
            return static_cast<std::size_t>(hash & mask);
        }
        static constexpr std::size_t kInitialCapacity = 16;    // power of two
        static constexpr std::size_t kRetainedCapacity = 256;  // largest table kept while empty

        std::size_t locate(const RunContext* key, std::uint64_t hash) const {
            if (slots_.empty()) return npos;
            const std::size_t mask = slots_.size() - 1;
            for (std::size_t i = slot_of(hash, mask);; i = (i + 1) & mask) {
                if (slots_[i].key == key) return i;
                if (slots_[i].key == nullptr) return npos;
            }
        }

        void grow() {
            std::vector<Slot> old(slots_.size() * 2);
            old.swap(slots_);
            const std::size_t mask = slots_.size() - 1;
            for (const Slot& slot : old) {
                if (slot.key == nullptr) continue;
                std::size_t i = slot_of(hash_of(slot.key), mask);
                while (slots_[i].key != nullptr) i = (i + 1) & mask;
                slots_[i] = slot;
            }
        }

        /// Removes slot `hole` and shifts later members of its probe run back,
        /// so lookups never need tombstones.
        void erase_at(std::size_t hole) {
            const std::size_t mask = slots_.size() - 1;
            std::size_t next = hole;
            for (;;) {
                next = (next + 1) & mask;
                if (slots_[next].key == nullptr) break;
                const std::size_t home = slot_of(hash_of(slots_[next].key), mask);
                const bool home_in_gap = hole <= next ? (hole < home && home <= next)
                                                      : (hole < home || home <= next);
                if (home_in_gap) continue;
                slots_[hole] = slots_[next];
                hole = next;
            }
            slots_[hole] = Slot{};
            --used_;
        }

        mutable std::mutex mutex_;
        std::vector<Slot> slots_;
        std::size_t used_ = 0;
    };

    // The slot index inside a shard uses the low bits of the hash, the shard the
    // high ones, so the two choices are independent. The hash stays 64-bit on
    // every target: 32-bit builds still need bits 40 and up to pick a shard.
    static std::size_t shard_index(std::uint64_t hash) noexcept {
        return static_cast<std::size_t>((hash >> 40) & (kShards - 1));
    }
    const Shard& shard_for(std::uint64_t hash) const { return shards_[shard_index(hash)]; }
    Shard& shard_for(std::uint64_t hash) { return shards_[shard_index(hash)]; }

    std::array<Shard, kShards> shards_;
};

BindingRegistry& registry() {
    static BindingRegistry* const instance = new BindingRegistry();
    return *instance;
}

const std::shared_ptr<const RunContextRuntime>& empty_runtime() {
    static const std::shared_ptr<const RunContextRuntime> instance =
        std::make_shared<const RunContextRuntime>();
    return instance;
}

}  // namespace

RuntimeView runtime_for(const RunContext& context) {
    RuntimeView view;
    if (const RuntimeBinding* binding = registry().find(&context)) {
        view.run_ = binding->run.get();
        view.invocation_id_ = binding->invocation_id;
    }
    return view;
}

void append_applied_writes(const RunContext& context,
                           const std::vector<ChannelWrite>& writes) {
    if (writes.empty()) return;
    auto runtime = runtime_for(context);
    if (!runtime || !runtime->subgraph_write_journal) return;
    auto& journal = runtime->subgraph_write_journal->writes;
    journal.insert(journal.end(), writes.begin(), writes.end());
}

CheckpointPhase checkpoint_resume_phase(const Checkpoint& checkpoint) {
    if (checkpoint.interrupt_phase != CheckpointPhase::Updated)
        return checkpoint.interrupt_phase;
    const auto& metadata = checkpoint.metadata;
    if (!metadata.is_object() || !metadata.contains("_neograph") ||
        !metadata["_neograph"].is_object() ||
        !metadata["_neograph"].contains("admin_resume_phase"))
        return checkpoint.interrupt_phase;
    return parse_checkpoint_phase(
        metadata["_neograph"]["admin_resume_phase"].get<std::string>());
}

json checkpoint_metadata_for(const RunContext& context, CheckpointTiming timing) {
    auto runtime = runtime_for(context);
    if (!runtime || !runtime->checkpoint_store) return json();

    json metadata;
    if (!runtime->graph_invocation_id.empty())
        metadata[kMetadataNamespace][kGraphInvocation] = runtime->graph_invocation_id;
    if (runtime->subgraph_write_journal) {
        const auto& journal = *runtime->subgraph_write_journal;
        const bool native_custody = context.managed_budget_lease
            ? ManagedBudgetJournalAccess::retains_native_checkpoint(context.managed_budget_lease)
            : runtime->checkpoint_store->retains_native_checkpoint();
        if (!journal.persisted_checkpoint_id.empty() &&
            journal.persisted_write_count <= journal.writes.size()) {
            metadata[kMetadataNamespace][kJournalVersion] = 2;
            metadata[kMetadataNamespace][kJournalBase] = journal.persisted_checkpoint_id;
            metadata[kMetadataNamespace][kJournal] = serialize_channel_writes_slice(
                journal.writes, journal.persisted_write_count, context.native_history_archive,
                native_custody, context.portable_provider_history_without_archive);
        } else {
            metadata[kMetadataNamespace][kJournalVersion] = 1;
            metadata[kMetadataNamespace][kJournal] = serialize_channel_writes(
                journal.writes, context.native_history_archive, native_custody,
                context.portable_provider_history_without_archive);
        }
        if (!journal.parent_call_id.empty())
            metadata[kMetadataNamespace]["subgraph_parent_call_id"] = journal.parent_call_id;
    }
    // #364: a checkpoint saved during a step (a NodeInterrupt) resumes that
    // step, so it keeps the visit counters from before the step.
    if (runtime->failure_state) {
        auto visits = runtime->failure_state->step_start_visits();
        if (!visits.is_null()) metadata[kMetadataNamespace][kNodeVisits] = std::move(visits);
    }
    // #383: once known, how the run stopped is on every checkpoint, so
    // resuming or forking any of them reports it instead of completion.
    if (runtime->status_marks) {
        if (runtime->status_marks->barrier_stall)
            metadata[kMetadataNamespace][kBarrierStalled] = *runtime->status_marks->barrier_stall;
        if (runtime->status_marks->failure_exit)
            metadata[kMetadataNamespace][kFailureExit] = *runtime->status_marks->failure_exit;
    }
    // A checkpoint saved between steps resumes the next step: it keeps the
    // counters as they are now.
    if (timing == CheckpointTiming::BetweenSteps && runtime->failure_state) {
        auto visits = runtime->failure_state->visits();
        if (!visits.is_null()) {
            metadata[kMetadataNamespace][kNodeVisits] = std::move(visits);
        } else if (metadata.is_object() && metadata.contains(kMetadataNamespace) &&
                   metadata[kMetadataNamespace].is_object() &&
                   metadata[kMetadataNamespace].contains(kNodeVisits)) {
            metadata = without_node_visits(metadata);
        }
    }
    return metadata;
}

json interrupt_value_of(const NodeInterrupt& interrupt) {
    json value;
    value["reason"] = interrupt.reason();
    value["type"]   = "NodeInterrupt";
    // Absent — not null — when the node attached no payload, so
    // `contains("value")` answers "did the node hand me something".
    if (!interrupt.value().is_null()) value["value"] = interrupt.value();
    return value;
}

json with_pending_interrupts(json metadata, const std::vector<PendingInterrupt>& interrupts,
                             bool listed) {
    if (interrupts.empty() || (interrupts.size() < 2 && !listed)) return metadata;
    if (metadata.is_null()) metadata = json::object();
    json list = json::array();
    for (const auto& interrupt : interrupts)
        list.push_back(json{{"id", interrupt.id},
                            {"node", interrupt.node},
                            {"interrupt_value", interrupt.value}});
    metadata[kMetadataNamespace]["interrupts"] = std::move(list);
    return metadata;
}

json with_gate_answers(json metadata, const std::vector<GateAnswer>& answers) {
    if (answers.empty()) return metadata;
    if (metadata.is_null()) metadata = json::object();
    json list = json::array();
    for (const auto& answer : answers) {
        json entry{{"id", answer.id}};
        if (answer.value) entry["value"] = *answer.value;
        list.push_back(std::move(entry));
    }
    metadata[kMetadataNamespace]["answered_gates"] = std::move(list);
    return metadata;
}

std::vector<GateAnswer> recorded_gate_answers(const json& metadata) {
    std::vector<GateAnswer> answers;
    if (!metadata.is_object() || !metadata.contains(kMetadataNamespace)) return answers;
    const auto reserved = metadata[kMetadataNamespace];
    if (!reserved.is_object() || !reserved.contains("answered_gates")) return answers;
    const auto list = reserved["answered_gates"];
    if (!list.is_array())
        throw std::runtime_error("Before checkpoint answered gates are malformed");
    for (std::size_t index = 0; index < list.size(); ++index) {
        const auto entry = list[index];
        if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
            throw std::runtime_error("Before checkpoint answered gates are malformed");
        GateAnswer answer;
        answer.id = entry["id"].get<std::string>();
        if (entry.contains("value")) answer.value = entry["value"];
        answers.push_back(std::move(answer));
    }
    return answers;
}

std::optional<std::vector<std::string>> recorded_interrupt_ids(const json& metadata) {
    if (!metadata.is_object() || !metadata.contains(kMetadataNamespace)) return std::nullopt;
    const auto& reserved = metadata[kMetadataNamespace];
    if (!reserved.is_object() || !reserved.contains("interrupts")) return std::nullopt;
    const auto& list = reserved["interrupts"];
    if (!list.is_array())
        throw std::runtime_error("NodeInterrupt checkpoint pending interrupts are malformed");
    std::vector<std::string> ids;
    for (std::size_t index = 0; index < list.size(); ++index) {
        const auto entry = list[index];
        if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string())
            throw std::runtime_error("NodeInterrupt checkpoint pending interrupts are malformed");
        ids.push_back(entry["id"].get<std::string>());
    }
    return ids;
}

namespace {

constexpr std::size_t kMaxJournalChainDepth = 100000;

struct ParsedJournalLink {
    int         version = 0;
    std::string base_id;
};

ParsedJournalLink parse_journal_link(const Checkpoint& cp) {
    const bool has_ns = cp.metadata.is_object() && cp.metadata.contains(kMetadataNamespace) &&
                        cp.metadata[kMetadataNamespace].is_object();
    if (!has_ns) {
        throw std::runtime_error(
            "Cannot resume subgraph checkpoint without a write journal; "
            "restart the parent invocation with NeoGraph checkpoint schema v4 or newer");
    }
    const auto& ns = cp.metadata[kMetadataNamespace];
    if (!ns.contains(kJournalVersion) || !ns.contains(kJournal)) {
        throw std::runtime_error(
            "Cannot resume subgraph checkpoint without a write journal; "
            "restart the parent invocation with NeoGraph checkpoint schema v4 or newer");
    }
    if (!ns[kJournalVersion].is_number_integer() || !ns[kJournal].is_array()) {
        throw std::runtime_error("Subgraph write journal metadata is malformed");
    }
    const auto version = ns[kJournalVersion].get<std::int64_t>();
    if (version == 1) {
        if (ns.contains(kJournalBase)) {
            throw std::runtime_error("v1 subgraph write journal cannot carry a base checkpoint");
        }
        return ParsedJournalLink{1, {}};
    }
    if (version == 2) {
        if (!ns.contains(kJournalBase) || !ns[kJournalBase].is_string()) {
            throw std::runtime_error("v2 subgraph write journal requires a string base checkpoint");
        }
        std::string base_id = ns[kJournalBase].get<std::string>();
        if (base_id.empty() || base_id == cp.id) {
            throw std::runtime_error("v2 subgraph write journal base checkpoint is invalid or cyclic");
        }
        return ParsedJournalLink{2, std::move(base_id)};
    }
    throw std::runtime_error("Unsupported subgraph write journal version");
}

std::string journal_identity_field(const Checkpoint& cp, const char* key) {
    if (!cp.metadata.is_object() || !cp.metadata.contains(kMetadataNamespace) ||
        !cp.metadata[kMetadataNamespace].is_object()) {
        return {};
    }
    const auto& ns = cp.metadata[kMetadataNamespace];
    if (!ns.contains(key)) return {};
    if (!ns[key].is_string()) {
        throw std::runtime_error("Subgraph write journal checkpoint identity field is malformed");
    }
    return ns[key].get<std::string>();
}

void validate_journal_base_link(const Checkpoint&                      root,
                                const Checkpoint&                      cur,
                                const Checkpoint&                      base,
                                const std::string&                     expected_base_id,
                                const std::unordered_set<std::string>& visited) {
    if (visited.contains(base.id)) {
        throw std::runtime_error("Subgraph write journal chain contains a cycle");
    }
    if (base.id != expected_base_id || base.thread_id != root.thread_id) {
        throw std::runtime_error(
            "Subgraph write journal base checkpoint does not belong to this thread");
    }
    if (base.step > cur.step) {
        throw std::runtime_error(
            "Subgraph write journal base checkpoint step exceeds descendant step");
    }
    if (journal_identity_field(base, kGraphInvocation) !=
            journal_identity_field(root, kGraphInvocation) ||
        journal_identity_field(base, "subgraph_parent_call_id") !=
            journal_identity_field(root, "subgraph_parent_call_id")) {
        throw std::runtime_error(
            "Subgraph write journal base checkpoint does not belong to this invocation");
    }
}

std::vector<ChannelWrite> replay_journal_chain(
    const Checkpoint&                         leaf,
    const std::vector<Checkpoint>&            ancestors_newest_first,
    const std::shared_ptr<sp::NativeArchive>& archive) {
    std::vector<ChannelWrite> out;
    const auto append_link = [&](const Checkpoint& cp) {
        const auto& arr = cp.metadata.at(kMetadataNamespace).at(kJournal);
        if (cp.native_subgraph_writes) {
            if (arr != serialize_channel_writes(*cp.native_subgraph_writes, {}, true)) {
                throw std::invalid_argument(
                    "Subgraph journal projection differs from original typed custody");
            }
            out.insert(out.end(), cp.native_subgraph_writes->begin(),
                       cp.native_subgraph_writes->end());
        } else {
            auto decoded = deserialize_channel_writes(arr, archive);
            out.insert(out.end(),
                       std::make_move_iterator(decoded.begin()),
                       std::make_move_iterator(decoded.end()));
        }
    };
    for (auto it = ancestors_newest_first.rbegin(); it != ancestors_newest_first.rend(); ++it) {
        append_link(*it);
    }
    append_link(leaf);
    return out;
}

}  // namespace

std::vector<ChannelWrite> load_subgraph_write_journal_sync(
    CheckpointStore&                          store,
    const Checkpoint&                         checkpoint,
    const std::shared_ptr<sp::NativeArchive>& archive) {
    std::vector<Checkpoint>         ancestors;
    std::unordered_set<std::string> visited;
    visited.insert(checkpoint.id);

    const Checkpoint* cur  = &checkpoint;
    ParsedJournalLink link = parse_journal_link(*cur);
    while (link.version == 2) {
        if (ancestors.size() >= kMaxJournalChainDepth) {
            throw std::runtime_error("Subgraph write journal chain exceeds maximum depth");
        }
        auto base_opt = store.load_by_id(link.base_id);
        if (!base_opt) {
            throw std::runtime_error(
                "Cannot resume subgraph checkpoint: missing base write journal checkpoint");
        }
        validate_journal_base_link(checkpoint, *cur, *base_opt, link.base_id, visited);
        visited.insert(base_opt->id);
        ancestors.push_back(std::move(*base_opt));
        cur  = &ancestors.back();
        link = parse_journal_link(*cur);
    }
    return replay_journal_chain(checkpoint, ancestors, archive);
}

asio::awaitable<void> restore_subgraph_write_journal_async(
    CheckpointStore&                             store,
    const Checkpoint&                            checkpoint,
    const std::shared_ptr<SubgraphWriteJournal>& journal,
    const std::shared_ptr<sp::NativeArchive>&    archive) {
    if (!journal) co_return;

    std::vector<Checkpoint>         ancestors;
    std::unordered_set<std::string> visited;
    visited.insert(checkpoint.id);

    const Checkpoint* cur  = &checkpoint;
    ParsedJournalLink link = parse_journal_link(*cur);
    while (link.version == 2) {
        if (ancestors.size() >= kMaxJournalChainDepth) {
            throw std::runtime_error("Subgraph write journal chain exceeds maximum depth");
        }
        auto base_opt = co_await store.load_by_id_async(link.base_id);
        if (!base_opt) {
            throw std::runtime_error(
                "Cannot resume subgraph checkpoint: missing base write journal checkpoint");
        }
        validate_journal_base_link(checkpoint, *cur, *base_opt, link.base_id, visited);
        visited.insert(base_opt->id);
        ancestors.push_back(std::move(*base_opt));
        cur  = &ancestors.back();
        link = parse_journal_link(*cur);
    }
    journal->writes                  = replay_journal_chain(checkpoint, ancestors, archive);
    journal->persisted_checkpoint_id = checkpoint.id;
    journal->persisted_write_count   = journal->writes.size();
}

void materialize_subgraph_journal_for_fork(
    CheckpointStore&                          store,
    const Checkpoint&                         source_cp,
    Checkpoint&                               forked,
    bool                                      retains_native,
    const std::shared_ptr<sp::NativeArchive>& archive,
    bool                                      portable_without_archive) {
    if (!source_cp.metadata.is_object() || !source_cp.metadata.contains(kMetadataNamespace) ||
        !source_cp.metadata[kMetadataNamespace].is_object()) {
        return;
    }
    const auto& src_ns = source_cp.metadata[kMetadataNamespace];
    if (!src_ns.contains(kJournalVersion)) return;
    if (src_ns[kJournalVersion].is_number_integer() &&
        src_ns[kJournalVersion].get<std::int64_t>() == 1) {
        (void)parse_journal_link(source_cp);
        return;
    }

    auto full_writes = load_subgraph_write_journal_sync(store, source_cp, archive);
    json dst_ns      = forked.metadata[kMetadataNamespace];
    dst_ns[kJournalVersion] = 1;
    dst_ns.erase(kJournalBase);
    dst_ns[kJournal] = serialize_channel_writes(
        full_writes, archive, retains_native, portable_without_archive);
    forked.metadata[kMetadataNamespace] = std::move(dst_ns);
    if (retains_native) {
        forked.native_subgraph_writes =
            std::make_shared<const std::vector<ChannelWrite>>(std::move(full_writes));
    } else {
        forked.native_subgraph_writes.reset();
    }
}

ScopedRunContextRuntime::ScopedRunContextRuntime(
    const RunContext& context,
    std::shared_ptr<const RunContextRuntime> runtime)
    : context_(&context) {
    if (runtime == nullptr) return;

    binding_.run = std::move(runtime);
    registry().install(context_, binding_);
    installed_ = true;
}

ScopedRunContextRuntime::~ScopedRunContextRuntime() {
    if (installed_) registry().uninstall(context_, binding_);
}

void AttemptEffectLog::record(Entry entry, bool committed, bool uncertain) {
    {
        std::lock_guard lock(mutex_);
        entries_.push_back(std::move(entry));
    }
    if (committed) committed_.store(true, std::memory_order_release);
    if (uncertain) uncertain_.store(true, std::memory_order_release);
}

std::vector<AttemptEffectLog::Entry> AttemptEffectLog::entries() const {
    std::vector<Entry> entries;
    {
        std::lock_guard lock(mutex_);
        entries = entries_;
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry& left, const Entry& right) {
        return std::tie(left.thread_id, left.task_id, left.ordinal) <
               std::tie(right.thread_id, right.task_id, right.ordinal);
    });
    return entries;
}

std::string attempt_effect_namespace(std::string_view task_id, int attempt) {
    std::string id(task_id);
    if (attempt > 0) id += "#a" + std::to_string(attempt);
    return id;
}

namespace {

// The run's ToolEffectBroker as one node attempt sees it: every call is passed
// through unchanged and its outcome recorded in the attempt's log. A subgraph
// the attempt runs inherits this broker, so its calls are recorded here too.
class RecordingToolEffectBroker final : public ToolEffectBroker {
public:
    RecordingToolEffectBroker(std::shared_ptr<ToolEffectBroker> inner,
                              std::shared_ptr<AttemptEffectLog> log)
        : inner_(std::move(inner)), log_(std::move(log)) {}

    asio::awaitable<ToolExecutionResult> execute(ToolEffectIdentity identity, Tool& tool,
                                                 json arguments,
                                                 ToolExecutionContext context) override {
        AttemptEffectLog::Entry entry;
        entry.thread_id = identity.thread_id;
        entry.task_id = identity.task_id;
        entry.ordinal = identity.call_ordinal;
        bool effectful = true;
        ToolExecutionResult result;
        std::exception_ptr failure;
        try {
            entry.tool = tool.get_name();
            const auto controller =
                context.controller ? context.controller : default_tool_execution_controller();
            const auto policy = controller->policies()->resolve(entry.tool);
            // The same rule as an uncertain tool failure (tool_failure.h): only
            // a read, or an idempotent call, rules out a repeated effect.
            effectful = policy.effect != ToolEffectClass::ReadOnly &&
                        policy.effect != ToolEffectClass::ExternalRead &&
                        policy.idempotency != ToolIdempotency::Idempotent;
            result = co_await inner_->execute(std::move(identity), tool, std::move(arguments),
                                              std::move(context));
        } catch (...) {
            failure = std::current_exception();
        }
        if (failure) {
            // A broker that throws leaves the effect unresolved (its marker
            // may be on disk), whatever the exception was.
            entry.status = ToolTerminalStatus::ReconciliationRequired;
            log_->record(std::move(entry), false, true);
            std::rethrow_exception(failure);
        }
        const bool uncertain =
            result.effect_uncertain || result.status == ToolTerminalStatus::ReconciliationRequired;
        entry.status = result.status;
        log_->record(std::move(entry), !uncertain && result.succeeded() && effectful, uncertain);
        co_return result;
    }

private:
    std::shared_ptr<ToolEffectBroker> inner_;
    std::shared_ptr<AttemptEffectLog> log_;
};

}  // namespace

ScopedInvocationRuntime::ScopedInvocationRuntime(
    const RunContext& parent, const RunContext& context, std::string_view invocation_id,
    bool record_effects)
    : context_(&context) {
    binding_.invocation_id.assign(invocation_id.data(), invocation_id.size());
    // The parent's scope is alive for the whole call, so its binding cannot go
    // away between this lookup and the install below.
    std::shared_ptr<const RunContextRuntime> run = registry().run_of(&parent);
    parent_bound_ = run != nullptr;
    if (!run) run = empty_runtime();
    if (record_effects && run->tool_effect_broker) {
        // The attempt sees the run-wide state with its broker recorded; the
        // run-wide state itself is shared and stays untouched.
        effects_ = std::make_shared<AttemptEffectLog>();
        auto attempt = std::make_shared<RunContextRuntime>(*run);
        attempt->tool_effect_broker =
            std::make_shared<RecordingToolEffectBroker>(run->tool_effect_broker, effects_);
        run = std::move(attempt);
    }
    binding_.run = std::move(run);
    registry().install(context_, binding_);
}

ScopedInvocationRuntime::~ScopedInvocationRuntime() {
    registry().uninstall(context_, binding_);
}

}  // namespace neograph::graph::detail

namespace neograph::graph {

namespace {
thread_local std::shared_ptr<void> g_active_condition_artifact_arena;
}  // namespace

std::shared_ptr<void> active_condition_artifact_arena() noexcept {
    return g_active_condition_artifact_arena;
}

namespace detail {

ScopedConditionArtifactArena::ScopedConditionArtifactArena(std::shared_ptr<void> arena) noexcept
    : previous_(std::move(g_active_condition_artifact_arena)) {
    g_active_condition_artifact_arena = std::move(arena);
}

ScopedConditionArtifactArena::~ScopedConditionArtifactArena() {
    g_active_condition_artifact_arena = std::move(previous_);
}

}  // namespace detail

ToolExecutionContext make_tool_execution_context(const RunContext& ctx) {
    ToolExecutionContext execution;
    execution.cancel_token = ctx.cancel_token;
    execution.controller = ctx.tool_execution_controller;
    execution.identity = ctx.tool_execution_identity;
    execution.identity.thread_id = ctx.thread_id;
    execution.deadline = ctx.deadline;
    if (const auto runtime = detail::runtime_for(ctx)) {
        execution.effect_broker = runtime->tool_effect_broker;
        execution.effect_task_id.assign(runtime.invocation_id().data(), runtime.invocation_id().size());
        execution.effect_grant = runtime->tool_effect_grant;
        execution.hook_runtime = runtime->tool_hook_runtime;
    }
    return execution;
}

}  // namespace neograph::graph

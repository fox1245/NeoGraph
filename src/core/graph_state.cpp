#include <neograph/graph/state.h>
#include <neograph/graph/cancel.h>
#include <neograph/provider_outcome_codec.h>
#include <neograph/graph/run_context.h>
#include "builtin_reducers.h"
#include "canonical_json.h"
#include "checkpoint_blob_variants.h"
#include "graph_state_internal.h"
#include "json_builder.h"
#include "json_tree.h"
#include "portable_provider_history.h"
#include <algorithm>
#include <atomic>
#include <limits>
#include <stdexcept>
#include <vector>

namespace neograph::graph {

namespace {
// A stored provider-message projection in the current schema: v2 entries are upgraded.
json current_projection(const json& value) {
    if (!value.is_array()) return value;
    auto out = json::array();
    for (const auto& message : value) out.push_back(provider_codec::current_message(message));
    return out;
}
}  // namespace

static bool has_budget_authority(std::uint64_t ceiling,
                                 const UsageAccumulator::AuthoritySnapshot& authority) {
    return ceiling != 0 || authority.charged != 0 || authority.reserved != 0 ||
           authority.has_report || !authority.provider_effects.empty();
}

static std::string graph_bank_binding(const json& budget) {
    return ":managed-bank:" + neograph::detail::sha256_identity(
        "NeoGraph", "graph-provider-bank-custody/v1",
        neograph::detail::canonical_json_bytes(budget));
}

static sp::Message read_portable_message(const json& value) {
    ChatMessage message;
    from_json(value, message);
    return portable_message(message);
}

// DX helper: comma-separated sorted list of declared channel names. Used by
// the "Write to unknown channel" error so the user immediately sees what
// IS declared, instead of having to compare against the JSON definition.
// Caller already holds the mutex.
template <class ChannelMap>
static std::string declared_channel_list(const ChannelMap& channels) {
    if (channels.empty()) return "(none — no channels declared in the graph definition)";
    std::string out;
    bool first = true;
    for (const auto& kv : channels) {  // std::map iterates sorted by key
        if (!first) out += ", ";
        first = false;
        out += kv.first;
    }
    return out;
}

static json apply_retention(json value, const ChannelLifecyclePolicy& lifecycle) {
    if (lifecycle.retention == ChannelRetentionPolicy::Unbounded || !value.is_array()) {
        return value;
    }
    if (lifecycle.retention == ChannelRetentionPolicy::Latest) {
        if (value.empty()) return value;
        return json::array({value.back()});
    }
    if (lifecycle.retention_limit == 0) {
        throw std::invalid_argument(
            "bounded channel retention requires a positive retention_limit");
    }
    json retained = json::array();
    const auto first = value.size() > lifecycle.retention_limit
                            ? value.size() - lifecycle.retention_limit
                            : std::size_t(0);
    for (std::size_t i = first; i < value.size(); ++i) {
        retained.push_back(value[i]);
    }
    return retained;
}

// A reducer or restore call may produce a view or mutable path handle into a
// larger container: freeze_immutable() detaches any shared/path/subview handle
// and converts uniquely-owned or immutable containers into standalone
// immutable documents so stored channel values never alias caller values.
static void normalize_channel_value(json& value) {
    neograph::detail::JsonTree::freeze_immutable(value);
}

static void apply_builtin_append_with_retention(json&                         target,
                                                const json&                   incoming,
                                                const ChannelLifecyclePolicy& lifecycle) {
    if (lifecycle.retention == ChannelRetentionPolicy::Bounded && lifecycle.retention_limit == 0) {
        throw std::invalid_argument(
            "bounded channel retention requires a positive retention_limit");
    }
    if (lifecycle.retention == ChannelRetentionPolicy::Unbounded) {
        neograph::detail::JsonTree::append_array_in_place(target, incoming);
        return;
    }
    if (lifecycle.retention == ChannelRetentionPolicy::Latest) {
        if (incoming.is_array()) {
            if (!incoming.empty()) {
                target = json::array({incoming.back()});
            } else if (!target.is_array() || target.empty()) {
                target = json::array();
            } else if (target.size() > 1) {
                target = json::array({target.back()});
            }
        } else {
            target = json::array({incoming});
        }
        return;
    }
    const std::uint64_t limit = lifecycle.retention_limit;
    if (incoming.is_array() && incoming.size() >= limit) {
        json retained = json::array();
        const std::size_t start = static_cast<std::size_t>(incoming.size() - limit);
        for (std::size_t i = start; i < incoming.size(); ++i) {
            retained.push_back(incoming[i]);
        }
        target = std::move(retained);
        return;
    }
    neograph::detail::JsonTree::append_array_in_place(target, incoming);
    if (target.size() > limit) {
        json retained = json::array();
        const json& ro_target = target;
        const std::size_t start = static_cast<std::size_t>(ro_target.size() - limit);
        for (std::size_t i = start; i < ro_target.size(); ++i) {
            retained.push_back(ro_target[i]);
        }
        target = std::move(retained);
    }
}

uint64_t GraphState::next_state_id() noexcept {
    static std::atomic<uint64_t> next_block{1};
    thread_local uint64_t        block_base = 0;
    thread_local uint32_t        local_seq  = 0;
    if (local_seq == 0) {
        block_base = next_block.fetch_add(1, std::memory_order_relaxed) << 32;
    }
    const uint64_t id = block_base | static_cast<uint64_t>(local_seq);
    ++local_seq;
    return id;
}

// {"channels": {name: {"value": v, "version": n}}, "global_version": g}, built in
// one document. The initializer-list form this replaces created and then
// copied about seven documents per channel (three heap blocks each); a run that
// only snapshots its state paid more for that than for executing its nodes.
// "channels" is present only when at least one channel is included.
template <class ChannelMap>
static json channel_snapshot(const ChannelMap& channels,
                             std::uint64_t global_version, bool skip_ephemeral) {
    using neograph::detail::JsonBuilder;
    JsonBuilder              builder;
    JsonBuilder::Value const root        = builder.object();
    JsonBuilder::Value       channel_map = nullptr;
    for (const auto& [name, slot] : channels) {
        const auto& channel = slot.channel;
        if (skip_ephemeral && channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral)
            continue;
        if (channel_map == nullptr) {
            channel_map = builder.object();
            builder.add(root, "channels", channel_map);
        }
        JsonBuilder::Value const entry = builder.object();
        builder.add(channel_map, name, entry);
        builder.add(entry, "value", builder.make(channel.value));
        builder.add(entry, "version", builder.make(static_cast<unsigned long long>(channel.version)));
    }
    builder.add(root, "global_version", builder.make(static_cast<unsigned long long>(global_version)));
    return std::move(builder).finish(root);
}

void GraphState::init_channel(const std::string& name,
                               ReducerType type,
                               ReducerFn reducer,
                               const json& initial_value,
                               ChannelLifecyclePolicy lifecycle) {
    if (lifecycle.retention == ChannelRetentionPolicy::Bounded &&
        lifecycle.retention_limit == 0) {
        throw std::invalid_argument(
            "bounded channel retention requires a positive retention_limit");
    }
    std::unique_lock lock(mutex_);
    provider_history_synced_versions_.erase(name);
    json initial = apply_retention(initial_value, lifecycle);
    normalize_channel_value(initial);
    const auto existing = channels_.find(name);
    const std::uint64_t next_revision =
        (existing != channels_.end()) ? existing->second.revision + 1 : 0;
    channels_.insert_or_assign(
        name, ChannelSlot{Channel{name, type, std::move(reducer), lifecycle,
                                  std::move(initial), 0},
                          next_revision});
    if (existing != channels_.end()) state_id_ = next_state_id();
}

json GraphState::get(const std::string& channel) const {
    std::shared_lock lock(mutex_);
    auto it = channels_.find(channel);
    if (it == channels_.end()) return json();
    return it->second.channel.value;
}

std::vector<ChatMessage> GraphState::get_messages() const {
    auto msgs_json = get("messages");
    std::vector<ChatMessage> messages;
    if (msgs_json.is_array()) {
        for (const auto& j : msgs_json) {
            ChatMessage msg;
            from_json(j, msg);
            messages.push_back(std::move(msg));
        }
    }
    return messages;
}

std::vector<sp::Message> GraphState::get_provider_messages(const std::string& channel) const {
    std::shared_lock lock(mutex_);
    if (const auto found = provider_histories_.find(channel);
        found != provider_histories_.end() && found->second)
        return found->second->messages;
    std::vector<sp::Message> messages;
    if (const auto found = channels_.find(channel);
        found != channels_.end() && found->second.channel.value.is_array())
        for (const auto& value : found->second.channel.value) messages.push_back(read_portable_message(value));
    return messages;
}

std::optional<std::vector<sp::Message>> GraphState::captured_provider_messages(
    const std::string& channel) const {
    std::shared_lock lock(mutex_);
    if (const auto found = provider_histories_.find(channel);
        found != provider_histories_.end() && found->second)
        return found->second->messages;
    return std::nullopt;
}

void GraphState::set_native_history_archive(std::shared_ptr<sp::NativeArchive> archive) {
    std::unique_lock lock(mutex_);
    native_history_archive_ = std::move(archive);
}

void GraphState::set_portable_provider_history_without_archive(bool enabled) noexcept {
    std::unique_lock lock(mutex_);
    portable_provider_history_without_archive_ = enabled;
}

void GraphState::copy_provider_history_from(const GraphState& source) {
    if (&source == this) return;
    std::shared_lock source_lock(source.mutex_, std::defer_lock);
    std::unique_lock lock(mutex_, std::defer_lock);
    std::lock(source_lock, lock);
    provider_histories_ = source.provider_histories_;
    provider_history_synced_versions_.clear();
    native_history_archive_ = source.native_history_archive_;
    portable_provider_history_without_archive_ = source.portable_provider_history_without_archive_;
    provider_loops_ = source.provider_loops_;
    provider_outcomes_ = source.provider_outcomes_;
    provider_budget_ = source.provider_budget_;
}

void GraphState::set_provider_run_history(std::shared_ptr<ProviderLoopHistory> loops,
                                         std::shared_ptr<ProviderOutcomes> outcomes) {
    std::unique_lock lock(mutex_);
    provider_loops_ = std::move(loops);
    provider_outcomes_ = std::move(outcomes);
}

std::vector<sp::runtime::Result> GraphState::provider_outcomes() const {
    std::shared_lock lock(mutex_);
    return provider_outcomes_ ? provider_outcomes_->snapshot() : std::vector<sp::runtime::Result>{};
}

void GraphState::configure_budget_bank(std::shared_ptr<UsageAccumulator> bank, std::uint64_t ceiling,
    bool managed, std::string owner, std::string thread, std::string graph) {
    if (!bank) throw std::invalid_argument("Budget custody requires a real usage bank");
    std::unique_lock lock(mutex_);
    provider_budget_ = NativeGraphCheckpoint::BudgetBinding{std::move(bank), ceiling, ceiling, managed,
        std::move(owner), thread, std::move(graph), std::move(thread), {}};
}

std::shared_ptr<UsageAccumulator> GraphState::budget_bank() const {
    std::shared_lock lock(mutex_);
    return provider_budget_ ? provider_budget_->bank : nullptr;
}

std::uint64_t GraphState::budget_ceiling() const {
    std::shared_lock lock(mutex_);
    return provider_budget_ ? provider_budget_->ceiling : 0;
}

std::uint64_t GraphState::budget_original_ceiling() const {
    std::shared_lock lock(mutex_);
    return provider_budget_ ? provider_budget_->original_ceiling : 0;
}

std::string GraphState::budget_original_thread_id() const {
    std::shared_lock lock(mutex_);
    if (!provider_budget_) return {};
    return provider_budget_->original_thread_id.empty()
        ? provider_budget_->thread_id : provider_budget_->original_thread_id;
}

bool GraphState::budget_managed() const {
    std::shared_lock lock(mutex_);
    return provider_budget_ && provider_budget_->managed;
}

void GraphState::defer_budget_authority_restore() {
    std::unique_lock lock(mutex_);
    defer_budget_authority_ = true;
}

void GraphState::activate_budget_authority(bool observation_only) {
    std::unique_lock lock(mutex_);
    if (!provider_budget_) return;
    auto& binding = *provider_budget_;
    if (observation_only) {
        auto bank = std::make_shared<UsageAccumulator>();
        bank->restore_authority(deferred_budget_authority_ ? std::move(*deferred_budget_authority_) :
            (deferred_budget_bank_ ? deferred_budget_bank_->authority_snapshot() : binding.bank->authority_snapshot()));
        bank->seal_observation();
        binding.bank = std::move(bank);
    } else if (deferred_budget_bank_) {
        binding.bank = std::move(deferred_budget_bank_);
    } else if (deferred_budget_authority_) {
        binding.bank->restore_authority(std::move(*deferred_budget_authority_));
    }
    deferred_budget_authority_.reset();
    deferred_budget_bank_.reset();
    defer_budget_authority_ = false;
}

json GraphState::managed_budget_projection_locked() const {
    if (!provider_budget_ || !provider_budget_->managed || !provider_budget_->bank) return json();
    const auto authority = provider_budget_->bank->authority_snapshot();
    if (!has_budget_authority(provider_budget_->original_ceiling, authority)) return json();
    return json{{"schema", "neograph.graph-managed-bank/v1"}, {"charged", authority.charged},
        {"reserved", authority.reserved}, {"provider_effects", authority.provider_effects},
        {"reports", provider_codec::encode_usage(authority.reports)}, {"has_report", authority.has_report},
        {"ceiling", provider_budget_->original_ceiling}, {"owner_scope", provider_budget_->owner_scope},
        {"thread_id", provider_budget_->thread_id}, {"graph_identity", provider_budget_->graph_identity}};
}

void GraphState::admit_budget_binding(NativeGraphCheckpoint::BudgetBinding saved,
    std::optional<UsageAccumulator::AuthoritySnapshot> authority) {
    if (!saved.bank && !authority)
        throw std::invalid_argument("Budget restore lacks original bank authority");
    if (provider_budget_) {
        auto& current = *provider_budget_;
        if (current.owner_scope.empty() && saved.original_ceiling != 0 && native_history_archive_ &&
            saved.owner_scope == native_history_archive_->owner_scope())
            current.owner_scope = saved.owner_scope;
        if (current.owner_scope != saved.owner_scope || current.thread_id != saved.thread_id ||
            current.graph_identity != saved.graph_identity)
            throw std::invalid_argument("Checkpoint bank owner/thread/graph identity differs from this invocation");
        if (saved.original_ceiling != 0 && current.ceiling > saved.original_ceiling)
            throw std::invalid_argument("Checkpoint budget ceiling cannot be increased");
        if (saved.managed && saved.original_ceiling == 0 && current.ceiling != 0)
            throw std::invalid_argument("An original unbounded observation cannot become finite currency");
        if (!current.managed) {
            if (!saved.bank || current.bank != saved.bank)
                throw std::invalid_argument("Standalone managed authority requires its original bank, not unrelated external currency");
            current.original_ceiling = saved.original_ceiling;
            current.original_thread_id = saved.original_thread_id;
            current.fork_source_thread_id = saved.fork_source_thread_id;
            current.managed = saved.managed;
            if (current.ceiling == 0) current.ceiling = saved.ceiling;
            return;
        }
        current.original_ceiling = saved.original_ceiling;
        current.original_thread_id = saved.original_thread_id;
        current.fork_source_thread_id = saved.fork_source_thread_id;
        if (defer_budget_authority_) {
            deferred_budget_bank_ = std::move(saved.bank);
            deferred_budget_authority_ = std::move(authority);
        } else if (saved.bank) current.bank = std::move(saved.bank);
        else if (authority) current.bank->restore_authority(std::move(*authority));
        if (current.ceiling == 0) current.ceiling = saved.ceiling;
    } else {
        if (defer_budget_authority_) {
            deferred_budget_bank_ = std::move(saved.bank);
            deferred_budget_authority_ = std::move(authority);
            saved.bank = std::make_shared<UsageAccumulator>();
        } else if (!saved.bank) {
            saved.bank = std::make_shared<UsageAccumulator>();
            saved.bank->restore_authority(std::move(*authority));
        }
        provider_budget_ = std::move(saved);
    }
}

void GraphState::rebind_fork_budget_thread(std::string thread, bool original_in_memory_custody) {
    std::unique_lock lock(mutex_);
    if (!provider_budget_ || !provider_budget_->managed) return;
    const auto& bank = deferred_budget_bank_ ? deferred_budget_bank_ : provider_budget_->bank;
    if (has_budget_authority(provider_budget_->original_ceiling, bank->authority_snapshot()) &&
        !original_in_memory_custody)
        throw std::invalid_argument("Managed fork requires original shared in-memory bank custody");
    if (provider_budget_->original_thread_id.empty())
        provider_budget_->original_thread_id = provider_budget_->thread_id;
    provider_budget_->fork_source_thread_id = provider_budget_->thread_id;
    provider_budget_->thread_id = std::move(thread);
}

void GraphState::validate_budget_context(const std::string& graph, const std::string& thread) const {
    std::shared_lock lock(mutex_);
    if (provider_budget_ && (provider_budget_->graph_identity != graph || provider_budget_->thread_id != thread))
        throw std::invalid_argument("Checkpoint budget is bound to another graph/thread identity");
}

void GraphState::update_provider_history_locked(const std::string& channel, const json& before, const json& incoming,
    const json& after, const std::shared_ptr<const std::vector<sp::Message>>& native,
    bool projection_in_sync, bool builtin_unbounded_append) {
    if (!after.is_array()) throw std::invalid_argument("provider history channel must be an array");
    if (native) {
        if (!incoming.is_array() || native->size() != incoming.size())
            throw std::invalid_argument("Native message write differs from portable projection");
        for (std::size_t index = 0; index < native->size(); ++index) {
            json projection;
            to_json(projection, project_message((*native)[index]));
            if (projection != incoming[index])
                throw std::invalid_argument("Native message write differs from portable projection");
        }
    }
    const auto existing_it = provider_histories_.find(channel);
    const ProviderHistory* existing =
        existing_it != provider_histories_.end() ? existing_it->second.get() : nullptr;
    const auto& channel_state = channels_.at(channel).channel;
    const bool  same_before   = projection_in_sync ||
        (existing ? (before == existing->projection) : (before == json::array()));
    if (same_before && before.is_array() && incoming.is_array() &&
        channel_state.reducer_type == ReducerType::APPEND &&
        channel_state.lifecycle.retention == ChannelRetentionPolicy::Unbounded &&
        after.size() == before.size() + incoming.size() &&
        (builtin_unbounded_append || [&] {
            for (std::size_t index = 0; index < before.size(); ++index)
                if (before[index] != after[index]) return false;
            for (std::size_t index = 0; index < incoming.size(); ++index)
                if (incoming[index] != after[before.size() + index]) return false;
            return true;
        }())) {
        auto next = std::make_shared<ProviderHistory>();
        if (existing) next->messages = existing->messages;
        if (native) {
            next->messages.insert(next->messages.end(), native->begin(), native->end());
        } else {
            std::vector<sp::Message> portable;
            portable.reserve(incoming.size());
            for (const auto& item : incoming) portable.push_back(read_portable_message(item));
            next->messages.insert(next->messages.end(), std::make_move_iterator(portable.begin()),
                                  std::make_move_iterator(portable.end()));
        }
        next->projection = after;
        normalize_channel_value(next->projection);
        provider_histories_.insert_or_assign(channel, std::move(next));
        return;
    }
    std::vector<sp::Message> candidates;
    json projections = json::array();
    if (same_before) {
        if (existing) candidates = existing->messages;
        projections = before;
    } else if (before.is_array()) {
        for (const auto& item : before) {
            candidates.push_back(read_portable_message(item));
            projections.push_back(item);
        }
    }
    if (native) {
        candidates.reserve(candidates.size() + native->size());
        candidates.insert(candidates.end(), native->begin(), native->end());
        for (const auto& item : incoming) projections.push_back(item);
    } else if (incoming.is_array()) {
        for (const auto& item : incoming) {
            candidates.push_back(read_portable_message(item));
            projections.push_back(item);
        }
    }
    std::vector<sp::Message> selected;
    selected.reserve(after.size());
    std::size_t cursor = 0;
    for (const auto& item : after) {
        auto found = cursor;
        while (found < projections.size() && projections[found] != item) ++found;
        if (found == projections.size())
            throw std::invalid_argument("Message reducer cannot manufacture native history");
        selected.push_back(candidates[found]);
        cursor = found + 1;
    }
    // Native replay groups are atomic: retention cannot split a sealed group.
    std::map<const sp::NativeReplay*, std::pair<std::size_t, std::size_t>> groups;
    for (const auto& message : candidates) if (message.native) ++groups[message.native.get()].first;
    for (const auto& message : selected) if (message.native) ++groups[message.native.get()].second;
    for (const auto& [group, counts] : groups)
        if (counts.second != 0 && counts.first != counts.second)
            throw std::invalid_argument("Message retention split a native replay group");
    auto next = std::make_shared<ProviderHistory>();
    next->messages = std::move(selected);
    next->projection = after;
    normalize_channel_value(next->projection);
    provider_histories_.insert_or_assign(channel, std::move(next));
}

void GraphState::save_provider_history_locked(json& snapshot, bool durable, bool include_budget) const {
    // A run that never used a provider keeps no history, loop, outcome or
    // managed budget. Nothing below would write to `snapshot` in that case, so
    // skip the null projection documents and the empty snapshots it builds.
    bool managed_budget_possible = false;
    if (include_budget && provider_budget_ && provider_budget_->managed && provider_budget_->bank) {
        managed_budget_possible = has_budget_authority(
            provider_budget_->original_ceiling, provider_budget_->bank->authority_snapshot());
    }
    bool loops_present = false;
    if (provider_loops_) {
        std::lock_guard<std::mutex> lock(provider_loops_->mutex);
        loops_present = provider_loops_->entries.empty() == false;
    }
    bool outcomes_present = false;
    if (provider_outcomes_) {
        std::lock_guard<std::mutex> lock(provider_outcomes_->mutex);
        outcomes_present = provider_outcomes_->values.empty() == false;
    }
    const bool nothing_to_save = provider_histories_.empty() && (loops_present == false) &&
        (outcomes_present == false) && (managed_budget_possible == false);
    if (nothing_to_save) return;
    const auto budget = include_budget ? managed_budget_projection_locked() : json();
    const auto loops = provider_loops_ ? provider_loops_->snapshot() :
        std::map<std::string, ProviderLoopHistory::Entry>{};
    const auto outcomes = provider_outcomes_ ? provider_outcomes_->snapshot() :
        std::vector<sp::runtime::Result>{};
    // Every archived observation authenticates original bank presence as well
    // as absence. Removing the standalone bank cannot reinterpret its history
    // as belonging to a pristine, unbounded invocation.
    const auto bank_binding = durable && native_history_archive_ &&
        (!budget.is_null() || !provider_histories_.empty() || !loops.empty() || !outcomes.empty())
        ? graph_bank_binding(budget) : std::string{};
    const bool allow_portable_strip =
        durable && !native_history_archive_ && portable_provider_history_without_archive_;
    bool stripped_portable_native = false;
    for (const auto& [channel, history_ptr] : provider_histories_) {
        if (!history_ptr) continue;
        if (durable && channels_.at(channel).channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) continue;
        const auto& history = *history_ptr;
        std::vector<sp::Message> messages = history.messages;
        if (allow_portable_strip) {
            stripped_portable_native |= neograph::graph::detail::strip_portable_native_state(messages);
        }
        json item;
        item["projection"] = json::array();
        for (const auto& message : messages)
            item["projection"].push_back(provider_codec::encode_message(message));
        item["portable_projection"] = history.projection;
        if (durable) {
            sp::Completion completion;
            completion.messages = std::move(messages);
            item["outcome"] = provider_codec::encode_outcome(sp::Outcome(std::move(completion)),
                native_history_archive_, "graph-history:" + channel + history.projection.dump() + bank_binding);
        }
        snapshot["provider_histories"][channel] = std::move(item);
    }
    if (provider_loops_) {
        for (const auto& [task, entry] : loops) {
            sp::Completion completion;
            completion.messages = entry.messages;
            if (allow_portable_strip) {
                stripped_portable_native |=
                    neograph::graph::detail::strip_portable_native_state(completion.messages);
            }
            const sp::Outcome outcome(std::move(completion));
            const auto binding = "graph-loop:" + task + ":" + std::to_string(entry.turns) +
                                 ":" + (entry.client_calls_ready ? "ready" : "not-ready") + bank_binding;
            snapshot["provider_loops"][task] = {{"turns", entry.turns}, {"client_calls_ready", entry.client_calls_ready},
                {"outcome", durable ? provider_codec::encode_outcome(outcome, native_history_archive_, binding)
                                     : provider_codec::observe_outcome(outcome)}};
        }
    }
    if (provider_outcomes_) {
        if (!outcomes.empty()) snapshot["provider_outcomes"] = json::array();
        for (std::size_t index = 0; index < outcomes.size(); ++index) {
            const auto binding = "graph-outcome:" + std::to_string(index) + bank_binding;
            if (durable) {
                sp::Outcome portable_outcome = *outcomes[index];
                if (allow_portable_strip) {
                    portable_outcome = neograph::graph::detail::strip_portable_native_state(
                        std::move(portable_outcome), stripped_portable_native);
                }
                snapshot["provider_outcomes"].push_back(
                    provider_codec::encode_outcome(portable_outcome, native_history_archive_, binding));
            } else {
                snapshot["provider_outcomes"].push_back(provider_codec::observe_outcome(*outcomes[index]));
            }
        }
    }
    if (snapshot.contains("provider_histories") || snapshot.contains("provider_loops") ||
        snapshot.contains("provider_outcomes")) {
        snapshot["provider_history_durable"] = durable;
        if (stripped_portable_native) snapshot["provider_history_native_retained"] = false;
    }
    if (!include_budget) return;
    if (!budget.is_null()) {
        if (durable) {
            if (!native_history_archive_)
                throw std::invalid_argument("Durable graph-managed budget requires trusted NativeArchive custody");
            sp::Completion custody;
            custody.usage = provider_codec::decode_usage(budget.at("reports"));
            const auto binding = "neograph.graph-managed-bank/v1:" + neograph::detail::canonical_json_bytes(budget);
            snapshot["provider_managed_budget"] = {{"data", budget},
                {"custody", provider_codec::encode_outcome(sp::Outcome(std::move(custody)), native_history_archive_, binding)}};
        } else if (!durable) snapshot["provider_managed_budget"] = {{"data", budget}};
    }
}

void GraphState::restore_provider_history_locked(const json& snapshot, bool trusted_runtime_copy) {
    const bool has_bank = snapshot.contains("provider_managed_budget");
    const bool managed_invocation = provider_budget_ && provider_budget_->managed;
    if (!trusted_runtime_copy && managed_invocation &&
        has_budget_authority(provider_budget_->ceiling, provider_budget_->bank->authority_snapshot()) &&
        !has_bank)
        throw std::invalid_argument("Managed budget invocation requires original authenticated bank custody");
    const auto bank_binding = !trusted_runtime_copy && native_history_archive_ &&
        (has_bank || snapshot.contains("provider_histories") ||
         snapshot.contains("provider_loops") || snapshot.contains("provider_outcomes"))
        ? graph_bank_binding(has_bank ? snapshot.at("provider_managed_budget").at("data") : json())
        : std::string{};
    std::optional<NativeGraphCheckpoint::BudgetBinding> saved_bank;
    std::optional<UsageAccumulator::AuthoritySnapshot> authority;
    if (has_bank) {
        const auto& item = snapshot.at("provider_managed_budget");
        const auto& data = item.at("data");
        if (!data.is_object() || data.size() != 10 ||
            data.value("schema", std::string{}) != "neograph.graph-managed-bank/v1")
            throw std::invalid_argument("Managed budget lacks authentic durable custody");
        if (trusted_runtime_copy) {
            if (!managed_invocation ||
                provider_budget_->original_ceiling != data.at("ceiling").get<std::uint64_t>() ||
                provider_budget_->owner_scope != data.at("owner_scope").get<std::string>() ||
                provider_budget_->thread_id != data.at("thread_id").get<std::string>() ||
                provider_budget_->graph_identity != data.at("graph_identity").get<std::string>())
                throw std::invalid_argument("Runtime budget copy requires original trusted bank custody");
        } else {
            if (item.size() != 2 || !item.contains("custody") || !native_history_archive_)
                throw std::invalid_argument("Managed budget lacks authentic durable custody");
            const auto& custody = item.at("custody");
            if (!custody.is_object() || !custody.contains("native_archive_reference") ||
                !custody.at("native_archive_reference").is_string() ||
                custody.at("native_archive_reference").get<std::string>().empty())
                throw std::invalid_argument("Managed budget requires a genuine authenticated archive reference");
            const auto binding = "neograph.graph-managed-bank/v1:" + neograph::detail::canonical_json_bytes(data);
            auto verified = provider_codec::decode_outcome(custody, native_history_archive_, binding);
            if (provider_codec::encode_usage(outcome_usage(*verified)) != data.at("reports"))
                throw std::invalid_argument("Managed budget report differs from authenticated custody");
            authority.emplace();
            authority->charged = data.at("charged").get<std::uint64_t>();
            authority->reserved = data.at("reserved").get<std::uint64_t>();
            authority->provider_effects = data.at("provider_effects").get<std::vector<std::string>>();
            authority->reports = provider_codec::decode_usage(data.at("reports"));
            authority->has_report = data.at("has_report").get<bool>();
            const auto ceiling = data.at("ceiling").get<std::uint64_t>();
            saved_bank.emplace(NativeGraphCheckpoint::BudgetBinding{{}, ceiling, ceiling, true,
                data.at("owner_scope").get<std::string>(), data.at("thread_id").get<std::string>(),
                data.at("graph_identity").get<std::string>(), {}, {}});
        }
    }
    std::map<std::string, std::shared_ptr<const ProviderHistory>> histories;
    if (snapshot.contains("provider_histories")) {
        for (const auto& [channel, item] : snapshot.at("provider_histories").items()) {
            if (!channels_.contains(channel)) throw std::invalid_argument("Checkpoint has undeclared provider history");
            auto history = std::make_shared<ProviderHistory>();
            history->projection = snapshot.at("channels").at(channel).at("value");
            if (history->projection != item.at("portable_projection"))
                throw std::invalid_argument("Checkpoint portable history was edited");
            normalize_channel_value(history->projection);
            if (item.contains("outcome")) {
                auto restored = provider_codec::decode_outcome(item.at("outcome"), native_history_archive_,
                    "graph-history:" + channel + history->projection.dump() + bank_binding);
                history->messages = outcome_messages(*restored);
            } else {
                json current = json::array();
                const auto previous = provider_histories_.find(channel);
                if (previous != provider_histories_.end() && previous->second)
                    for (const auto& message : previous->second->messages)
                        current.push_back(provider_codec::encode_message(message));
                const auto stored = current_projection(item.at("projection"));
                if (current == stored && previous != provider_histories_.end() &&
                    previous->second && previous->second->projection == history->projection)
                    history->messages = previous->second->messages;
                else
                    for (const auto& message : stored) history->messages.push_back(provider_codec::decode_message(message));
            }
            json full = json::array();
            for (const auto& message : history->messages)
                full.push_back(provider_codec::encode_message(message));
            if (full != current_projection(item.at("projection")))
                throw std::invalid_argument("Checkpoint provider history projection was edited");
            histories.emplace(channel, std::move(history));
        }
    }
    std::map<std::string, ProviderLoopHistory::Entry> loops;
    std::vector<sp::runtime::Result> outcomes;
    if (!trusted_runtime_copy) {
        if (snapshot.contains("provider_loops")) {
            for (const auto& [task, item] : snapshot.at("provider_loops").items()) {
                const auto turns = item.at("turns").get<std::uint64_t>();
                const auto ready = item.at("client_calls_ready").get<bool>();
                auto outcome = provider_codec::decode_outcome(item.at("outcome"), native_history_archive_,
                    "graph-loop:" + task + ":" + std::to_string(turns) + ":" +
                    (ready ? "ready" : "not-ready") + bank_binding);
                if (managed_invocation && !has_bank && turns != 0)
                    throw std::invalid_argument("Provider loop progress requires original authenticated bank custody");
                loops.emplace(task, ProviderLoopHistory::Entry{outcome_messages(*outcome), turns, ready});
            }
        }
        if (snapshot.contains("provider_outcomes")) {
            std::size_t index = 0;
            for (const auto& item : snapshot.at("provider_outcomes")) {
                auto outcome = provider_codec::decode_outcome(item, native_history_archive_,
                    "graph-outcome:" + std::to_string(index++) + bank_binding);
                // Recording a provider outcome observes its report in the real
                // bank, even when usage is unknown or a no-send failure refunds
                // the reservation. A fresh managed bank cannot replace it.
                if (managed_invocation && !has_bank)
                    throw std::invalid_argument("Provider observations require original authenticated bank custody");
                outcomes.push_back(std::move(outcome));
            }
        }
    }
    // Authenticate all observations before restoring authority or merging any
    // captured state; a later invalid reference must not consume a bank restore.
    if (saved_bank) admit_budget_binding(std::move(*saved_bank), std::move(authority));
    provider_histories_ = std::move(histories);
    provider_history_synced_versions_.clear();
    if (!trusted_runtime_copy) {
        if (!provider_loops_) provider_loops_ = std::make_shared<ProviderLoopHistory>();
        for (auto& [task, entry] : loops) provider_loops_->set(task, std::move(entry));
        if (!provider_outcomes_) provider_outcomes_ = std::make_shared<ProviderOutcomes>();
        if (provider_outcomes_->snapshot().empty())
            for (auto& outcome : outcomes) provider_outcomes_->add(std::move(outcome));
    }
}

void GraphState::write_locked(std::map<std::string, ChannelSlot, std::less<>>::iterator it,
                              const json& value) {
    auto& slot = it->second;
    auto& ch   = slot.channel;
    if (!provider_histories_.contains(it->first) &&
        ch.reducer_type == ReducerType::APPEND &&
        detail::is_builtin_append_reducer(ch.reducer)) {
        apply_builtin_append_with_retention(ch.value, value, ch.lifecycle);
        normalize_channel_value(ch.value);
        ch.version = ++global_version_;
        ++slot.revision;
        return;
    }
    auto combined = apply_retention(ch.reducer(ch.value, value), ch.lifecycle);
    normalize_channel_value(combined);
    if (provider_histories_.contains(it->first)) {
        const auto synced_it = provider_history_synced_versions_.find(it->first);
        const bool projection_in_sync =
            synced_it != provider_history_synced_versions_.end() && synced_it->second == ch.version;
        const bool builtin_unbounded_append =
            ch.reducer_type == ReducerType::APPEND &&
            ch.lifecycle.retention == ChannelRetentionPolicy::Unbounded &&
            detail::is_builtin_append_reducer(ch.reducer);
        update_provider_history_locked(it->first, ch.value, value, combined, {},
                                       projection_in_sync, builtin_unbounded_append);
        ch.value = std::move(combined);
        ch.version = ++global_version_;
        ++slot.revision;
        provider_history_synced_versions_[it->first] = ch.version;
    } else {
        ch.value = std::move(combined);
        ch.version = ++global_version_;
        ++slot.revision;
    }
}

void GraphState::write(const std::string& channel, const json& value) {
    std::unique_lock lock(mutex_);
    auto it = channels_.find(channel);
    if (it == channels_.end()) {
        throw std::runtime_error(
            "Write to unknown channel: '" + channel + "'. "
            "Declared channels: " + declared_channel_list(channels_) + ". "
            "Channel names are case-sensitive; add it to the graph "
            "definition's \"channels\" block before writing. "
            "See docs/troubleshooting.md \"Write to unknown channel\".");
    }
    write_locked(it, value);
}

void GraphState::apply_writes(const std::vector<ChannelWrite>& writes) {
    std::unique_lock lock(mutex_);
    struct DirtyFreezeGuard {
        std::vector<ChannelSlot*> slots;
        explicit DirtyFreezeGuard(std::size_t reserve_count) { slots.reserve(reserve_count); }
        void mark(ChannelSlot* slot) noexcept {
            if (std::find(slots.begin(), slots.end(), slot) == slots.end()) {
                slots.push_back(slot);
            }
        }
        void flush(ChannelSlot* slot) {
            auto pos = std::find(slots.begin(), slots.end(), slot);
            if (pos != slots.end()) {
                normalize_channel_value((*pos)->channel.value);
                *pos = slots.back();
                slots.pop_back();
            }
        }
        void finish() {
            while (!slots.empty()) {
                ChannelSlot* slot = slots.back();
                slots.pop_back();
                normalize_channel_value(slot->channel.value);
            }
        }
        ~DirtyFreezeGuard() {
            for (ChannelSlot* slot : slots) {
                try {
                    normalize_channel_value(slot->channel.value);
                } catch (...) {
                }
            }
        }
    } dirty_guard(std::min<std::size_t>(writes.size(), channels_.size()));

    for (const auto& w : writes) {
        auto it = channels_.find(w.channel);
        if (it == channels_.end()) {
            throw std::runtime_error(
                "Write to unknown channel: '" + w.channel + "'. "
                "Declared channels: " + declared_channel_list(channels_) + ". "
                "Channel names are case-sensitive; add it to the graph "
                "definition's \"channels\" block before writing. "
                "See docs/troubleshooting.md \"Write to unknown channel\".");
        }
        auto& slot = it->second;
        auto& ch   = slot.channel;
        const bool is_overwrite = (w.mode == ChannelWrite::Mode::Overwrite);
        if (!is_overwrite && !w.native_messages && !provider_histories_.contains(w.channel) &&
            ch.reducer_type == ReducerType::APPEND &&
            detail::is_builtin_append_reducer(ch.reducer)) {
            dirty_guard.mark(&slot);
            apply_builtin_append_with_retention(ch.value, w.value, ch.lifecycle);
            ch.version = ++global_version_;
            ++slot.revision;
            continue;
        }
        dirty_guard.flush(&slot);
        // The mode is the whole point of ChannelWrite::Mode (#91): Reduce keeps
        // the reducer as the law, Overwrite is an explicit, *recorded* escape
        // from it. Because the intent rides on the write, it lands in the write
        // log, survives checkpointing, and replays identically — which a
        // side-door GraphState::overwrite() could never do.
        // `combined` is a fresh value, so retention and the store below take
        // it by move; a copy here would duplicate the whole channel value
        // handle or trigger COW detach unnecessarily on each write.
        auto retained = apply_retention(is_overwrite
                                            ? json(w.value)
                                            : ch.reducer(ch.value, w.value),
                                        ch.lifecycle);
        normalize_channel_value(retained);
        if (w.native_messages || provider_histories_.contains(w.channel)) {
            const auto synced_it = provider_history_synced_versions_.find(w.channel);
            const bool projection_in_sync =
                !is_overwrite && provider_histories_.contains(w.channel) &&
                synced_it != provider_history_synced_versions_.end() && synced_it->second == ch.version;
            const bool builtin_unbounded_append =
                !is_overwrite && ch.reducer_type == ReducerType::APPEND &&
                ch.lifecycle.retention == ChannelRetentionPolicy::Unbounded &&
                detail::is_builtin_append_reducer(ch.reducer);
            update_provider_history_locked(w.channel,
                                           is_overwrite ? json::array() : ch.value,
                                           w.value, retained, w.native_messages,
                                           projection_in_sync, builtin_unbounded_append);
            ch.value = std::move(retained);
            ch.version = ++global_version_;
            ++slot.revision;
            provider_history_synced_versions_[w.channel] = ch.version;
        } else {
            ch.value = std::move(retained);
            ch.version = ++global_version_;
            ++slot.revision;
        }
    }
    dirty_guard.finish();
}

uint64_t GraphState::channel_version(const std::string& channel) const {
    std::shared_lock lock(mutex_);
    auto it = channels_.find(channel);
    return it != channels_.end() ? it->second.channel.version : 0;
}

uint64_t GraphState::global_version() const {
    std::shared_lock lock(mutex_);
    return global_version_;
}

std::pair<json, std::shared_ptr<const NativeGraphCheckpoint>> GraphState::checkpoint_snapshot() const {
    std::shared_lock lock(mutex_);
    std::shared_ptr<NativeGraphCheckpoint> native;
    const auto ensure_native = [&]() -> NativeGraphCheckpoint& {
        if (!native) native.reset(new NativeGraphCheckpoint);
        return *native;
    };
    json data = channel_snapshot(channels_, global_version_, /*skip_ephemeral=*/true);
    bool requires_native = false;
    for (const auto& [channel, history_ptr] : provider_histories_) {
        if (!history_ptr) continue;
        if (channels_.at(channel).channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) continue;
        const auto& history = *history_ptr;
        ensure_native().histories_.emplace(channel, history);
        json item;
        item["portable_projection"] = history.projection;
        item["projection"] = json::array();
        for (const auto& message : history.messages) {
            item["projection"].push_back(provider_codec::encode_message(message));
            requires_native = requires_native || bool(message.native);
        }
        data["provider_histories"][channel] = std::move(item);
    }
    auto loops = provider_loops_ ? provider_loops_->snapshot() :
        std::map<std::string, ProviderLoopHistory::Entry>{};
    for (const auto& [task, entry] : loops) {
        sp::Completion completion;
        completion.messages = entry.messages;
        data["provider_loops"][task] = {{"turns", entry.turns}, {"client_calls_ready", entry.client_calls_ready},
            {"outcome", provider_codec::observe_outcome(sp::Outcome(std::move(completion)))}};
        for (const auto& message : entry.messages) requires_native = requires_native || bool(message.native);
    }
    if (!loops.empty()) ensure_native().loops_ = std::move(loops);
    auto outcomes = provider_outcomes_ ? provider_outcomes_->snapshot() :
        std::vector<sp::runtime::Result>{};
    if (!outcomes.empty()) data["provider_outcomes"] = json::array();
    for (const auto& outcome : outcomes) {
        data["provider_outcomes"].push_back(provider_codec::observe_outcome(*outcome));
        for (const auto& message : outcome_messages(*outcome)) requires_native = requires_native || bool(message.native);
    }
    if (!outcomes.empty()) ensure_native().outcomes_ = std::move(outcomes);
    if (data.contains("provider_histories") || data.contains("provider_loops") ||
        data.contains("provider_outcomes"))
        data["provider_history_durable"] = false;
    auto budget = managed_budget_projection_locked();
    if (!budget.is_null()) {
        ensure_native().budget_ = provider_budget_;
        data["provider_managed_budget"] = {{"data", std::move(budget)}};
        requires_native = true;
    }
    if (requires_native) data["native_checkpoint_required"] = true;
    if (native) native->projection_ = data;
    return {std::move(data), std::move(native)};
}

json GraphState::serialize() const {
    std::shared_lock lock(mutex_);
    json data = channel_snapshot(channels_, global_version_, /*skip_ephemeral=*/true);
    save_provider_history_locked(data);
    return data;
}

json GraphState::serialize_runtime() const {
    std::shared_lock lock(mutex_);
    return serialize_runtime_locked(true);
}

json GraphState::serialize_cache() const {
    std::shared_lock lock(mutex_);
    return serialize_runtime_locked(false);
}

json GraphState::serialize_runtime_locked(bool include_budget) const {
    json data = channel_snapshot(channels_, global_version_, /*skip_ephemeral=*/false);
    save_provider_history_locked(data, false, include_budget);
    return data;
}

void GraphState::restore_runtime(const json& data) {
    std::unique_lock lock(mutex_);
    for (const auto& [name, slot] : channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral &&
            (!data.contains("channels") ||
             !data["channels"].contains(name) ||
             !data["channels"][name].is_object() ||
             !data["channels"][name].contains("value") ||
             !data["channels"][name].contains("version"))) {
            throw std::runtime_error(
                "Runtime snapshot is missing ephemeral channel state: " + name);
        }
    }
    restore_provider_history_locked(data, true);
    if (data.contains("channels")) {
        for (const auto& [name, ch_data] : data["channels"].items()) {
            auto it = channels_.find(name);
            if (it != channels_.end()) {
                it->second.channel.value   = ch_data["value"];
                normalize_channel_value(it->second.channel.value);
                it->second.channel.version = ch_data.value("version", uint64_t(0));
                ++it->second.revision;
            }
        }
    }
    global_version_ = data.value("global_version", uint64_t(0));
    state_id_       = next_state_id();
}

json GraphState::ephemeral_checkpoint_guard() const {
    std::shared_lock lock(mutex_);
    json guard;
    for (const auto& [name, slot] : channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) {
            if (guard.is_null()) guard = json::object();
            guard[name] = slot.channel.version != 0;
        }
    }
    return guard;
}

void GraphState::restore_checkpoint(const json& data, const json& guard,
    std::shared_ptr<const NativeGraphCheckpoint> native) {
    std::unique_lock lock(mutex_);
    if (native && !detail::checkpoint_custody_projections_equal(native->projection_, data))
        throw std::invalid_argument("In-memory checkpoint projection differs from original typed custody");
    if (!native && data.value("native_checkpoint_required", false))
        throw std::invalid_argument("Native checkpoint cannot be restored from JSON alone");
    if (native && !native->budget_ && provider_budget_ && provider_budget_->managed &&
        has_budget_authority(provider_budget_->ceiling, provider_budget_->bank->authority_snapshot()))
        throw std::invalid_argument("Managed budget invocation requires original authenticated bank custody");
    json expected;
    for (const auto& [name, slot] : channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) {
            if (slot.channel.version != 0)
                throw std::runtime_error(
                    "Cannot restore checkpoint into live ephemeral channel: " + name);
            if (expected.is_null()) expected = json::object();
            expected[name] = false;
        }
    }
    if (expected.is_null()) {
        if (!guard.is_null() && guard != json::object())
            throw std::runtime_error("Checkpoint contains incompatible ephemeral channel policy");
    } else if (guard != expected) {
        throw std::runtime_error(
            "Cannot resume checkpoint: ephemeral channel was written or "
            "its lifecycle guard is missing/incompatible");
    }
    if (native) {
        if (native->budget_) admit_budget_binding(*native->budget_, std::nullopt);
        provider_histories_.clear();
        for (const auto& [channel, history] : native->histories_) {
            auto copy = std::make_shared<ProviderHistory>(history);
            normalize_channel_value(copy->projection);
            provider_histories_.emplace(channel, std::move(copy));
        }
        provider_history_synced_versions_.clear();
        if (!provider_loops_) provider_loops_ = std::make_shared<ProviderLoopHistory>();
        for (const auto& [task, entry] : native->loops_)
            if (provider_loops_->get(task).turns <= entry.turns) provider_loops_->set(task, entry);
        if (!provider_outcomes_) provider_outcomes_ = std::make_shared<ProviderOutcomes>();
        if (provider_outcomes_->snapshot().empty())
            for (const auto& outcome : native->outcomes_) provider_outcomes_->add(outcome);
    } else {
        restore_provider_history_locked(data);
    }
    if (data.contains("channels")) {
        for (const auto& [name, ch_data] : data["channels"].items()) {
            auto it = channels_.find(name);
            if (it != channels_.end() &&
                it->second.channel.lifecycle.persistence != ChannelPersistencePolicy::Ephemeral) {
                it->second.channel.value   = ch_data["value"];
                normalize_channel_value(it->second.channel.value);
                it->second.channel.version = ch_data.value("version", uint64_t(0));
                ++it->second.revision;
            }
        }
    }
    global_version_ = data.value("global_version", uint64_t(0));
    state_id_       = next_state_id();
}

void GraphState::restore(const json& data) {
    std::unique_lock lock(mutex_);
    if (data.value("native_checkpoint_required", false))
        throw std::invalid_argument("Native checkpoint cannot be restored from JSON alone");
    for (const auto& [name, slot] : channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral)
            throw std::runtime_error(
                "Cannot restore ephemeral channel without a checkpoint guard: " + name);
    }
    restore_provider_history_locked(data);
    if (data.contains("channels")) {
        for (const auto& [name, ch_data] : data["channels"].items()) {
            auto it = channels_.find(name);
            if (it != channels_.end() &&
                it->second.channel.lifecycle.persistence != ChannelPersistencePolicy::Ephemeral) {
                it->second.channel.value   = ch_data["value"];
                normalize_channel_value(it->second.channel.value);
                it->second.channel.version = ch_data.value("version", uint64_t(0));
                ++it->second.revision;
            }
        }
    }
    global_version_ = data.value("global_version", uint64_t(0));
    state_id_       = next_state_id();
}

std::vector<std::string> GraphState::channel_names() const {
    std::shared_lock lock(mutex_);
    std::vector<std::string> names;
    for (const auto& [name, _] : channels_) {
        names.push_back(name);
    }
    return names;
}

bool GraphState::has_channel(const std::string& channel) const {
    std::shared_lock lock(mutex_);
    return channels_.find(channel) != channels_.end();
}

namespace detail {

json GraphStateInternalAccess::prepare_initial_value(const json& value,
                                                     const ChannelLifecyclePolicy& lifecycle) {
    if (lifecycle.retention == ChannelRetentionPolicy::Bounded &&
        lifecycle.retention_limit == 0) {
        throw std::invalid_argument(
            "bounded channel retention requires a positive retention_limit");
    }
    json initial = apply_retention(value, lifecycle);
    normalize_channel_value(initial);
    return initial;
}

void GraphStateInternalAccess::init_channels_resolved(
    GraphState& state,
    const std::vector<ResolvedChannelSpec>& specs) {
    if (specs.empty()) return;
    std::unique_lock lock(state.mutex_);
    const bool was_empty = state.channels_.empty();
    bool replaced_existing = false;
    for (const auto& spec : specs) {
        if (spec.lifecycle.retention == ChannelRetentionPolicy::Bounded &&
            spec.lifecycle.retention_limit == 0) {
            throw std::invalid_argument(
                "bounded channel retention requires a positive retention_limit");
        }
        if (!was_empty) state.provider_history_synced_versions_.erase(spec.name);
        json initial = spec.initial_value;
        normalize_channel_value(initial);
        auto it = state.channels_.lower_bound(spec.name);
        if (it == state.channels_.end() || state.channels_.key_comp()(spec.name, it->first)) {
            state.channels_.emplace_hint(
                it,
                spec.name,
                GraphState::ChannelSlot{
                    Channel{spec.name, spec.type, spec.reducer, spec.lifecycle,
                            std::move(initial), 0},
                    0});
        } else {
            it->second.channel = Channel{spec.name, spec.type, spec.reducer, spec.lifecycle,
                                         std::move(initial), 0};
            ++it->second.revision;
            replaced_existing = true;
        }
    }
    if (replaced_existing) state.state_id_ = GraphState::next_state_id();
}

void GraphStateInternalAccess::clone_runtime_from(GraphState& dst, const GraphState& src) {
    if (&dst == &src) return;
    std::shared_lock src_lock(src.mutex_, std::defer_lock);
    std::unique_lock dst_lock(dst.mutex_, std::defer_lock);
    std::lock(src_lock, dst_lock);
    dst.channels_ = src.channels_;
    dst.global_version_ = src.global_version_;
    // Cloned runtime state starts an independent object lineage so delta stores
    // never reuse parent checkpoint state_id tracking for a clone.
    dst.state_id_ = GraphState::next_state_id();
    dst.provider_histories_ = src.provider_histories_;
    dst.provider_history_synced_versions_ = src.provider_history_synced_versions_;
    dst.native_history_archive_ = src.native_history_archive_;
    dst.portable_provider_history_without_archive_ =
        src.portable_provider_history_without_archive_;
    dst.provider_loops_ = src.provider_loops_;
    dst.provider_outcomes_ = src.provider_outcomes_;
    dst.provider_budget_ = src.provider_budget_;
    dst.defer_budget_authority_ = false;
    dst.deferred_budget_authority_.reset();
    dst.deferred_budget_bank_.reset();
}

void GraphStateInternalAccess::apply_input_known(GraphState& state, const json& input) {
    const auto root = neograph::detail::JsonTree::root(input);
    if (!root.is_object()) return;
    std::unique_lock lock(state.mutex_);
    for (const auto member : root.members()) {
        const auto it = state.channels_.find(member.name());
        if (it == state.channels_.end()) continue;
        const json incoming = neograph::detail::JsonTree::detached_view(input, member.value());
        state.write_locked(it, incoming);
    }
}

void GraphStateInternalAccess::capture_checkpoint_snapshot(
    const GraphState& state,
    bool native_custody,
    json& out_channel_values,
    std::shared_ptr<const NativeGraphCheckpoint>& out_native_history,
    std::uint64_t& out_state_id,
    DurableChannelRevisions& out_durable_revisions) {
    std::shared_lock lock(state.mutex_);
    out_state_id = state.state_id_;
    out_durable_revisions.clear();
    for (const auto& [name, slot] : state.channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) continue;
        out_durable_revisions.push_back(name, slot.channel.version, slot.revision);
    }
    if (!native_custody) {
        out_channel_values = channel_snapshot(state.channels_, state.global_version_, /*skip_ephemeral=*/true);
        state.save_provider_history_locked(out_channel_values);
        out_native_history.reset();
        return;
    }
    std::shared_ptr<NativeGraphCheckpoint> native;
    const auto ensure_native = [&]() -> NativeGraphCheckpoint& {
        if (!native) native.reset(new NativeGraphCheckpoint);
        return *native;
    };
    json data = channel_snapshot(state.channels_, state.global_version_, /*skip_ephemeral=*/true);
    bool requires_native = false;
    for (const auto& [channel, history_ptr] : state.provider_histories_) {
        if (!history_ptr) continue;
        if (state.channels_.at(channel).channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) continue;
        const auto& history = *history_ptr;
        ensure_native().histories_.emplace(channel, history);
        json item;
        item["portable_projection"] = history.projection;
        item["projection"]          = json::array();
        for (const auto& message : history.messages) {
            item["projection"].push_back(provider_codec::encode_message(message));
            requires_native = requires_native || bool(message.native);
        }
        data["provider_histories"][channel] = std::move(item);
    }
    auto loops = state.provider_loops_ ? state.provider_loops_->snapshot()
                                       : std::map<std::string, ProviderLoopHistory::Entry>{};
    for (const auto& [task, entry] : loops) {
        sp::Completion completion;
        completion.messages = entry.messages;
        data["provider_loops"][task] = {
            {"turns", entry.turns},
            {"client_calls_ready", entry.client_calls_ready},
            {"outcome", provider_codec::observe_outcome(sp::Outcome(std::move(completion)))}};
        for (const auto& message : entry.messages) requires_native = requires_native || bool(message.native);
    }
    if (!loops.empty()) ensure_native().loops_ = std::move(loops);
    auto outcomes = state.provider_outcomes_ ? state.provider_outcomes_->snapshot()
                                             : std::vector<sp::runtime::Result>{};
    if (!outcomes.empty()) data["provider_outcomes"] = json::array();
    for (const auto& outcome : outcomes) {
        data["provider_outcomes"].push_back(provider_codec::observe_outcome(*outcome));
        for (const auto& message : outcome_messages(*outcome))
            requires_native = requires_native || bool(message.native);
    }
    if (!outcomes.empty()) ensure_native().outcomes_ = std::move(outcomes);
    if (data.contains("provider_histories") || data.contains("provider_loops") ||
        data.contains("provider_outcomes"))
        data["provider_history_durable"] = false;
    auto budget = state.managed_budget_projection_locked();
    if (!budget.is_null()) {
        ensure_native().budget_      = state.provider_budget_;
        data["provider_managed_budget"] = {{"data", std::move(budget)}};
        requires_native                 = true;
    }
    if (requires_native) data["native_checkpoint_required"] = true;
    if (native) native->projection_ = data;
    out_channel_values = std::move(data);
    out_native_history = std::move(native);
}

void GraphStateInternalAccess::capture_restored_revisions(
    const GraphState& state,
    const json& restored_channel_values,
    std::uint64_t& out_state_id,
    DurableChannelRevisions& out_durable_revisions) {
    using neograph::detail::JsonNode;
    using neograph::detail::JsonTree;
    std::shared_lock lock(state.mutex_);
    out_state_id = state.state_id_;
    out_durable_revisions.clear();
    const JsonNode root = JsonTree::root(restored_channel_values);
    if (!root.is_object()) return;
    const JsonNode chs = root.member("channels");
    if (!chs.is_object()) return;
    for (const auto& [name, slot] : state.channels_) {
        if (slot.channel.lifecycle.persistence == ChannelPersistencePolicy::Ephemeral) continue;
        const JsonNode entry = chs.member(name);
        if (!entry.is_object() || !entry.member("value").is_valid()) continue;
        const JsonNode version_node = entry.member("version");
        if (!version_node.is_valid()) continue;
        std::uint64_t restored_ver = 0;
        if (version_node.is_unsigned()) {
            restored_ver = version_node.as_unsigned();
        } else if (version_node.is_signed()) {
            const auto signed_ver = version_node.as_signed();
            if (signed_ver < 0) continue;
            restored_ver = static_cast<std::uint64_t>(signed_ver);
        } else {
            continue;
        }
        if (restored_ver == slot.channel.version) {
            out_durable_revisions.push_back(name, slot.channel.version, slot.revision);
        }
    }
}

}  // namespace detail

// v1.0 (9d): run_cancel_token smuggling channel is gone; cancel flows
// through RunContext::cancel_token instead.

} // namespace neograph::graph

#include <neograph/program/transition_store.h>

#include "command_publication_head.h"
#include "memory_transition_store_shadow.h"
#include "own_head_hints.h"
#include "record_v3_schema.h"
#include "store_method_counters.h"

#include "transition_history_fold.h"
#include "transition_validator.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#if defined(__EMSCRIPTEN__) && !defined(__EMSCRIPTEN_PTHREADS__)
#define NEOGRAPH_STORE_HAS_SHARED_MUTEX 0
#else
#define NEOGRAPH_STORE_HAS_SHARED_MUTEX 1
#include <shared_mutex>
#endif
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>
namespace neograph::program {
namespace {
using detail::transition::Borrowed;
struct ProgramTransitionHistory final {
    ProgramTransitionHistory(std::shared_ptr<const ProgramTransitionHistory> previous_history,
                             std::vector<ProgramEvent>                     appended_events,
                             std::vector<ProgramEffectOutboxEntry>         appended_effects)
        : previous(std::move(previous_history)), events(std::move(appended_events)),
          effects(std::move(appended_effects)),
          event_count((previous ? previous->event_count : 0) + events.size()),
          effect_count((previous ? previous->effect_count : 0) + effects.size()) {}

    ~ProgramTransitionHistory() {
        auto cursor = std::move(previous);
        while (cursor && cursor.use_count() == 1) {
            auto older = std::move(cursor->previous);
            cursor.reset();
            cursor     = std::move(older);
        }
    }

    std::shared_ptr<const ProgramTransitionHistory> previous;
    std::vector<ProgramEvent>                       events;
    std::vector<ProgramEffectOutboxEntry>           effects;
    std::size_t                                      event_count;
    std::size_t                                      effect_count;
};

using ProgramTransitionHistoryPtr = std::shared_ptr<const ProgramTransitionHistory>;

template <typename Entry>
struct HistoryChunk final {
    HistoryChunk(std::shared_ptr<const HistoryChunk<Entry>> previous_chunk,
                 std::vector<Entry>                       chunk_entries)
        : previous(std::move(previous_chunk)),
          entries(std::move(chunk_entries)),
          total_count((previous ? previous->total_count : 0) + entries.size()) {}

    ~HistoryChunk() {
        auto cursor = std::move(previous);
        while (cursor && cursor.use_count() == 1) {
            auto older = std::move(cursor->previous);
            cursor.reset();
            cursor     = std::move(older);
        }
    }

    std::shared_ptr<const HistoryChunk<Entry>> previous;
    std::vector<Entry>                         entries;
    std::size_t                                total_count;
};

template <typename Entry>
using HistoryChunkPtr = std::shared_ptr<const HistoryChunk<Entry>>;

std::size_t checked_history_chunk_entries(const detail::record_v3::Configuration& configuration) {
    if (configuration.history_chunk_entries <= 0) {
        throw std::invalid_argument("a history chunk holds at least one entry");
    }
    return static_cast<std::size_t>(configuration.history_chunk_entries);
}

template <typename Entry>
std::vector<Entry> append_entries(const std::vector<Entry>& existing,
                                  std::vector<Entry>        additions) {
    if (existing.empty()) return additions;

    std::vector<Entry> entries;
    entries.reserve(existing.size() + additions.size());
    entries.insert(entries.end(), existing.begin(), existing.end());
    entries.insert(entries.end(), std::make_move_iterator(additions.begin()),
                   std::make_move_iterator(additions.end()));
    return entries;
}

template <typename Entry>
HistoryChunkPtr<Entry> append_history_chunk(HistoryChunkPtr<Entry> previous,
                                            std::vector<Entry>     appended,
                                            std::size_t            chunk_entries) {
    if (appended.empty()) return previous;
    if (!previous || previous->entries.size() + appended.size() > chunk_entries) {
        return std::make_shared<const HistoryChunk<Entry>>(std::move(previous), std::move(appended));
    }
    return std::make_shared<const HistoryChunk<Entry>>(
        previous->previous, append_entries(previous->entries, std::move(appended)));
}

template <typename Entry>
HistoryChunkPtr<Entry> append_history_chunk_one(HistoryChunkPtr<Entry> previous,
                                                Entry                  entry,
                                                std::size_t            chunk_entries) {
    if (!previous || previous->entries.size() + 1 > chunk_entries) {
        std::vector<Entry> entries;
        entries.reserve(1);
        entries.push_back(std::move(entry));
        return std::make_shared<const HistoryChunk<Entry>>(std::move(previous), std::move(entries));
    }
    std::vector<Entry> entries;
    entries.reserve(previous->entries.size() + 1);
    entries.insert(entries.end(), previous->entries.begin(), previous->entries.end());
    entries.push_back(std::move(entry));
    return std::make_shared<const HistoryChunk<Entry>>(previous->previous, std::move(entries));
}

template <typename Entry>
std::optional<Entry> latest_chunk_entry(const HistoryChunkPtr<Entry>& history) {
    for (auto current = history; current; current = current->previous) {
        if (!current->entries.empty()) return current->entries.back();
    }
    return std::nullopt;
}

template <typename Entry>
std::vector<Entry> flatten_history_chunks(const HistoryChunkPtr<Entry>& history) {
    if (!history || !history->total_count) return {};
    std::vector<Entry> result;
    result.reserve(history->total_count);
    for (auto current = history; current; current = current->previous) {
        result.insert(result.end(), current->entries.rbegin(), current->entries.rend());
    }
    std::reverse(result.begin(), result.end());
    return result;
}

template <typename Entry, typename Sequence>
std::vector<Entry> chunk_entries_after(const HistoryChunkPtr<Entry>& history,
                                       std::uint64_t                 after_sequence,
                                       Sequence&&                    sequence) {
    if (!history || !history->total_count) return {};
    if (after_sequence > 0 && !history->entries.empty() && sequence(history->entries.back()) <= after_sequence) {
        return {};
    }
    std::vector<Entry> result;
    if (!after_sequence) result.reserve(history->total_count);
    for (auto current = history; current; current = current->previous) {
        if (current->entries.empty()) continue;
        if (after_sequence > 0 && sequence(current->entries.back()) <= after_sequence) break;
        for (auto entry = current->entries.rbegin(); entry != current->entries.rend(); ++entry) {
            if (sequence(*entry) > after_sequence) result.push_back(*entry);
        }
    }
    std::reverse(result.begin(), result.end());
    return result;
}

const std::vector<HookOutboxEntry>& no_hook_outbox_entries() noexcept {
    static const std::vector<HookOutboxEntry> empty;
    return empty;
}

const std::vector<ProgramChildSynthesisRecord>& no_child_syntheses() noexcept {
    static const std::vector<ProgramChildSynthesisRecord> empty;
    return empty;
}

const std::vector<ProgramJavaScriptCommandJournalEntry>& no_command_entries() noexcept {
    static const std::vector<ProgramJavaScriptCommandJournalEntry> empty;
    return empty;
}

const std::vector<ProgramContextPublication>& no_context_publications() noexcept {
    static const std::vector<ProgramContextPublication> empty;
    return empty;
}

ProgramTransitionHistoryPtr append_history(
    ProgramTransitionHistoryPtr                    previous,
    std::vector<ProgramEvent>                      events,
    std::vector<ProgramEffectOutboxEntry>          effects,
    std::size_t                                    chunk_entries) {
    if (events.empty() && effects.empty()) return previous;
    if (!previous ||
        previous->events.size() + events.size() > chunk_entries ||
        previous->effects.size() + effects.size() > chunk_entries) {
        return std::make_shared<const ProgramTransitionHistory>(
            std::move(previous), std::move(events), std::move(effects));
    }
    return std::make_shared<const ProgramTransitionHistory>(
        previous->previous, append_entries(previous->events, std::move(events)),
        append_entries(previous->effects, std::move(effects)));
}

ProgramTransitionHistoryPtr begin_history(
    const std::vector<ProgramEvent>&               events,
    const std::vector<ProgramEffectOutboxEntry>&   effects,
    std::vector<ProgramEvent>                      appended_events,
    std::vector<ProgramEffectOutboxEntry>          appended_effects) {
    return std::make_shared<const ProgramTransitionHistory>(
        nullptr, append_entries(events, std::move(appended_events)),
        append_entries(effects, std::move(appended_effects)));
}

using LineageGenerationMap         = std::map<std::uint64_t, std::shared_ptr<const ProgramRunGeneration>>;
using LineageInitialPublicationMap = std::map<std::uint64_t, std::shared_ptr<const std::string>>;

struct LineageHeadChunk final {
    LineageHeadChunk(std::shared_ptr<const LineageHeadChunk>               previous_chunk,
                     std::vector<std::shared_ptr<const ProgramRunLineage>> chunk_heads)
        : previous(std::move(previous_chunk)), heads(std::move(chunk_heads)) {}

    ~LineageHeadChunk() {
        // Walk iteratively while exclusively owned so deep chains never overflow the stack on drop.
        auto cursor = std::move(previous);
        while (cursor && cursor.use_count() == 1) {
            auto older = std::move(cursor->previous);
            cursor.reset();
            cursor     = std::move(older);
        }
    }

    std::shared_ptr<const LineageHeadChunk>             previous;
    std::vector<std::shared_ptr<const ProgramRunLineage>> heads;
};

using LineageHeadChunkPtr = std::shared_ptr<const LineageHeadChunk>;

struct StoredLineage final {
    ProgramRunLineage                                   head;
    std::shared_ptr<const LineageGenerationMap>         generations;
    std::shared_ptr<const LineageInitialPublicationMap> initial_publications;
    LineageHeadChunkPtr                                 heads;
};

LineageHeadChunkPtr append_lineage_head(
    LineageHeadChunkPtr                      previous,
    std::shared_ptr<const ProgramRunLineage> head,
    std::size_t                              chunk_entries,
    std::size_t*                             copied_handle_count = nullptr) {
    if (copied_handle_count) *copied_handle_count = 0;
    if (previous && previous->heads.size() < chunk_entries) {
        std::vector<std::shared_ptr<const ProgramRunLineage>> heads;
        heads.reserve(previous->heads.size() + 1);
        heads.insert(heads.end(), previous->heads.begin(), previous->heads.end());
        if (copied_handle_count) *copied_handle_count = previous->heads.size();
        heads.push_back(std::move(head));
        return std::make_shared<const LineageHeadChunk>(previous->previous, std::move(heads));
    }
    std::vector<std::shared_ptr<const ProgramRunLineage>> heads;
    heads.push_back(std::move(head));
    return std::make_shared<const LineageHeadChunk>(std::move(previous), std::move(heads));
}

std::optional<ProgramRunLineage> find_lineage_head(
    const LineageHeadChunkPtr& newest,
    std::string_view           head_id) {
    for (const LineageHeadChunk* chunk = newest.get(); chunk != nullptr; chunk = chunk->previous.get()) {
        for (auto it = chunk->heads.rbegin(); it != chunk->heads.rend(); ++it) {
            if ((*it)->id() == head_id) {
                return **it;
            }
        }
    }
    return std::nullopt;
}

std::size_t count_lineage_head_chunks(const LineageHeadChunkPtr& newest) noexcept {
    std::size_t count = 0;
    for (const LineageHeadChunk* chunk = newest.get(); chunk != nullptr; chunk = chunk->previous.get()) {
        ++count;
    }
    return count;
}

std::shared_ptr<const StoredLineage> stage_lineage_head_update(
    const std::shared_ptr<const StoredLineage>& current,
    const ProgramRunLineage&                    next_head,
    std::size_t                                 chunk_entries,
    std::size_t*                                copied_head_handles = nullptr) {
    auto head_ptr    = std::make_shared<const ProgramRunLineage>(next_head);
    auto heads       = append_lineage_head(current ? current->heads : nullptr, std::move(head_ptr),
                                           chunk_entries, copied_head_handles);
    auto generations = current ? current->generations : std::make_shared<const LineageGenerationMap>();
    auto initial_publications =
        current ? current->initial_publications : std::make_shared<const LineageInitialPublicationMap>();
    return std::make_shared<const StoredLineage>(
        StoredLineage{next_head, std::move(generations), std::move(initial_publications), std::move(heads)});
}

template <typename Entry, typename Sequence>
std::vector<Entry> entries_after(const std::vector<Entry>& entries,
                                 std::uint64_t             after_sequence,
                                 Sequence&&                sequence) {
    if (entries.empty() || after_sequence >= sequence(entries.back())) return {};

    std::vector<Entry> result;
    if (!after_sequence) result.reserve(entries.size());
    for (const auto& entry : entries) {
        if (sequence(entry) > after_sequence) result.push_back(entry);
    }
    return result;
}

std::vector<ProgramEvent> event_entries_after(const ProgramTransitionHistoryPtr& history,
                                              std::uint64_t after_sequence) {
    if (!history || !history->event_count) return {};

    std::vector<ProgramEvent> result;
    if (!after_sequence) result.reserve(history->event_count);
    for (auto current = history; current; current = current->previous) {
        for (auto event = current->events.rbegin(); event != current->events.rend(); ++event) {
            if (event->sequence > after_sequence) result.push_back(*event);
        }
    }
    std::reverse(result.begin(), result.end());
    return result;
}

std::vector<ProgramEffectOutboxEntry>
effect_entries_after(const ProgramTransitionHistoryPtr& history,
                     std::uint64_t                      after_sequence) {
    if (!history || !history->effect_count) return {};

    std::vector<ProgramEffectOutboxEntry> result;
    if (!after_sequence) result.reserve(history->effect_count);
    for (auto current = history; current; current = current->previous) {
        for (auto effect = current->effects.rbegin(); effect != current->effects.rend(); ++effect) {
            if (effect->sequence() > after_sequence) result.push_back(*effect);
        }
    }
    std::reverse(result.begin(), result.end());
    return result;
}

struct StringLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a < b; }
};

struct ScopedKey {
    std::string owner;
    std::string id;
};
struct ScopedKeyView {
    std::string_view owner;
    std::string_view id;
};
struct ScopedKeyLess {
    using is_transparent = void;
    template <class A, class B>
    bool operator()(const A& a, const B& b) const noexcept {
        const std::string_view a_owner = a.owner;
        const std::string_view b_owner = b.owner;
        if (a_owner != b_owner) return a_owner < b_owner;
        return std::string_view(a.id) < std::string_view(b.id);
    }
};

struct TripleKey {
    std::string owner;
    std::string run;
    std::string lineage_head;
};
struct TripleKeyView {
    std::string_view owner;
    std::string_view run;
    std::string_view lineage_head;
};
struct TripleKeyLess {
    using is_transparent = void;
    template <class A, class B>
    bool operator()(const A& a, const B& b) const noexcept {
        const std::string_view a_owner = a.owner;
        const std::string_view b_owner = b.owner;
        if (a_owner != b_owner) return a_owner < b_owner;
        const std::string_view a_run = a.run;
        const std::string_view b_run = b.run;
        if (a_run != b_run) return a_run < b_run;
        return std::string_view(a.lineage_head) < std::string_view(b.lineage_head);
    }
};

// The check that stores start with when none is installed on them (a process-wide default for tests; empty in a release
// process). Function-local statics, so that a store built during static initialisation finds them.
std::mutex& default_observer_mutex() {
    static std::mutex mutex;
    return mutex;
}
std::shared_ptr<const detail::ShadowObserver>& default_observer_slot() {
    static std::shared_ptr<const detail::ShadowObserver> slot;
    return slot;
}
std::shared_ptr<const detail::ShadowObserver> current_default_observer() {
    std::lock_guard lock(default_observer_mutex());
    return default_observer_slot();
}
detail::ShadowConfigurationHook& next_configuration_hook_slot() {
    static detail::ShadowConfigurationHook slot;
    return slot;
}
#if defined(NEOGRAPH_PROGRAM_TESTING)
// Whether a store built without InternalOptions::write_binary_record_layout writes the layout. Set only through the test access
// (InMemoryStoreShadowAccess::write_layout_by_default), by a test run that declares the check.
std::atomic<bool>& layout_by_default_slot() {
    static std::atomic<bool> slot{false};
    return slot;
}
#endif
// The process default of InternalOptions::write_binary_record_layout: not to write the layout, unless a test run declared otherwise.
bool layout_written_by_default() noexcept {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    return layout_by_default_slot().load();
#else
    return false;
#endif
}
detail::record_v3::Configuration configured_store_settings() {
    auto                           configuration = detail::record_v3::schema_data().configuration;
    detail::ShadowConfigurationHook hook;
    {
        std::lock_guard lock(default_observer_mutex());
        hook = std::exchange(next_configuration_hook_slot(), {});
    }
    if (hook) {
        hook(configuration);
    }
    return configuration;
}

struct ResolvedMemoryStoreConfig {
    detail::record_v3::Configuration configuration;
    std::size_t                      history_chunk_entries = 0;
    std::int64_t                     write_format          = 3;
    bool                             v3_authoritative      = true;
    bool                             writes_layout         = true;
};

ResolvedMemoryStoreConfig resolve_memory_store_config(
    const detail::InMemoryStoreShadowAccess::InternalOptions& options) {
    if (options.write_format.has_value() &&
        !detail::record_v3::is_allowed_write_format(*options.write_format)) {
        throw std::invalid_argument("Unsupported InMemoryProgramTransitionStore write_format: " +
                                    std::to_string(*options.write_format));
    }
    ResolvedMemoryStoreConfig out;
    out.configuration = configured_store_settings();
    if (options.kept_scopes_budget_bytes.has_value()) {
        if (*options.kept_scopes_budget_bytes >
            static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
            throw std::invalid_argument("the kept scopes budget must be a non-negative byte size");
        }
        out.configuration.kept_scopes_budget_bytes =
            static_cast<std::int64_t>(*options.kept_scopes_budget_bytes);
        (void)detail::memory_v3::checked_kept_scopes_budget_bytes(out.configuration);
    }
    out.history_chunk_entries = checked_history_chunk_entries(out.configuration);
    if (options.write_format.has_value()) {
        out.write_format = *options.write_format;
        if (out.write_format == 3) {
            if (options.write_binary_record_layout.has_value() && !*options.write_binary_record_layout) {
                throw std::invalid_argument(
                    "InMemoryProgramTransitionStore write_format 3 requires writing the v3 binary record layout");
            }
            out.v3_authoritative = true;
            out.writes_layout    = true;
        } else {
            out.v3_authoritative = false;
            out.writes_layout    = options.write_binary_record_layout.value_or(false);
        }
    } else if (options.write_binary_record_layout.has_value()) {
        // Legacy Options{true} / Options{false} compatibility preserves format 2 + optional shadow layout.
        out.write_format     = 2;
        out.v3_authoritative = false;
        out.writes_layout    = *options.write_binary_record_layout;
    } else if (layout_written_by_default()) {
        out.write_format     = 2;
        out.v3_authoritative = false;
        out.writes_layout    = true;
    } else {
        out.write_format     = InMemoryProgramTransitionStore::default_write_format();
        out.v3_authoritative = (out.write_format == 3);
        out.writes_layout    = out.v3_authoritative;
    }
    return out;
}

class HintRollbackGuard final {
public:
    HintRollbackGuard(detail::OwnHeadHints& hints, std::string_view owner, std::string_view run_id) noexcept
        : hints_(hints), owner_(owner), run_id_(run_id) {}
    ~HintRollbackGuard() {
        if (!committed_) hints_.erase(owner_, run_id_);
    }
    HintRollbackGuard(const HintRollbackGuard&)            = delete;
    HintRollbackGuard& operator=(const HintRollbackGuard&) = delete;

    void committed() noexcept { committed_ = true; }

private:
    detail::OwnHeadHints& hints_;
    std::string_view      owner_;
    std::string_view      run_id_;
    bool                  committed_ = false;
};

class VouchedMemoryV3Reads final : public detail::transition::TransitionReads {
public:
    VouchedMemoryV3Reads(detail::transition::TransitionReads&                    inner,
                         const detail::OwnHeadHints::VouchedRunHistory*          vouched,
                         std::string_view                                        run_id,
                         const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command =
                             nullptr) noexcept
        : inner_(inner), vouched_(vouched), run_id_(run_id), vouched_latest_command_(vouched_latest_command) {}

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        return inner_.graph_migration_capsule(run_id, lineage_head_id);
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        return inner_.effect_id_published(run_id, effect_id);
    }
    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        return inner_.command_log(run_id);
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        if (vouched_latest_command_ && run_id == run_id_) return *vouched_latest_command_;
        return inner_.latest_command(run_id);
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        return inner_.run_record(run_id, lock);
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
        return inner_.lineage_head(lineage_id, lock);
    }
    std::optional<ProgramRunGeneration> generation(
        std::string_view lineage_id, std::uint64_t ordinal) override {
        return inner_.generation(lineage_id, ordinal);
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        return inner_.run_lineage_id(run_id);
    }
    Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        return inner_.context_history(run_id);
    }
    LatestContextPublication latest_context_publication(std::string_view run_id) override {
        if (vouched_ && run_id == run_id_ && vouched_->context_known) {
            return {true, vouched_->latest_context};
        }
        return inner_.latest_context_publication(run_id);
    }
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override {
        return inner_.context_history_is_intact(history);
    }
    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        return inner_.synthesis_heads(run_id);
    }
    Borrowed<std::vector<HookOutboxEntry>> hook_heads(
        std::string_view run_id, const ProgramRunRecord& run) override {
        return inner_.hook_heads(run_id, run);
    }
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override {
        if (vouched_ && run_id == run_id_ && vouched_->hooks_known) {
            const auto found = vouched_->hook_heads.find(std::string(invocation_id));
            if (found == vouched_->hook_heads.end()) return std::nullopt;
            validate_program_hook_outbox_entry(found->second, run);
            return found->second;
        }
        return inner_.hook_head_for_invocation(run_id, invocation_id, run);
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        return inner_.journal_record(run_id, lock);
    }
    std::optional<ProgramChildRelationHead> relation_head(
        std::string_view parent_run_id, Lock lock) override {
        return inner_.relation_head(parent_run_id, lock);
    }
    std::optional<ProgramChildRelation> relation_row(
        std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override {
        return inner_.relation_row(parent_run_id, child_run_id, lock);
    }

private:
    detail::transition::TransitionReads&                       inner_;
    const detail::OwnHeadHints::VouchedRunHistory*             vouched_;
    std::string_view                                           run_id_;
    const std::optional<ProgramJavaScriptCommandJournalEntry>* vouched_latest_command_ = nullptr;
};

// The subjects of a write for a check, read from the typed values the write carries. Nothing here reads a layout.
void note_lineage(detail::ShadowWrite& write, const ProgramRunLineage& head) {
    if (std::find(write.lineages.begin(), write.lineages.end(), head.lineage_id()) == write.lineages.end())
        write.lineages.push_back(std::string(head.lineage_id()));
    write.lineage_heads.emplace_back(std::string(head.lineage_id()), std::string(head.id()));
}
void note_run(detail::ShadowWrite& write, std::string_view run_id) {
    if (std::find(write.runs.begin(), write.runs.end(), run_id) == write.runs.end())
        write.runs.emplace_back(run_id);
}
detail::ShadowWrite describe_publication(std::string_view owner, const ProgramTransitionPublication& publication,
                                         const GraphMigrationCapsule* capsule, const ProgramExecutionLease* expected_lease,
                                         const ProgramExecutionLease* next_lease) {
    detail::ShadowWrite write;
    write.kind  = detail::ShadowWrite::Kind::Publication;
    write.owner = std::string(owner);
    write.has_run_lineage   = publication.run_lineage.has_value();
    write.has_fork_source   = publication.fork_source_lineage.has_value();
    write.has_replay_source = publication.recorded_replay_source_lineage.has_value();
    write.ends_the_run      = detail::transition::is_final(publication.run_record.continuation().state);
    if (expected_lease) write.expected_lease_id = std::string(expected_lease->id());
    if (next_lease) write.next_lease_id = std::string(next_lease->id());
    write.carries_events    = !publication.events.empty();
    write.carries_effects   = !publication.effects.empty();
    write.carries_commands  = !publication.commands.empty();
    write.carries_syntheses = !publication.child_synthesis_records.empty();
    write.carries_context   = publication.context_publication.has_value();
    write.carries_hooks     = !publication.hook_outbox_entries.empty();
    note_run(write, publication.run_record.run_id());
    note_run(write, publication.run_record.logical_run_id());
    for (const auto* lineage :
         {&publication.run_lineage, &publication.fork_source_lineage, &publication.recorded_replay_source_lineage}) {
        if (*lineage) note_lineage(write, **lineage);
    }
    if (publication.run_generation) {
        write.generations.emplace_back(std::string(publication.run_generation->lineage_id()),
                                       publication.run_generation->generation());
    }
    for (const auto& effect : publication.effects) write.effect_ids.push_back(std::string(effect.effect().effect_id()));
    if (capsule) {
        write.capsules.emplace_back(std::string(capsule->source_run_id()), std::string(capsule->source_lineage_head_id()));
    }
    return write;
}
detail::ShadowWrite describe_relation(detail::ShadowWrite::Kind kind, std::string_view owner,
                                      std::string_view parent_run_id, const ProgramChildRecord& child) {
    detail::ShadowWrite write;
    write.kind  = kind;
    write.owner = std::string(owner);
    note_run(write, parent_run_id);
    write.children.push_back(child.child_run_id);
    return write;
}

}  // namespace

struct InMemoryProgramTransitionStore::Impl {
    using EffectIdSet = std::set<std::string, StringLess>;

    struct Stored {
        ProgramRunRecord                                                run;
        ProgramJournalRecord                                            journal;
        std::vector<ProgramEvent>                                       events;
        std::vector<ProgramEffectOutboxEntry>                           effects;
        HistoryChunkPtr<ProgramJavaScriptCommandJournalEntry>           commands;
        HistoryChunkPtr<ProgramContextPublication>                      context_publications;
        std::shared_ptr<const std::vector<ProgramChildSynthesisRecord>> child_syntheses;
        ProgramTransitionHistoryPtr                                     history;
        std::optional<MigrationPlan>                                    migration_plan;
        std::optional<std::string>                                      lineage_id;
        std::string                                                     bytes;
    };
    struct RunHookHeads {
        std::map<std::string, std::shared_ptr<const HookOutboxEntry>, std::less<>> by_invocation;
        mutable std::shared_ptr<const std::vector<HookOutboxEntry>>                cached_sorted;

        const std::vector<HookOutboxEntry>& sorted_entries() const {
            if (!cached_sorted) {
                auto entries = std::make_shared<std::vector<HookOutboxEntry>>();
                entries->reserve(by_invocation.size());
                for (const auto& [_, entry] : by_invocation) entries->push_back(*entry);
                cached_sorted = std::move(entries);
            }
            return *cached_sorted;
        }
    };
    /// One parent's relation head and rows. Changed in place under `mutex`; a change is staged first so that
    /// committing it cannot throw.
    struct RelationSet {
        std::optional<ProgramChildRelationHead>                 head;
        std::map<std::string, ProgramChildRelation, StringLess> rows;
    };
    /// A relation change prepared by stage_relations(): every allocation is done, commit() cannot throw.
    struct RelationStage {
        ScopedKey                                               set_key;
        RelationSet*                                            set = nullptr;
        std::map<ScopedKey, RelationSet, ScopedKeyLess>         inserted_set;
        std::map<std::string, ProgramChildRelation, StringLess> inserted_row;
        ProgramChildRelation*                                   replaced_row = nullptr;
        std::optional<ProgramChildRelation>                     row;
        std::optional<ProgramChildRelationHead>                 head;
        RelationSet*                                            closed_set = nullptr;
        std::optional<ProgramChildRelationHead>                 closed_head;
    };
    explicit Impl(const ResolvedMemoryStoreConfig& config, std::size_t own_head_hint_capacity)
        : history_chunk_entries(config.history_chunk_entries),
          write_format(config.write_format),
          v3_authoritative(config.v3_authoritative),
          writes_layout(config.writes_layout),
          v3([&]() -> std::unique_ptr<detail::memory_v3::MemoryV3Storage> {
              if (!config.writes_layout) return nullptr;
              auto scopes              = detail::memory_v3::checked_kept_scope_options(config.configuration);
              scopes.keep_head_content = config.v3_authoritative;
              return std::make_unique<detail::memory_v3::MemoryV3Storage>(
                  config.configuration, detail::memory_v3::LayoutOptions{config.history_chunk_entries}, scopes);
          }()),
          observer((config.writes_layout && !config.v3_authoritative) ? current_default_observer() : nullptr),
          own_heads(own_head_hint_capacity) {}

#if NEOGRAPH_STORE_HAS_SHARED_MUTEX
    using StoreMutex     = std::shared_mutex;
    using StoreReadLock  = std::shared_lock<std::shared_mutex>;
    using StoreWriteLock = std::unique_lock<std::shared_mutex>;
#else
    using StoreMutex     = std::mutex;
    using StoreReadLock  = std::unique_lock<std::mutex>;
    using StoreWriteLock = std::unique_lock<std::mutex>;
#endif

    mutable StoreMutex                                                            mutex;
    std::map<ScopedKey, RelationSet, ScopedKeyLess>                               relations;
    std::map<ScopedKey, std::shared_ptr<const Stored>, ScopedKeyLess>             runs;
    std::map<ScopedKey, RunHookHeads, ScopedKeyLess>                              run_hook_heads;
    std::map<ScopedKey, std::shared_ptr<const StoredLineage>, ScopedKeyLess>      lineages;
    std::map<TripleKey, GraphMigrationCapsule, TripleKeyLess>                     graph_migration_capsules;
    std::map<ScopedKey, ProgramExecutionLease, ScopedKeyLess>                     execution_leases;
    std::map<ScopedKey, EffectIdSet, ScopedKeyLess>                               effect_ids;
    std::optional<ProgramTransitionFaultPoint>                        fault;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    detail::LineageCopyCounts                                         lineage_copy_counts;
#endif

    std::size_t  history_chunk_entries;
    std::int64_t write_format = 3;
    /// True when the v3 layout is authoritative (write_format == 3); format-2 typed maps stay unused.
    const bool v3_authoritative = true;
    /// Whether a write plans, stages and commits the v3 layout (always true at format 3; optional shadow at format 2).
    const bool writes_layout;
    /// The v3 layout: authoritative storage at format 3, or shadow layout beside typed maps at format 2. Guarded by
    /// `mutex`. Its chunk size is the declared history_chunk_entries setting.
    std::unique_ptr<detail::memory_v3::MemoryV3Storage> v3;
    mutable detail::OwnHeadHints                        own_heads;
    /// Taken by every write path of a format-2 store that writes the shadow layout, before `mutex`, and held until the
    /// check has run. At format 3 `plan_hook` is guarded directly by `mutex`.
    std::mutex                                    shadow_gate;
    std::shared_ptr<const detail::ShadowObserver> observer;
    detail::ShadowPlanHook                        plan_hook;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// The layout work done, read by the test access. Counted only where a store that writes the layout does the work.
    struct LayoutWork {
        std::atomic<std::uint64_t> publication_plans{0};
        std::atomic<std::uint64_t> takeover_plans{0};
        std::atomic<std::uint64_t> relation_plans{0};
        std::atomic<std::uint64_t> staged_bytes{0};
        std::atomic<std::uint64_t> gate_holds{0};
    } layout_work;
#endif
    /// The write kinds the layout is planned for.
    enum class LayoutWrite : std::uint8_t { Publication, Takeover, Relation };

    /// The write gate of a format-2 shadow write path; authoritative format-3 stores and non-shadow stores take none.
    std::unique_lock<std::mutex> hold_gate() {
        if (!writes_layout || v3_authoritative) return {};
#if defined(NEOGRAPH_PROGRAM_TESTING)
        layout_work.gate_holds.fetch_add(1, std::memory_order_relaxed);
#endif
        return std::unique_lock<std::mutex>(shadow_gate);
    }

    class Reads;
    /// Prepares the writes of a relation plan; throws before anything changed.
    RelationStage stage_relations(std::string_view                                 owner,
                                  const std::optional<ProgramChildRelation>&       row,
                                  const std::optional<ProgramChildRelationHead>&   head,
                                  const std::optional<ProgramChildRelationHead>&   closed_head);
    void commit_relations(RelationStage& stage) noexcept;

    /// Throws the injected fault when it is armed at `point` (and disarms it). The caller holds `mutex`.
    void inject(ProgramTransitionFaultPoint point) {
        if (fault && *fault == point) {
            fault.reset();
            throw ProgramTransitionInjectedFault(point);
        }
    }

    /// Stages the v3 transaction `make_plan` plans on a new stage, and checks it. Nothing in the layout changes; the
    /// returned stage is committed (or dropped) by the caller. A refusal of the layout or of the writer, after the typed
    /// validator accepted the write, is a ShadowDisagreement. An injected fault or an allocation failure passes through.
    template <class MakePlan>
    detail::memory_v3::Stage stage_v3([[maybe_unused]] LayoutWrite kind, MakePlan&& make_plan) {
        inject(ProgramTransitionFaultPoint::AfterValidate);
        detail::memory_v3::Stage stage = v3->layout().begin_stage();
        try {
            detail::memory_v3::WritePlan plan = make_plan(stage);
#if defined(NEOGRAPH_PROGRAM_TESTING)
            note_plan(kind, plan);
#endif
            inject(ProgramTransitionFaultPoint::AfterEncode);
            if (plan_hook) plan_hook(plan);
            stage_plan(stage, plan);
            const detail::memory_v3::StageVerdict verdict = stage.check();
            if (!verdict.ok()) {
                throw detail::ShadowDisagreement(detail::ShadowFailure::StageVerdict,
                                                 "the v3 layout refused the stage: " + verdict.detail)
                    .with_verdict(verdict.kind);
            }
        } catch (const detail::ShadowDisagreement&) {
            throw;
        } catch (const detail::memory_v3::WriteRefused& error) {
            throw detail::ShadowDisagreement(detail::ShadowFailure::PlanRefused, error.what()).with_refusal(error.reason());
        } catch (const detail::record_v3::RecordV3Error& error) {
            throw detail::ShadowDisagreement(detail::ShadowFailure::EncodeRefused, error.what())
                .with_record_error(error.code());
        } catch (const std::invalid_argument& error) {
            throw detail::ShadowDisagreement(detail::ShadowFailure::StageRejected, error.what());
        } catch (const std::logic_error& error) {
            throw detail::ShadowDisagreement(detail::ShadowFailure::StageRejected, error.what());
        }
        return stage;
    }

    template <class MakePlan>
    detail::memory_v3::Stage stage_v3_authoritative([[maybe_unused]] LayoutWrite kind, MakePlan&& make_plan,
                                                    detail::memory_v3::StageVerdict& verdict) {
        inject(ProgramTransitionFaultPoint::AfterValidate);
        detail::memory_v3::Stage     stage = v3->layout().begin_stage();
        detail::memory_v3::WritePlan plan  = make_plan(stage);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        note_plan(kind, plan);
#endif
        inject(ProgramTransitionFaultPoint::AfterEncode);
        if (plan_hook) plan_hook(plan);
        stage_plan(stage, plan, kind == LayoutWrite::Publication);
        verdict = stage.check();
        return stage;
    }

#if defined(NEOGRAPH_PROGRAM_TESTING)
    void note_plan(LayoutWrite kind, const detail::memory_v3::WritePlan& plan) noexcept {
        auto& plans = kind == LayoutWrite::Publication ? layout_work.publication_plans
                    : kind == LayoutWrite::Takeover    ? layout_work.takeover_plans
                                                       : layout_work.relation_plans;
        plans.fetch_add(1, std::memory_order_relaxed);
        std::uint64_t bytes = 0;
        for (const auto& segment : plan.segments) bytes += segment.segment.header.size() + segment.segment.body.size();
        layout_work.staged_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }
#endif

    /// Stages a plan on `stage` piece by piece, so that a fault can be armed after each kind of step. The same calls as
    /// MemoryV3Codec::apply_write_plan makes, in the same order within a piece.
    void stage_plan(detail::memory_v3::Stage& stage, detail::memory_v3::WritePlan& plan,
                    bool allow_legacy_fault_aliases = false) {
        using detail::memory_v3::MemoryV3Codec;
        using detail::memory_v3::StreamKind;
        using detail::memory_v3::WritePlan;
        // The binding names every member of the plan: a member added to WritePlan stops this from compiling, instead of
        // being left out of the transaction.
        auto& [segments, effect_rows, capsule_rows, synthesis_rows, generation_rows, child_rows, run_lineages, run_moves,
               relation_moves, lineage_moves, read_refs, edges, vouched, staged_blobs, shared_blobs,
               segment_blob_edges] = plan;
        (void)vouched;
        (void)staged_blobs;
        if (!fault.has_value()) {
            MemoryV3Codec::apply_write_plan(stage, plan);
            return;
        }
        const auto take_segments = [](auto& all, StreamKind kind) {
            WritePlan part;
            for (auto& segment : all) {
                if (segment.key.kind == kind) part.segments.push_back(std::move(segment));
            }
            return part;
        };
        {
            WritePlan part = take_segments(segments, StreamKind::Run);
            part.shared_blobs = std::move(shared_blobs);
            part.run_lineages = std::move(run_lineages);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.segments.empty()) {
                inject(ProgramTransitionFaultPoint::AfterRunSegment);
                if (allow_legacy_fault_aliases) {
                    inject(ProgramTransitionFaultPoint::AfterRunSnapshot);
                    inject(ProgramTransitionFaultPoint::AfterJournalSnapshot);
                    inject(ProgramTransitionFaultPoint::AfterEventSnapshot);
                    inject(ProgramTransitionFaultPoint::AfterContextSnapshot);
                    inject(ProgramTransitionFaultPoint::AfterHookSnapshot);
                }
            }
        }
        {
            WritePlan part = take_segments(segments, StreamKind::Lineage);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.segments.empty()) inject(ProgramTransitionFaultPoint::AfterLineageSegment);
            if (allow_legacy_fault_aliases) inject(ProgramTransitionFaultPoint::AfterLineageSnapshot);
        }
        {
            WritePlan part = take_segments(segments, StreamKind::Relation);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.segments.empty()) inject(ProgramTransitionFaultPoint::AfterRelationSegment);
            if (allow_legacy_fault_aliases) inject(ProgramTransitionFaultPoint::AfterRelationSnapshot);
        }
        {
            WritePlan part;
            part.effect_rows        = std::move(effect_rows);
            part.capsule_rows       = std::move(capsule_rows);
            part.synthesis_rows     = std::move(synthesis_rows);
            part.generation_rows    = std::move(generation_rows);
            part.child_rows         = std::move(child_rows);
            part.edges              = std::move(edges);
            part.segment_blob_edges = std::move(segment_blob_edges);
            MemoryV3Codec::apply_write_plan(stage, part);
            inject(ProgramTransitionFaultPoint::AfterIndexRows);
            if (allow_legacy_fault_aliases) inject(ProgramTransitionFaultPoint::AfterEffectSnapshot);
        }
        {
            WritePlan part;
            part.run_moves = std::move(run_moves);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.run_moves.empty()) inject(ProgramTransitionFaultPoint::AfterRunRefMove);
        }
        {
            WritePlan part;
            part.lineage_moves = std::move(lineage_moves);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.lineage_moves.empty()) inject(ProgramTransitionFaultPoint::AfterLineageRefMove);
        }
        {
            WritePlan part;
            part.relation_moves = std::move(relation_moves);
            MemoryV3Codec::apply_write_plan(stage, part);
            if (!part.relation_moves.empty()) inject(ProgramTransitionFaultPoint::AfterRelationRefMove);
        }
        {
            // The refs the validation read and the write does not move: held by the stage's check with the moved ones.
            WritePlan part;
            part.read_refs = std::move(read_refs);
            MemoryV3Codec::apply_write_plan(stage, part);
        }
    }

    /// Commits the v3 stage. It cannot move anything unless it returns true; when it returns false (a stage that has just
    /// passed check() under the same mutex, so a defect) the caller throws before the typed layout changes either.
    static void commit_v3(detail::memory_v3::Stage& stage) {
        if (!stage.commit()) {
            throw detail::ShadowDisagreement(detail::ShadowFailure::CommitDeclined,
                                             "the v3 layout declined a stage that had passed its check");
        }
    }

    void notify(const InMemoryProgramTransitionStore& store, const detail::ShadowWrite& write) {
        const auto observer_copy = observer;
        if (observer_copy) (*observer_copy)(store, *v3, write);
    }

    /// Runs `body` for a write whose subjects are in `write` and tells the check how it ended, whatever the answer and
    /// also when it throws. The caller holds `shadow_gate`. `record` stores the answer in the write.
    template <class Body, class Record>
    auto run_observed(const InMemoryProgramTransitionStore& store, detail::ShadowWrite& write, bool observed, Body&& body,
                      Record&& record) -> decltype(body()) {
        if (!observed) return body();
        std::optional<decltype(body())> answer;
        try {
            answer.emplace(body());
        } catch (...) {
            write.threw = true;
            notify(store, write);
            throw;
        }
        record(write, *answer);
        notify(store, write);
        return std::move(*answer);
    }

    ProgramTransitionPublishResult publish(std::string_view owner, std::string_view expected,
                                           std::uint64_t expected_fence, ProgramTransitionPublication publication,
                                           const ProgramGraphSafePointEvidence* safe_point_evidence,
                                           const GraphMigrationCapsule* safe_point_capsule,
                                           const ProgramExecutionLease* expected_lease,
                                           const ProgramExecutionLease* next_lease, detail::ShadowWrite* shadow);
    struct PlannedPublicationAttempt {
        std::optional<ProgramTransitionPublishResult>                   early_result;
        std::optional<detail::memory_v3::Stage>                         stage;
        detail::memory_v3::StageVerdict                                 verdict;
        std::optional<ProgramOwnHeadHint>                         previous_hint;
        std::shared_ptr<detail::OwnHeadHints::VouchedRunHistory>  previous_vouched;
        bool                                                            had_current = false;
    };

    PlannedPublicationAttempt plan_v3_publication_attempt(
        std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
        const ProgramTransitionPublication& publication, std::string_view publication_bytes,
        const detail::record_v3::VouchedText& vouched_publication,
        const ProgramGraphSafePointEvidence* safe_point_evidence,
        const GraphMigrationCapsule* safe_point_capsule, const ProgramExecutionLease* expected_lease,
        const ProgramExecutionLease* next_lease, bool check_stage_now);
    ProgramTransitionPublishResult commit_planned_v3_publication(
        std::string_view owner, std::string_view expected, const ProgramTransitionPublication& publication,
        PlannedPublicationAttempt& attempt, bool allow_before_commit_fault);
    ProgramTransitionPublishResult publish_v3_serial_locked(
        std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
        const ProgramTransitionPublication& publication, std::string_view publication_bytes,
        const detail::record_v3::VouchedText& vouched_publication,
        const ProgramGraphSafePointEvidence* safe_point_evidence,
        const GraphMigrationCapsule* safe_point_capsule, const ProgramExecutionLease* expected_lease,
        const ProgramExecutionLease* next_lease);
    ProgramTransitionPublishResult publish_v3(std::string_view owner, std::string_view expected,
                                              std::uint64_t expected_fence, ProgramTransitionPublication publication,
                                              const ProgramGraphSafePointEvidence* safe_point_evidence,
                                              const GraphMigrationCapsule* safe_point_capsule,
                                              const ProgramExecutionLease* expected_lease,
                                              const ProgramExecutionLease* next_lease);
    ProgramTransitionPublishResult takeover(std::string_view owner, std::string_view run_id,
                                            std::string_view expected_journal_head, std::uint64_t expected_fence,
                                            const ProgramExecutionLease* expected_lease, detail::ShadowWrite* shadow);
    ProgramTransitionPublishResult takeover_v3(std::string_view owner, std::string_view run_id,
                                               std::string_view expected_journal_head, std::uint64_t expected_fence,
                                               const ProgramExecutionLease* expected_lease);
    template <class Planned>
    ProgramChildRelationOutcome commit_relation(Reads& reads, std::string_view owner, Planned&& planned);
    template <class Planned>
    ProgramChildRelationOutcome commit_relation_v3(detail::transition::TransitionReads& reads, std::string_view owner,
                                                   Planned&& planned);
    ProgramChildRelationOutcome relation_insert(std::string_view owner, std::string_view parent_run_id,
                                                std::uint64_t expected_parent_fence, const ProgramChildRecord& child);
    ProgramChildRelationOutcome relation_update(std::string_view owner, std::string_view parent_run_id,
                                                std::uint64_t expected_parent_fence,
                                                std::optional<std::uint64_t> expected_row_version,
                                                const ProgramChildRecord& next);
    ProgramChildRelationOutcome relation_insert_v3(std::string_view owner, std::string_view parent_run_id,
                                                   std::uint64_t expected_parent_fence,
                                                   const ProgramChildRecord& child);
    ProgramChildRelationOutcome relation_update_v3(std::string_view owner, std::string_view parent_run_id,
                                                   std::uint64_t expected_parent_fence,
                                                   std::optional<std::uint64_t> expected_row_version,
                                                   const ProgramChildRecord& next);
};


// The stored state as the transition validator reads it. The caller holds `mutex`, so what
// a read points into stays as it is until the publication is staged.
class InMemoryProgramTransitionStore::Impl::Reads final
    : public detail::transition::TransitionReads {
public:
    Reads(const Impl& impl, std::string_view owner_scope) : impl_(impl), owner_scope_(owner_scope) {}

    std::optional<GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        const auto found = impl_.graph_migration_capsules.find(
            TripleKeyView{owner_scope_, run_id, lineage_head_id});
        if (found == impl_.graph_migration_capsules.end()) return std::nullopt;
        return found->second;
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        const auto found = impl_.effect_ids.find(ScopedKeyView{owner_scope_, run_id});
        return found != impl_.effect_ids.end() && found->second.contains(effect_id);
    }
    Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        const auto* run = stored(run_id);
        if (!run || !run->commands || run->commands->total_count == 0) {
            return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(no_command_entries());
        }
        if (!run->commands->previous) {
            return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(run->commands->entries);
        }
        return Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            flatten_history_chunks(run->commands));
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(
        std::string_view run_id) override {
        const auto* run = stored(run_id);
        return run ? latest_chunk_entry(run->commands) : std::nullopt;
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
        const auto* run = stored(run_id);
        if (!run) return std::nullopt;
        return run->run;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        const auto* lineage = stored_lineage(lineage_id);
        if (!lineage) return std::nullopt;
        return lineage->head;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id,
                                                   std::uint64_t    ordinal) override {
        const auto* lineage = stored_lineage(lineage_id);
        if (!lineage || !lineage->generations) return std::nullopt;
        const auto found = lineage->generations->find(ordinal);
        if (found == lineage->generations->end()) return std::nullopt;
        return *found->second;
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto* run = stored(run_id);
        return run ? run->lineage_id : std::nullopt;
    }
    LatestContextPublication latest_context_publication(
        std::string_view run_id) override {
        const auto* run = stored(run_id);
        return {true, run ? latest_chunk_entry(run->context_publications) : std::nullopt};
    }
    Borrowed<std::vector<ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        const auto* run = stored(run_id);
        if (!run || !run->context_publications || run->context_publications->total_count == 0) {
            return Borrowed<std::vector<ProgramContextPublication>>(no_context_publications());
        }
        if (!run->context_publications->previous) {
            return Borrowed<std::vector<ProgramContextPublication>>(run->context_publications->entries);
        }
        return Borrowed<std::vector<ProgramContextPublication>>(
            flatten_history_chunks(run->context_publications));
    }
    Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        const auto* run = stored(run_id);
        return Borrowed<std::vector<ProgramChildSynthesisRecord>>(
            run && run->child_syntheses ? *run->child_syntheses : no_child_syntheses());
    }
    Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id,
                                                      const ProgramRunRecord&) override {
        const auto found = impl_.run_hook_heads.find(ScopedKeyView{owner_scope_, run_id});
        if (found == impl_.run_hook_heads.end()) {
            return Borrowed<std::vector<HookOutboxEntry>>(no_hook_outbox_entries());
        }
        return Borrowed<std::vector<HookOutboxEntry>>(found->second.sorted_entries());
    }
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id,
        const ProgramRunRecord&) override {
        const auto found = impl_.run_hook_heads.find(ScopedKeyView{owner_scope_, run_id});
        if (found == impl_.run_hook_heads.end()) return std::nullopt;
        const auto entry = found->second.by_invocation.find(invocation_id);
        if (entry == found->second.by_invocation.end()) return std::nullopt;
        return *entry->second;
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        const auto* run = stored(run_id);
        if (!run) return std::nullopt;
        return run->journal;
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id,
                                                          Lock) override {
        const auto found = impl_.relations.find(ScopedKeyView{owner_scope_, parent_run_id});
        if (found == impl_.relations.end()) return std::nullopt;
        return found->second.head;
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                     std::string_view child_run_id, Lock) override {
        const auto set = impl_.relations.find(ScopedKeyView{owner_scope_, parent_run_id});
        if (set == impl_.relations.end()) return std::nullopt;
        const auto row = set->second.rows.find(child_run_id);
        if (row == set->second.rows.end()) return std::nullopt;
        return row->second;
    }

private:
    const Stored* stored(std::string_view run_id) const {
        const auto found = impl_.runs.find(ScopedKeyView{owner_scope_, run_id});
        return found == impl_.runs.end() ? nullptr : found->second.get();
    }
    const StoredLineage* stored_lineage(std::string_view lineage_id) const {
        const auto found = impl_.lineages.find(ScopedKeyView{owner_scope_, lineage_id});
        return found == impl_.lineages.end() ? nullptr : found->second.get();
    }

    const Impl&      impl_;
    std::string_view owner_scope_;
};
InMemoryProgramTransitionStore::Impl::RelationStage InMemoryProgramTransitionStore::Impl::stage_relations(
    std::string_view                               owner,
    const std::optional<ProgramChildRelation>&     row,
    const std::optional<ProgramChildRelationHead>& head,
    const std::optional<ProgramChildRelationHead>& closed_head) {
    RelationStage stage;
    if (row && head) {
        const auto found = relations.find(ScopedKeyView{owner, head->data().parent_run_id});
        if (found == relations.end()) {
            stage.set_key = ScopedKey{std::string(owner), std::string(head->data().parent_run_id)};
            RelationSet set;
            set.head = *head;
            set.rows.emplace(row->child_run_id(), *row);
            stage.inserted_set.emplace(stage.set_key, std::move(set));
        } else {
            stage.set = &found->second;
            const auto existing = found->second.rows.find(row->child_run_id());
            if (existing == found->second.rows.end())
                stage.inserted_row.emplace(row->child_run_id(), *row);
            else
                stage.replaced_row = &existing->second;
            stage.row = *row;
        }
        stage.head = *head;
    }
    if (closed_head) {
        const auto found = relations.find(ScopedKeyView{owner, closed_head->data().parent_run_id});
        if (found != relations.end()) {
            stage.closed_set  = &found->second;
            stage.closed_head = *closed_head;
        }
    }
    return stage;
}

void InMemoryProgramTransitionStore::Impl::commit_relations(RelationStage& stage) noexcept {
    if (!stage.inserted_set.empty()) {
        relations.merge(stage.inserted_set);
    } else if (stage.set) {
        if (!stage.inserted_row.empty()) stage.set->rows.merge(stage.inserted_row);
        else if (stage.replaced_row) *stage.replaced_row = std::move(*stage.row);
        stage.set->head = std::move(*stage.head);
    }
    if (stage.closed_set) stage.closed_set->head = std::move(*stage.closed_head);
}

std::int64_t InMemoryProgramTransitionStore::default_write_format() noexcept {
    return static_cast<std::int64_t>(detail::record_v3::schema_data().configuration.write_format);
}

InMemoryProgramTransitionStore::InMemoryProgramTransitionStore()
    : InMemoryProgramTransitionStore(Options{}) {}
InMemoryProgramTransitionStore::InMemoryProgramTransitionStore(Options options)
    : InMemoryProgramTransitionStore(std::make_unique<Impl>(
          resolve_memory_store_config(detail::InMemoryStoreShadowAccess::InternalOptions{
              std::nullopt, std::nullopt, options.own_head_hint_capacity, options.kept_scopes_budget_bytes}),
          options.own_head_hint_capacity)) {}
InMemoryProgramTransitionStore::InMemoryProgramTransitionStore(std::unique_ptr<Impl> impl) noexcept
    : impl_(std::move(impl)) {}
InMemoryProgramTransitionStore::~InMemoryProgramTransitionStore() = default;
InMemoryProgramTransitionStore::InMemoryProgramTransitionStore(
    InMemoryProgramTransitionStore&&) noexcept = default;
InMemoryProgramTransitionStore& InMemoryProgramTransitionStore::operator=(
    InMemoryProgramTransitionStore&&) noexcept = default;

void InMemoryProgramTransitionStore::fail_next_publication_for_testing(
    ProgramTransitionFaultPoint point) {
    Impl::StoreWriteLock lock(impl_->mutex);
    impl_->fault = point;
}

std::optional<ProgramOwnHeadHint> InMemoryProgramTransitionStore::own_head_hint(std::string_view owner_scope,
                                                                                std::string_view run_id) const {
    if (!impl_->v3_authoritative) return std::nullopt;
    return impl_->own_heads.get(owner_scope, run_id);
}

void InMemoryProgramTransitionStore::forget_own_head(std::string_view owner_scope,
                                                     std::string_view run_id) const noexcept {
    if (!impl_->v3_authoritative) return;
    impl_->own_heads.erase(owner_scope, run_id);
}

std::optional<ProgramRunPublicationHead>
InMemoryProgramTransitionStore::load_run_publication_head_sync(std::string_view owner,
                                                         std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadRunPublicationHead);
    if (owner.empty() || run_id.empty()) return std::nullopt;
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).run_publication_head(owner, run_id);
        }
        const auto found = impl_->runs.find(ScopedKeyView{owner, run_id});
        if (found == impl_->runs.end()) return std::nullopt;
        snapshot = found->second;
    }
    detail::validate_run_publication_head(snapshot->run, snapshot->journal, owner, run_id);
    return ProgramRunPublicationHead{snapshot->run, snapshot->journal};
}

std::optional<ProgramCommandPublicationHead>
InMemoryProgramTransitionStore::load_command_publication_head_sync(std::string_view owner,
                                                             std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadCommandPublicationHead);
    if (owner.empty() || run_id.empty()) return std::nullopt;
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).command_publication_head(owner, run_id);
        }
        const auto found = impl_->runs.find(ScopedKeyView{owner, run_id});
        if (found == impl_->runs.end()) return std::nullopt;
        snapshot = found->second;
    }
    ProgramCommandPublicationHead head{snapshot->run, snapshot->journal, latest_chunk_entry(snapshot->commands)};
    detail::validate_command_publication_head(head, owner, run_id);
    return head;
}
std::optional<ProgramRunRecord> InMemoryProgramTransitionStore::load_sync(std::string_view o,
                                                                     std::string_view r) const {
    detail::note_store_method(detail::StoreMethod::Load);
    if (o.empty() || r.empty()) return std::nullopt;
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).run(o, r);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return std::nullopt;
        snapshot = found->second;
    }
    return snapshot->run;
}
std::optional<ProgramJournalRecord> InMemoryProgramTransitionStore::latest_sync(
    std::string_view o, std::string_view r) const {
    detail::note_store_method(detail::StoreMethod::Latest);
    if (o.empty() || r.empty()) return std::nullopt;
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).latest(o, r);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return std::nullopt;
        snapshot = found->second;
    }
    return snapshot->journal;
}
std::vector<ProgramEvent> InMemoryProgramTransitionStore::load_events_sync(std::string_view o,
                                                                      std::string_view r,
                                                                      std::uint64_t    a) const {
    detail::note_store_method(detail::StoreMethod::LoadEvents);
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).events(o, r, a);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return {};
        snapshot = found->second;
    }
    if (snapshot->history) return event_entries_after(snapshot->history, a);
    return entries_after(snapshot->events, a,
                         [](const ProgramEvent& event) { return event.sequence; });
}
std::vector<ProgramEffectOutboxEntry> InMemoryProgramTransitionStore::load_effects_sync(
    std::string_view o, std::string_view r, std::uint64_t a) const {
    detail::note_store_method(detail::StoreMethod::LoadEffects);
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).effects(o, r, a);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return {};
        snapshot = found->second;
    }
    if (snapshot->history) return effect_entries_after(snapshot->history, a);
    return entries_after(snapshot->effects, a,
                         [](const ProgramEffectOutboxEntry& effect) {
                         return effect.sequence();
                         });
}
std::vector<ProgramJavaScriptCommandJournalEntry>
InMemoryProgramTransitionStore::load_javascript_commands_sync(std::string_view o,
                                                         std::string_view r,
                                                         std::uint64_t    a) const {
    detail::note_store_method(detail::StoreMethod::LoadJavaScriptCommands);
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).javascript_commands(o, r, a);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return {};
        snapshot = found->second;
    }
    return chunk_entries_after(snapshot->commands, a,
                               [](const ProgramJavaScriptCommandJournalEntry& command) {
                                   return command.sequence();
                               });
}
std::vector<ProgramContextPublication> InMemoryProgramTransitionStore::load_context_publications_sync(
    std::string_view o, std::string_view r, std::uint64_t after_sequence) const {
    detail::note_store_method(detail::StoreMethod::LoadContextPublications);
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).context_publications(o, r, after_sequence);
        }
        const auto found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return {};
        snapshot = found->second;
    }
    return chunk_entries_after(snapshot->context_publications, after_sequence,
                               [](const ProgramContextPublication& context) {
                                   return context.epoch.sequence();
                               });
}
std::vector<ProgramChildSynthesisRecord> InMemoryProgramTransitionStore::load_child_syntheses_sync(
    std::string_view owner_scope, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildSyntheses);
    std::shared_ptr<const std::vector<ProgramChildSynthesisRecord>> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).child_syntheses(owner_scope, run_id);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{owner_scope, run_id});
        if (found == impl_->runs.end()) return {};
        snapshot = found->second->child_syntheses;
    }
    return snapshot ? *snapshot : std::vector<ProgramChildSynthesisRecord>{};
}

std::vector<HookOutboxEntry> InMemoryProgramTransitionStore::load_hook_outbox_entries_sync(
    std::string_view o, std::string_view r) const {
    detail::note_store_method(detail::StoreMethod::LoadHookOutboxEntries);
    if (impl_->v3_authoritative) {
        Impl::StoreReadLock lock(impl_->mutex);
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).hook_outbox_entries(o, r);
    }
    std::shared_ptr<const std::vector<HookOutboxEntry>> snapshot;
    {
        Impl::StoreWriteLock lock(impl_->mutex);
        const auto           found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return {};
        const auto hooks = impl_->run_hook_heads.find(ScopedKeyView{o, r});
        if (hooks == impl_->run_hook_heads.end()) return {};
        (void)hooks->second.sorted_entries();
        snapshot = hooks->second.cached_sorted;
    }
    return snapshot ? *snapshot : std::vector<HookOutboxEntry>{};
}
void InMemoryProgramTransitionStore::verify_stored_history_sync(std::string_view owner_scope,
                                                                std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::VerifyStoredHistory);
    if (!impl_->v3_authoritative || owner_scope.empty() || run_id.empty()) return;
    Impl::StoreReadLock lock(impl_->mutex);
    const auto          history = detail::memory_v3::MemoryV3Reader(*impl_->v3).histories_with_head(owner_scope, run_id);
    if (!history) return;
    if (!detail::transition::context_chain_is_intact(history->contexts)) {
        throw std::invalid_argument("Stored Program context history is not contiguous");
    }
    if (!is_valid_program_hook_history_append({}, history->hooks, history->run_record)) {
        throw std::invalid_argument("Stored Program hook outbox history is corrupt");
    }
    detail::memory_v3::verify_v3_run_shared_blobs(impl_->v3->codec(), impl_->v3->layout(), owner_scope, run_id,
                                                  &history->run_record);
}
std::optional<MigrationPlan> InMemoryProgramTransitionStore::load_migration_plan_sync(
    std::string_view o, std::string_view r) const {
    detail::note_store_method(detail::StoreMethod::LoadMigrationPlan);
    if (o.empty() || r.empty()) return std::nullopt;
    std::shared_ptr<const Impl::Stored> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).migration_plan(o, r);
        }
        const auto      found = impl_->runs.find(ScopedKeyView{o, r});
        if (found == impl_->runs.end()) return std::nullopt;
        snapshot = found->second;
    }
    return snapshot->migration_plan;
}
std::optional<ProgramRunLineage> InMemoryProgramTransitionStore::load_lineage_sync(
    std::string_view owner, std::string_view lineage_id) const {
    detail::note_store_method(detail::StoreMethod::LoadLineage);
    if (owner.empty() || lineage_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).lineage(owner, lineage_id);
    }
    const auto found = impl_->lineages.find(ScopedKeyView{owner, lineage_id});
    if (found == impl_->lineages.end()) return std::nullopt;
    return found->second->head;
}
std::optional<ProgramRunLineage> InMemoryProgramTransitionStore::load_run_lineage_sync(
    std::string_view owner, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadRunLineage);
    if (owner.empty() || run_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).run_lineage(owner, run_id);
    }
    const auto run = impl_->runs.find(ScopedKeyView{owner, run_id});
    if (run == impl_->runs.end() || !run->second->lineage_id) return std::nullopt;
    const auto lineage = impl_->lineages.find(ScopedKeyView{owner, *run->second->lineage_id});
    if (lineage == impl_->lineages.end())
        throw std::invalid_argument("Stored Program run lineage association is corrupt");
    return lineage->second->head;
}
std::optional<ProgramRunLineage> InMemoryProgramTransitionStore::load_lineage_head_sync(
    std::string_view owner, std::string_view lineage_id, std::string_view head_id) const {
    detail::note_store_method(detail::StoreMethod::LoadLineageHead);
    if (owner.empty() || lineage_id.empty() || head_id.empty()) return std::nullopt;
    std::shared_ptr<const StoredLineage> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).lineage_head(owner, lineage_id, head_id);
        }
        const auto      lineage = impl_->lineages.find(ScopedKeyView{owner, lineage_id});
        if (lineage == impl_->lineages.end()) return std::nullopt;
        snapshot = lineage->second;
    }
    return find_lineage_head(snapshot->heads, head_id);
}
std::optional<ProgramRunGeneration> InMemoryProgramTransitionStore::load_generation_sync(
    std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const {
    detail::note_store_method(detail::StoreMethod::LoadGeneration);
    if (owner.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
    std::shared_ptr<const StoredLineage> snapshot;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3).generation(owner, lineage_id, generation);
        }
        const auto      lineage = impl_->lineages.find(ScopedKeyView{owner, lineage_id});
        if (lineage == impl_->lineages.end()) return std::nullopt;
        snapshot = lineage->second;
    }
    if (!snapshot->generations) return std::nullopt;
    const auto found = snapshot->generations->find(generation);
    if (found == snapshot->generations->end()) return std::nullopt;
    return *found->second;
}
std::optional<ProgramTransitionPublication>
InMemoryProgramTransitionStore::load_generation_initial_publication_sync(
    std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const {
    detail::note_store_method(detail::StoreMethod::LoadGenerationInitialPublication);
    if (owner.empty() || lineage_id.empty() || generation == 0) return std::nullopt;
    std::shared_ptr<const std::string> bytes;
    {
        Impl::StoreReadLock lock(impl_->mutex);
        if (impl_->v3_authoritative) {
            return detail::memory_v3::MemoryV3Reader(*impl_->v3)
                .generation_initial_publication(owner, lineage_id, generation);
        }
        const auto      lineage = impl_->lineages.find(ScopedKeyView{owner, lineage_id});
        if (lineage == impl_->lineages.end() || !lineage->second->initial_publications) return std::nullopt;
        const auto found = lineage->second->initial_publications->find(generation);
        if (found == lineage->second->initial_publications->end()) return std::nullopt;
        bytes = found->second;
    }
    return ProgramTransitionPublication::parse(*bytes);
}
std::optional<GraphMigrationCapsule>
InMemoryProgramTransitionStore::load_graph_migration_capsule_sync(
    std::string_view owner, std::string_view run_id,
    std::string_view source_lineage_head_id) const {
    detail::note_store_method(detail::StoreMethod::LoadGraphMigrationCapsule);
    if (owner.empty() || run_id.empty() || source_lineage_head_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3)
            .graph_migration_capsule(owner, run_id, source_lineage_head_id);
    }
    const auto found = impl_->graph_migration_capsules.find(
        TripleKeyView{owner, run_id, source_lineage_head_id});
    return found == impl_->graph_migration_capsules.end()
        ? std::nullopt : std::optional<GraphMigrationCapsule>{found->second};
}
std::optional<ProgramExecutionLease>
InMemoryProgramTransitionStore::load_execution_lease_sync(
    std::string_view owner, std::string_view run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadExecutionLease);
    if (owner.empty() || run_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).execution_lease(owner, run_id);
    }
    const auto found = impl_->execution_leases.find(ScopedKeyView{owner, run_id});
    return found == impl_->execution_leases.end()
        ? std::nullopt : std::optional<ProgramExecutionLease>{found->second};
}
std::optional<ProgramChildRelationHead> InMemoryProgramTransitionStore::load_child_relation_head_sync(
    std::string_view owner, std::string_view parent_run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelationHead);
    if (owner.empty() || parent_run_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).child_relation_head(owner, parent_run_id);
    }
    const auto found = impl_->relations.find(ScopedKeyView{owner, parent_run_id});
    if (found == impl_->relations.end()) return std::nullopt;
    return found->second.head;
}
std::optional<ProgramChildRelation> InMemoryProgramTransitionStore::load_child_relation_sync(
    std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelation);
    if (owner.empty() || parent_run_id.empty() || child_run_id.empty()) return std::nullopt;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).child_relation(owner, parent_run_id, child_run_id);
    }
    const auto set = impl_->relations.find(ScopedKeyView{owner, parent_run_id});
    if (set == impl_->relations.end()) return std::nullopt;
    const auto row = set->second.rows.find(child_run_id);
    if (row == set->second.rows.end()) return std::nullopt;
    return row->second;
}
std::vector<ProgramChildRelation> InMemoryProgramTransitionStore::load_child_relations_sync(
    std::string_view owner, std::string_view parent_run_id, bool open_only) const {
    detail::note_store_method(detail::StoreMethod::LoadChildRelations);
    std::vector<ProgramChildRelation> rows;
    if (owner.empty() || parent_run_id.empty()) return rows;
    Impl::StoreReadLock lock(impl_->mutex);
    if (impl_->v3_authoritative) {
        return detail::memory_v3::MemoryV3Reader(*impl_->v3).child_relations(owner, parent_run_id, open_only);
    }
    const auto set = impl_->relations.find(ScopedKeyView{owner, parent_run_id});
    if (set == impl_->relations.end()) return rows;
    rows.reserve(set->second.rows.size());
    for (const auto& [id, row] : set->second.rows) {
        (void)id;
        if (!open_only || row.is_open()) rows.push_back(row);
    }
    std::sort(rows.begin(), rows.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.ordinal() < rhs.ordinal();
    });
    return rows;
}
template <class Planned>
ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::commit_relation(Reads& reads, std::string_view owner,
                                                                                  Planned&& planned) {
    if (planned.status == ProgramChildRelationStatus::Applied) {
        // The v3 transaction is staged and checked before the typed layout stages anything.
        std::optional<detail::memory_v3::Stage> v3_stage;
        if (writes_layout) {
            // The head the write was planned from, read from the typed layout the plan was made on.
            std::optional<ProgramChildRelationHead> before = reads.relation_head(
                planned.head->data().parent_run_id, detail::transition::TransitionReads::Lock::None);
            const detail::memory_v3::RelationWrite write{owner, *planned.row, *planned.head, std::move(before),
                                                         planned.parent_read};
            v3_stage.emplace(stage_v3(LayoutWrite::Relation, [&](detail::memory_v3::Stage& stage) {
                return v3->codec().plan_relation(stage, v3->layout(), write);
            }));
        }
        auto stage = stage_relations(owner, planned.row, planned.head, std::nullopt);
        inject(ProgramTransitionFaultPoint::BeforeCommit);
        // Both layouts are staged: the v3 commit moves nothing unless it succeeds, and the typed commit cannot throw.
        if (v3_stage) commit_v3(*v3_stage);
        commit_relations(stage);
    }
    return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                       std::move(planned.head)};
}

template <class Planned>
ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::commit_relation_v3(
    detail::transition::TransitionReads& reads, std::string_view owner, Planned&& planned) {
    if (planned.status == ProgramChildRelationStatus::Applied) {
        std::optional<ProgramChildRelationHead> before = reads.relation_head(
            planned.head->data().parent_run_id, detail::transition::TransitionReads::Lock::None);
        const detail::memory_v3::RelationWrite write{owner, *planned.row, *planned.head, std::move(before),
                                                     planned.parent_read};
        detail::memory_v3::StageVerdict verdict;
        auto v3_stage = stage_v3_authoritative(
            LayoutWrite::Relation,
            [&](detail::memory_v3::Stage& stage) { return v3->codec().plan_relation(stage, v3->layout(), write); },
            verdict);
        if (!verdict.ok()) {
            if (verdict.kind == detail::memory_v3::VerdictKind::RefMismatch ||
                verdict.kind == detail::memory_v3::VerdictKind::SegmentKeyTaken ||
                verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
                return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                                   ProgramChildRelationRefusal::RowConflict, std::nullopt,
                                                   std::nullopt};
            }
            throw detail::ShadowDisagreement(detail::ShadowFailure::StageVerdict,
                                             "the v3 layout refused the stage: " + verdict.detail)
                .with_verdict(verdict.kind);
        }
        inject(ProgramTransitionFaultPoint::BeforeCommit);
        commit_v3(v3_stage);
    }
    return ProgramChildRelationOutcome{planned.status, planned.refusal, std::move(planned.row),
                                       std::move(planned.head)};
}

ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::relation_insert(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    const ProgramChildRecord& child) {
    if (v3_authoritative) return relation_insert_v3(owner, parent_run_id, expected_parent_fence, child);
    StoreWriteLock lock(mutex);
    Reads          reads(*this, owner);
    auto           planned = detail::transition::plan_relation_insert(
        reads, owner, parent_run_id, expected_parent_fence, child, false);
    return commit_relation(reads, owner, planned);
}

ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::relation_update(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, const ProgramChildRecord& next) {
    if (v3_authoritative) {
        return relation_update_v3(owner, parent_run_id, expected_parent_fence, expected_row_version, next);
    }
    StoreWriteLock lock(mutex);
    Reads          reads(*this, owner);
    auto           planned = detail::transition::plan_relation_update(
        reads, owner, parent_run_id, expected_parent_fence, expected_row_version, next, nullptr);
    return commit_relation(reads, owner, planned);
}

ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::relation_insert_v3(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    const ProgramChildRecord& child) {
    StoreWriteLock                   lock(mutex);
    detail::memory_v3::MemoryV3Reads reads(*v3, owner);
    auto                             planned = detail::transition::plan_relation_insert(
        reads, owner, parent_run_id, expected_parent_fence, child, false);
    return commit_relation_v3(reads, owner, planned);
}

ProgramChildRelationOutcome InMemoryProgramTransitionStore::Impl::relation_update_v3(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, const ProgramChildRecord& next) {
    StoreWriteLock                   lock(mutex);
    detail::memory_v3::MemoryV3Reads reads(*v3, owner);
    auto                             planned = detail::transition::plan_relation_update(
        reads, owner, parent_run_id, expected_parent_fence, expected_row_version, next, nullptr);
    return commit_relation_v3(reads, owner, planned);
}

ProgramChildRelationOutcome InMemoryProgramTransitionStore::insert_child_relation_sync(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    ProgramChildRecord child) {
    detail::note_store_method(detail::StoreMethod::InsertChildRelation);
    const auto gate = impl_->hold_gate();
    const bool      observed = static_cast<bool>(impl_->observer);
    detail::ShadowWrite write;
    if (observed)
        write = describe_relation(detail::ShadowWrite::Kind::RelationInsert, owner, parent_run_id, child);
    return impl_->run_observed(
        *this, write, observed,
        [&] {
            if (owner.empty() || parent_run_id.empty())
                return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                                   ProgramChildRelationRefusal::Invalid, std::nullopt,
                                                   std::nullopt};
            return impl_->relation_insert(owner, parent_run_id, expected_parent_fence, child);
        },
        [](detail::ShadowWrite& w, const ProgramChildRelationOutcome& outcome) { w.relation_status = outcome.status; });
}
ProgramChildRelationOutcome InMemoryProgramTransitionStore::update_child_relation_sync(
    std::string_view owner, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, ProgramChildRecord next) {
    detail::note_store_method(detail::StoreMethod::UpdateChildRelation);
    const auto gate = impl_->hold_gate();
    const bool      observed = static_cast<bool>(impl_->observer);
    detail::ShadowWrite write;
    if (observed)
        write = describe_relation(detail::ShadowWrite::Kind::RelationUpdate, owner, parent_run_id, next);
    return impl_->run_observed(
        *this, write, observed,
        [&] {
            if (owner.empty() || parent_run_id.empty())
                return ProgramChildRelationOutcome{ProgramChildRelationStatus::Refused,
                                                   ProgramChildRelationRefusal::Invalid, std::nullopt,
                                                   std::nullopt};
            return impl_->relation_update(owner, parent_run_id, expected_parent_fence, expected_row_version, next);
        },
        [](detail::ShadowWrite& w, const ProgramChildRelationOutcome& outcome) { w.relation_status = outcome.status; });
}
ProgramTransitionPublishResult InMemoryProgramTransitionStore::compare_publish_sync(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication) {
    detail::note_store_method(detail::StoreMethod::ComparePublish);
    return compare_publish_impl(owner, expected, expected_fence, std::move(publication), nullptr,
                                nullptr, nullptr, nullptr);
}
ProgramTransitionPublishResult
InMemoryProgramTransitionStore::compare_publish_execution_sync(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    std::optional<ProgramExecutionLease> expected_lease,
    std::optional<ProgramExecutionLease> next_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishExecution);
    return compare_publish_impl(owner, expected, expected_fence, std::move(publication), nullptr,
                                nullptr, expected_lease ? &*expected_lease : nullptr,
                                next_lease ? &*next_lease : nullptr);
}
ProgramTransitionPublishResult
InMemoryProgramTransitionStore::compare_publish_graph_safe_point_sync(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence& evidence,
    const GraphMigrationCapsule& capsule,
    const ProgramExecutionLease& execution_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishGraphSafePoint);
    return compare_publish_impl(owner, expected, expected_fence, std::move(publication), &evidence,
                                &capsule, &execution_lease, nullptr);
}
ProgramTransitionPublishResult
InMemoryProgramTransitionStore::compare_publish_takeover_sync(
    std::string_view owner,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeover);
    return compare_publish_takeover_impl(owner, run_id, expected_journal_head, expected_fence,
                                         nullptr);
}
ProgramTransitionPublishResult
InMemoryProgramTransitionStore::compare_publish_takeover_execution_sync(
    std::string_view owner,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    ProgramExecutionLease expected_lease) {
    detail::note_store_method(detail::StoreMethod::ComparePublishTakeoverExecution);
    return compare_publish_takeover_impl(owner, run_id, expected_journal_head, expected_fence,
                                         &expected_lease);
}
ProgramTransitionGcResult InMemoryProgramTransitionStore::collect_garbage_sync(
    std::string_view owner_scope, const ProgramTransitionGcOptions& options) {
    Impl::StoreWriteLock lock(impl_->mutex);
    if (!impl_->v3_authoritative) {
        ProgramTransitionGcResult blocked;
        blocked.status = ProgramTransitionGcStatus::BlockedByLegacyWriter;
        blocked.detail = "GC blocked by live v2 writer mode on store";
        return blocked;
    }
    const auto owner = impl_->v3->layout().find_owner(owner_scope);
    if (!owner) {
        return ProgramTransitionGcResult{};
    }
    auto res = detail::memory_v3::collect_v3_memory_garbage(
        impl_->v3->codec(), impl_->v3->layout(), *owner, options);
    if (res.status == ProgramTransitionGcStatus::Collected || res.deleted_run_segments > 0 ||
        res.deleted_lineage_segments > 0 || res.deleted_relation_segments > 0) {
        impl_->own_heads.clear();
        impl_->v3->codec().drop_kept_scopes();
    }
    return res;
}
ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::takeover(
    std::string_view owner,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    const ProgramExecutionLease* expected_lease,
    detail::ShadowWrite* shadow) {
    if (v3_authoritative) {
        return takeover_v3(owner, run_id, expected_journal_head, expected_fence, expected_lease);
    }
    if (!detail::transition::valid_takeover_request(owner, run_id, expected_journal_head,
                                                    expected_fence))
        return ProgramTransitionPublishResult::Conflict;
    StoreWriteLock lock(mutex);
    const auto it = runs.find(ScopedKeyView{owner, run_id});
    if (it == runs.end()) return ProgramTransitionPublishResult::Conflict;
    const auto& stored = *it->second;
    // A takeover that names a fence below the stored one was itself superseded; the fence is compared before the lease
    // and the head.
    if (detail::transition::writer_fence_is_below_stored(expected_fence, stored.run.continuation().fence))
        return ProgramTransitionPublishResult::Stale;
    const auto current_lease = execution_leases.find(ScopedKeyView{owner, run_id});
    if (!detail::transition::takeover_lease_binds(
            owner, stored.run,
            current_lease == execution_leases.end() ? nullptr : &current_lease->second,
            expected_lease))
        return ProgramTransitionPublishResult::Conflict;
    std::optional<ProgramRunLineage> current_lineage_head;
    auto lineage_it = lineages.end();
    if (stored.lineage_id) {
        lineage_it = lineages.find(ScopedKeyView{owner, *stored.lineage_id});
        if (lineage_it == lineages.end()) return ProgramTransitionPublishResult::Conflict;
        current_lineage_head = lineage_it->second->head;
    }
    auto takeover = detail::transition::prepare_takeover(
        owner, run_id, expected_journal_head, expected_fence, stored.run, stored.journal,
        current_lineage_head);
    if (!takeover) return ProgramTransitionPublishResult::Conflict;
    if (shadow && takeover->run_lineage) note_lineage(*shadow, *takeover->run_lineage);
    if (shadow && current_lineage_head) note_lineage(*shadow, *current_lineage_head);

    // The v3 transaction is staged and checked before the typed layout stages anything.
    std::optional<detail::memory_v3::Stage> v3_stage;
    if (writes_layout) {
        const detail::memory_v3::TakeoverWrite write{owner, expected_journal_head, expected_fence, *takeover,
                                                     expected_lease};
        v3_stage.emplace(stage_v3(LayoutWrite::Takeover, [&](detail::memory_v3::Stage& stage) {
            return v3->codec().plan_takeover(stage, v3->layout(), write);
        }));
    }

    std::shared_ptr<const StoredLineage> staged_lineage;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    detail::LineageCopyCounts lineage_copy_delta;
#endif
    if (takeover->run_lineage) {
        std::size_t copied_head_handles = 0;
        staged_lineage = stage_lineage_head_update(lineage_it->second, *takeover->run_lineage,
                                                   history_chunk_entries, &copied_head_handles);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        lineage_copy_delta.copied_head_handles += copied_head_handles;
#endif
    }
    auto candidate = std::make_shared<const Impl::Stored>(Impl::Stored{
        std::move(takeover->run_record), std::move(takeover->journal_record), stored.events,
        stored.effects, stored.commands, stored.context_publications,
        stored.child_syntheses, stored.history,
        stored.migration_plan, stored.lineage_id, {}});
    inject(ProgramTransitionFaultPoint::BeforeCommit);
    // Both layouts are staged: the v3 commit moves nothing unless it succeeds, and what follows cannot throw.
    if (v3_stage) commit_v3(*v3_stage);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    lineage_copy_counts.copied_heads += lineage_copy_delta.copied_heads;
    lineage_copy_counts.copied_head_handles += lineage_copy_delta.copied_head_handles;
    lineage_copy_counts.copied_generations += lineage_copy_delta.copied_generations;
    lineage_copy_counts.copied_generation_handles += lineage_copy_delta.copied_generation_handles;
    lineage_copy_counts.copied_initial_publications += lineage_copy_delta.copied_initial_publications;
    lineage_copy_counts.copied_initial_publication_handles += lineage_copy_delta.copied_initial_publication_handles;
#endif
    it->second = std::move(candidate);
    if (staged_lineage) lineage_it->second = std::move(staged_lineage);
    // The lease the takeover was given ends with it: the new owner holds no lease.
    if (expected_lease) execution_leases.erase(current_lease);
    return ProgramTransitionPublishResult::Published;
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::takeover_v3(
    std::string_view owner,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    const ProgramExecutionLease* expected_lease) {
    if (!detail::transition::valid_takeover_request(owner, run_id, expected_journal_head,
                                                    expected_fence))
        return ProgramTransitionPublishResult::Conflict;
    StoreWriteLock                    lock(mutex);
    HintRollbackGuard                 hint_guard{own_heads, owner, run_id};
    detail::memory_v3::MemoryV3Reader reader(*v3);
    if (reader.writer_is_stale(owner, run_id, expected_fence)) return ProgramTransitionPublishResult::Stale;
    const auto current = reader.current_run(owner, run_id, expected_journal_head, false);
    if (!current) return ProgramTransitionPublishResult::Conflict;
    if (!detail::transition::takeover_lease_binds(
            owner, current->run_record, current->lease ? &*current->lease : nullptr, expected_lease))
        return ProgramTransitionPublishResult::Conflict;
    detail::memory_v3::MemoryV3Reads base_reads(*v3, owner);
    std::optional<ProgramRunLineage> current_lineage_head;
    if (const auto lin_id = base_reads.run_lineage_id(run_id)) {
        current_lineage_head =
            base_reads.lineage_head(*lin_id, detail::transition::TransitionReads::Lock::None);
        if (!current_lineage_head) return ProgramTransitionPublishResult::Conflict;
    }
    auto takeover_pub = detail::transition::prepare_takeover(
        owner, run_id, expected_journal_head, expected_fence, current->run_record, current->journal_record,
        current_lineage_head);
    if (!takeover_pub) return ProgramTransitionPublishResult::Conflict;
    const detail::memory_v3::TakeoverWrite write{owner, expected_journal_head, expected_fence, *takeover_pub,
                                                 expected_lease};
    detail::memory_v3::StageVerdict verdict;
    auto stage = stage_v3_authoritative(
        LayoutWrite::Takeover,
        [&](detail::memory_v3::Stage& s) { return v3->codec().plan_takeover(s, v3->layout(), write); },
        verdict);
    if (!verdict.ok()) {
        if (verdict.kind == detail::memory_v3::VerdictKind::TargetCollected) {
            return ProgramTransitionPublishResult::Collected;
        }
        if (verdict.kind == detail::memory_v3::VerdictKind::RefMismatch ||
            verdict.kind == detail::memory_v3::VerdictKind::SegmentKeyTaken ||
            verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
            return ProgramTransitionPublishResult::Conflict;
        }
        throw detail::ShadowDisagreement(detail::ShadowFailure::StageVerdict,
                                         "the v3 layout refused the stage: " + verdict.detail)
            .with_verdict(verdict.kind);
    }
    inject(ProgramTransitionFaultPoint::BeforeCommit);
    commit_v3(stage);
    own_heads.erase(owner, run_id);
    if (takeover_pub->run_lineage) own_heads.forget_lineage(owner, takeover_pub->run_lineage->lineage_id());
    hint_guard.committed();
    return ProgramTransitionPublishResult::Published;
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::publish(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule,
    const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease,
    detail::ShadowWrite* shadow) {
    if (v3_authoritative) {
        return publish_v3(owner, expected, expected_fence, std::move(publication), safe_point_evidence,
                          safe_point_capsule, expected_lease, next_lease);
    }
    auto vouched_publication = detail::transition::prepare_vouched_transition(
        owner, expected, expected_fence, publication, safe_point_evidence, safe_point_capsule, expected_lease,
        next_lease);
    if (!vouched_publication) return ProgramTransitionPublishResult::Conflict;
    const std::string_view publication_bytes = vouched_publication->text();

    const ScopedKeyView storage_view{owner, publication.run_record.run_id()};
    StoreWriteLock      lock(mutex);
    auto                current             = runs.find(storage_view);
    auto                current_lease       = execution_leases.find(storage_view);
    auto                effect_set_position = effect_ids.find(storage_view);

    std::optional<detail::transition::CurrentHead> head;
    if (current != runs.end()) {
        const auto& stored = *current->second;
        head.emplace(detail::transition::CurrentHead{stored.run, stored.journal,
                                                     stored.migration_plan, stored.bytes});
    }
    // A writer whose fence is below the stored fence was superseded by a takeover. The fence is compared before the
    // validator reads the stored bytes, so an exact retry of a publication made before the takeover is Stale too. The
    // answer writes nothing and does not consume an armed fault. A higher fence and an equal fence with a moved head
    // stay Conflicts, decided by the validator.
    if (head && detail::transition::writer_fence_is_below_stored(expected_fence, head->run_record.continuation().fence))
        return ProgramTransitionPublishResult::Stale;
    Reads                              reads(*this, owner);
    detail::transition::TransitionPlan plan;
    const detail::transition::TransitionRequest request{
        owner, expected, expected_fence, publication, publication_bytes, safe_point_evidence,
        safe_point_capsule, expected_lease, next_lease, true, &*vouched_publication};
    switch (detail::transition::validate_transition(
        request, head ? &*head : nullptr,
        current_lease == execution_leases.end() ? nullptr : &current_lease->second, reads, plan)) {
    case detail::transition::TransitionVerdict::Conflict:
        return ProgramTransitionPublishResult::Conflict;
    case detail::transition::TransitionVerdict::AlreadyPresent:
        return ProgramTransitionPublishResult::AlreadyPresent;
    case detail::transition::TransitionVerdict::Proceed:
        break;
    }
    if (shadow) {
        if (plan.relation_head) note_run(*shadow, plan.relation_head->data().parent_run_id);
        if (plan.relation_row) shadow->children.push_back(std::string(plan.relation_row->child_run_id()));
        if (plan.closed_relation_head) note_run(*shadow, plan.closed_relation_head->data().parent_run_id);
    }

    // The v3 transaction is staged and checked before the typed layout stages anything: the typed staging below moves
    // the publication's records out. The relation heads it was planned from are the typed layout's.
    std::optional<detail::memory_v3::Stage> v3_stage;
    if (writes_layout) v3_stage.emplace([&] {
        std::optional<ProgramChildRelationHead> parent_before;
        std::optional<ProgramChildRelationHead> own_before;
        if (plan.relation_head) {
            parent_before = reads.relation_head(plan.relation_head->data().parent_run_id,
                                                detail::transition::TransitionReads::Lock::None);
        }
        if (plan.closed_relation_head) {
            own_before = reads.relation_head(plan.closed_relation_head->data().parent_run_id,
                                             detail::transition::TransitionReads::Lock::None);
        }
        const detail::memory_v3::PublicationWrite write{request, plan, std::move(parent_before), std::move(own_before)};
        return stage_v3(LayoutWrite::Publication, [&](detail::memory_v3::Stage& stage) {
            return v3->codec().plan_publication(stage, v3->layout(), write);
        });
    }());

    // The checks passed, so every lineage the publication names is stored (or is created by it).
    auto current_lineage = publication.run_lineage
                               ? lineages.find(ScopedKeyView{owner, publication.run_lineage->lineage_id()})
                               : lineages.end();
    auto                                 fork_source_position = lineages.end();
    std::shared_ptr<const StoredLineage> fork_source_current;
    if (publication.fork_source_lineage) {
        fork_source_position = lineages.find(ScopedKeyView{owner, publication.fork_source_lineage->lineage_id()});
        fork_source_current  = fork_source_position->second;
    }
    auto                                 replay_source_position = lineages.end();
    std::shared_ptr<const StoredLineage> replay_source_current;
    if (publication.recorded_replay_source) {
        replay_source_position =
            lineages.find(ScopedKeyView{owner, publication.recorded_replay_source_lineage->lineage_id()});
        replay_source_current = replay_source_position->second;
    }

    std::shared_ptr<const std::vector<ProgramChildSynthesisRecord>> next_syntheses;
    if (current != runs.end()) {
        next_syntheses = current->second->child_syntheses;
    }
    if (!publication.child_synthesis_records.empty()) {
        std::vector<ProgramChildSynthesisRecord> updated =
            next_syntheses ? *next_syntheses : std::vector<ProgramChildSynthesisRecord>{};
        for (const auto& entry : publication.child_synthesis_records) {
            auto found = std::find_if(updated.begin(), updated.end(), [&](const auto& old) {
                return old.data().proposal.id() == entry.data().proposal.id();
            });
            if (found == updated.end())
                updated.push_back(entry);
            else
                *found = entry;
        }
        next_syntheses = std::make_shared<const std::vector<ProgramChildSynthesisRecord>>(std::move(updated));
    }

    auto staged_run = std::move(publication.run_record);
    inject(ProgramTransitionFaultPoint::AfterRunSnapshot);
    auto staged_journal = std::move(publication.journal_record);
    inject(ProgramTransitionFaultPoint::AfterJournalSnapshot);

    auto appended_events = std::move(publication.events);
    inject(ProgramTransitionFaultPoint::AfterEventSnapshot);
    auto appended_effects = std::move(publication.effects);
    inject(ProgramTransitionFaultPoint::AfterEffectSnapshot);
    auto appended_commands = std::move(publication.commands);
    auto appended_context = std::move(publication.context_publication);
    auto appended_hooks = std::move(publication.hook_outbox_entries);
    inject(ProgramTransitionFaultPoint::AfterContextSnapshot);
    inject(ProgramTransitionFaultPoint::AfterHookSnapshot);

    std::shared_ptr<const StoredLineage> staged_lineage;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    detail::LineageCopyCounts lineage_copy_delta;
#endif
    if (publication.run_lineage) {
        const auto existing_lineage =
            current_lineage != lineages.end() ? current_lineage->second : std::shared_ptr<const StoredLineage>{};
        std::size_t copied_head_handles = 0;
        if (publication.run_generation) {
            LineageGenerationMap generations =
                existing_lineage && existing_lineage->generations
                    ? *existing_lineage->generations
                    : LineageGenerationMap{};
            LineageInitialPublicationMap initial_publications =
                existing_lineage && existing_lineage->initial_publications
                    ? *existing_lineage->initial_publications
                    : LineageInitialPublicationMap{};
#if defined(NEOGRAPH_PROGRAM_TESTING)
            lineage_copy_delta.copied_generation_handles += generations.size();
            lineage_copy_delta.copied_initial_publication_handles += initial_publications.size();
#endif
            generations.emplace(
                publication.run_generation->generation(),
                std::make_shared<const ProgramRunGeneration>(*publication.run_generation));
            initial_publications.emplace(
                publication.run_generation->generation(),
                std::make_shared<const std::string>(publication_bytes));
            auto head_ptr = std::make_shared<const ProgramRunLineage>(*publication.run_lineage);
            auto heads    = append_lineage_head(existing_lineage ? existing_lineage->heads : nullptr,
                                                std::move(head_ptr), history_chunk_entries, &copied_head_handles);
            staged_lineage = std::make_shared<const StoredLineage>(StoredLineage{
                *publication.run_lineage,
                std::make_shared<const LineageGenerationMap>(std::move(generations)),
                std::make_shared<const LineageInitialPublicationMap>(std::move(initial_publications)),
                std::move(heads),
            });
        } else {
            staged_lineage = stage_lineage_head_update(existing_lineage, *publication.run_lineage,
                                                       history_chunk_entries, &copied_head_handles);
        }
#if defined(NEOGRAPH_PROGRAM_TESTING)
        lineage_copy_delta.copied_head_handles += copied_head_handles;
#endif
    }
    std::shared_ptr<const StoredLineage> staged_fork_source;
    if (publication.fork_source_lineage) {
        std::size_t copied_head_handles = 0;
        staged_fork_source = stage_lineage_head_update(
            fork_source_current, *publication.fork_source_lineage, history_chunk_entries, &copied_head_handles);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        lineage_copy_delta.copied_head_handles += copied_head_handles;
#endif
    }
    std::shared_ptr<const StoredLineage> staged_replay_source;
    if (publication.recorded_replay_source_lineage) {
        std::size_t copied_head_handles = 0;
        staged_replay_source = stage_lineage_head_update(
            replay_source_current, *publication.recorded_replay_source_lineage,
            history_chunk_entries, &copied_head_handles);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        lineage_copy_delta.copied_head_handles += copied_head_handles;
#endif
    }
    inject(ProgramTransitionFaultPoint::AfterLineageSnapshot);
    auto relation_stage = stage_relations(owner, plan.relation_row, plan.relation_head,
                                          plan.closed_relation_head);
    inject(ProgramTransitionFaultPoint::AfterRelationSnapshot);

    EffectIdSet          staged_effect_ids;
    decltype(effect_ids) inserted_effect_sets;
    if (!appended_effects.empty()) {
        for (const auto& effect : appended_effects) {
            staged_effect_ids.emplace(effect.effect().effect_id());
        }
        if (effect_set_position == effect_ids.end()) {
            inserted_effect_sets.emplace(ScopedKey{std::string(owner), std::string(staged_run.run_id())},
                                         std::move(staged_effect_ids));
        }
    }

    std::vector<ProgramEvent>                             events;
    std::vector<ProgramEffectOutboxEntry>                 effects;
    HistoryChunkPtr<ProgramJavaScriptCommandJournalEntry> commands;
    HistoryChunkPtr<ProgramContextPublication>            context_publications;
    ProgramTransitionHistoryPtr                           history;
    if (current == runs.end()) {
        events   = std::move(appended_events);
        effects  = std::move(appended_effects);
        commands = append_history_chunk(std::move(commands), std::move(appended_commands), history_chunk_entries);
        if (appended_context) {
            context_publications = append_history_chunk_one(
                std::move(context_publications), std::move(*appended_context), history_chunk_entries);
        }
    } else {
        const auto& old = *current->second;
        if (old.history) {
            history = append_history(old.history, std::move(appended_events), std::move(appended_effects),
                                     history_chunk_entries);
        } else if (appended_events.empty() && appended_effects.empty()) {
            events  = old.events;
            effects = old.effects;
        } else {
            history = begin_history(old.events, old.effects, std::move(appended_events),
                                    std::move(appended_effects));
        }
        commands = append_history_chunk(old.commands, std::move(appended_commands), history_chunk_entries);
        context_publications = appended_context
                                   ? append_history_chunk_one(old.context_publications,
                                                              std::move(*appended_context),
                                                              history_chunk_entries)
                                   : old.context_publications;
    }

    auto migration_plan = current == runs.end()
                              ? std::move(publication.migration_plan)
                              : current->second->migration_plan;
    auto candidate      = std::make_shared<const Impl::Stored>(Impl::Stored{
        std::move(staged_run), std::move(staged_journal), std::move(events), std::move(effects),
        std::move(commands), std::move(context_publications),
        std::move(next_syntheses), std::move(history), std::move(migration_plan),
        publication.run_lineage ? std::optional<std::string>(publication.run_lineage->lineage_id())
                                     : std::nullopt,
        std::string(publication_bytes)});

    // Allocate only absent index nodes. Existing nodes already own their storage; their immutable handles can be swapped
    // without allocating. A new run's node is allocated here too, so that nothing below allocates.
    const std::string_view staged_run_id = candidate->run.run_id();
    decltype(run_hook_heads) inserted_hook_sets;
    auto hook_set_position = run_hook_heads.end();
    using HookMap = decltype(RunHookHeads::by_invocation);
    HookMap inserted_hooks;
    std::vector<std::pair<HookMap::iterator, std::shared_ptr<const HookOutboxEntry>>> hook_replacements;
    if (!appended_hooks.empty()) {
        hook_set_position = run_hook_heads.find(ScopedKeyView{owner, staged_run_id});
        if (hook_set_position == run_hook_heads.end()) {
            RunHookHeads staged_heads;
            for (auto& entry : appended_hooks) {
                std::string inv_id = entry.data().invocation.id();
                auto        ptr    = std::make_shared<const HookOutboxEntry>(std::move(entry));
                staged_heads.by_invocation.insert_or_assign(std::move(inv_id), std::move(ptr));
            }
            inserted_hook_sets.emplace(ScopedKey{std::string(owner), std::string(staged_run_id)},
                                       std::move(staged_heads));
        } else {
            hook_replacements.reserve(appended_hooks.size());
            for (auto& entry : appended_hooks) {
                std::string inv_id = entry.data().invocation.id();
                auto        ptr    = std::make_shared<const HookOutboxEntry>(std::move(entry));
                if (const auto pos = hook_set_position->second.by_invocation.find(inv_id);
                    pos != hook_set_position->second.by_invocation.end()) {
                    hook_replacements.emplace_back(pos, std::move(ptr));
                } else {
                    inserted_hooks.insert_or_assign(std::move(inv_id), std::move(ptr));
                }
            }
        }
    }
    decltype(runs) inserted_runs;
    if (current == runs.end()) {
        inserted_runs.emplace(ScopedKey{std::string(owner), std::string(staged_run_id)},
                              std::move(candidate));
    }
    decltype(lineages) inserted_lineages;
    if (staged_lineage && current_lineage == lineages.end()) {
        inserted_lineages.emplace(
            ScopedKey{std::string(owner), std::string(publication.run_lineage->lineage_id())},
            std::move(staged_lineage));
    }

    decltype(graph_migration_capsules) inserted_capsules;
    auto capsule_position = graph_migration_capsules.end();
    std::optional<GraphMigrationCapsule> staged_capsule;
    if (safe_point_capsule) {
        staged_capsule = *safe_point_capsule;
        capsule_position = graph_migration_capsules.find(TripleKeyView{
            owner, safe_point_capsule->source_run_id(), safe_point_capsule->source_lineage_head_id()});
        if (capsule_position == graph_migration_capsules.end()) {
            inserted_capsules.emplace(
                TripleKey{std::string(owner), safe_point_capsule->source_run_id(),
                          safe_point_capsule->source_lineage_head_id()},
                std::move(*staged_capsule));
        }
    }
    decltype(execution_leases) inserted_leases;
    std::optional<ProgramExecutionLease> staged_lease;
    if (next_lease) {
        staged_lease = *next_lease;
        if (current_lease == execution_leases.end()) {
            inserted_leases.emplace(ScopedKey{std::string(owner), std::string(staged_run_id)},
                                    std::move(*staged_lease));
        }
    }

    static_assert(noexcept(candidate.swap(candidate)) &&
                  noexcept(staged_lineage.swap(staged_lineage)));
    static_assert(std::is_nothrow_swappable_v<GraphMigrationCapsule> &&
                  std::is_nothrow_swappable_v<ProgramExecutionLease>);
    const auto commit_new_nodes = []<class Map>(Map& heads, Map& insertions) noexcept {
        static_assert(std::allocator_traits<typename Map::allocator_type>::is_always_equal::value);
        static_assert(std::is_nothrow_invocable_v<typename Map::key_compare,
                                                const typename Map::key_type&,
                                                const typename Map::key_type&>);
        heads.merge(insertions);
    };

    inject(ProgramTransitionFaultPoint::BeforeCommit);
    // Every potentially throwing operation of both layouts is complete. The v3 commit moves nothing unless it succeeds;
    // after it, nothing below throws. The existing mutex keeps the multi-index commit indivisible to readers and
    // competing writers; node transfer allocates nothing and immutable-handle swaps cannot throw. Retain replaced
    // handles until all indexes agree, as the old map swaps did.
    if (v3_stage) commit_v3(*v3_stage);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    lineage_copy_counts.copied_heads += lineage_copy_delta.copied_heads;
    lineage_copy_counts.copied_head_handles += lineage_copy_delta.copied_head_handles;
    lineage_copy_counts.copied_generations += lineage_copy_delta.copied_generations;
    lineage_copy_counts.copied_generation_handles += lineage_copy_delta.copied_generation_handles;
    lineage_copy_counts.copied_initial_publications += lineage_copy_delta.copied_initial_publications;
    lineage_copy_counts.copied_initial_publication_handles += lineage_copy_delta.copied_initial_publication_handles;
#endif
    if (current != runs.end()) current->second.swap(candidate);
    commit_new_nodes(runs, inserted_runs);
    if (!hook_replacements.empty() || !inserted_hooks.empty()) {
        hook_set_position->second.cached_sorted.reset();
        for (auto& [pos, val] : hook_replacements) pos->second.swap(val);
        commit_new_nodes(hook_set_position->second.by_invocation, inserted_hooks);
    }
    commit_new_nodes(run_hook_heads, inserted_hook_sets);
    if (effect_set_position != effect_ids.end()) commit_new_nodes(effect_set_position->second, staged_effect_ids);
    commit_new_nodes(effect_ids, inserted_effect_sets);
    if (staged_lineage) current_lineage->second.swap(staged_lineage);
    commit_new_nodes(lineages, inserted_lineages);
    if (staged_fork_source) fork_source_position->second.swap(staged_fork_source);
    if (staged_replay_source) replay_source_position->second.swap(staged_replay_source);
    if (capsule_position != graph_migration_capsules.end())
        std::swap(capsule_position->second, *staged_capsule);
    commit_new_nodes(graph_migration_capsules, inserted_capsules);
    if (next_lease && current_lease != execution_leases.end())
        std::swap(current_lease->second, *staged_lease);
    commit_new_nodes(execution_leases, inserted_leases);
    if (expected_lease && !next_lease) {
        const auto retired_lease = execution_leases.extract(current_lease);
    }
    commit_relations(relation_stage);
    return ProgramTransitionPublishResult::Published;
}

InMemoryProgramTransitionStore::Impl::PlannedPublicationAttempt
InMemoryProgramTransitionStore::Impl::plan_v3_publication_attempt(
    std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
    const ProgramTransitionPublication& publication, std::string_view publication_bytes,
    const detail::record_v3::VouchedText& vouched_publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule, const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease, bool check_stage_now) {
    PlannedPublicationAttempt attempt;
    const std::string&        run_id         = publication.run_record.run_id();
    auto                      previous_entry = own_heads.get_with_vouched(owner, run_id);
    if (previous_entry) {
        attempt.previous_hint    = previous_entry->hint;
        attempt.previous_vouched = previous_entry->vouched;
    }
    detail::memory_v3::MemoryV3Reader reader(*v3);
    if (reader.writer_is_stale(owner, run_id, expected_fence)) {
        attempt.early_result = ProgramTransitionPublishResult::Stale;
        return attempt;
    }
    const auto current = reader.current_run(owner, run_id, publication.journal_record.id,
                                            publication.migration_plan.has_value());
    attempt.had_current = current.has_value();
    std::optional<detail::transition::CurrentHead> head;
    if (current) head.emplace(current->head());
    const ProgramExecutionLease* current_lease = (current && current->lease) ? &*current->lease : nullptr;
    const bool                   stored_history_vouched =
        current && previous_entry && previous_entry->hint.journal_record.id == current->journal_record.id;
    detail::memory_v3::MemoryV3Reads base_reads(*v3, owner);
    VouchedMemoryV3Reads             reads(
        base_reads, (stored_history_vouched && previous_entry) ? previous_entry->vouched.get() : nullptr, run_id,
        (stored_history_vouched && previous_entry && previous_entry->hint.latest_command_known)
            ? &previous_entry->hint.latest_command
            : nullptr);
    const detail::transition::TransitionRequest request{
        owner, expected, expected_fence, publication, publication_bytes, safe_point_evidence, safe_point_capsule,
        expected_lease, next_lease, stored_history_vouched, &vouched_publication};
    detail::transition::TransitionPlan plan;
    switch (detail::transition::validate_transition(request, head ? &*head : nullptr, current_lease, reads, plan)) {
    case detail::transition::TransitionVerdict::Conflict:
        attempt.early_result = ProgramTransitionPublishResult::Conflict;
        return attempt;
    case detail::transition::TransitionVerdict::AlreadyPresent:
        attempt.early_result = ProgramTransitionPublishResult::AlreadyPresent;
        return attempt;
    case detail::transition::TransitionVerdict::Proceed:
        break;
    }
    std::optional<ProgramChildRelationHead> parent_before;
    std::optional<ProgramChildRelationHead> own_before;
    if (plan.relation_head) {
        parent_before = reads.relation_head(plan.relation_head->data().parent_run_id,
                                            detail::transition::TransitionReads::Lock::None);
    }
    if (plan.closed_relation_head) {
        own_before = reads.relation_head(plan.closed_relation_head->data().parent_run_id,
                                         detail::transition::TransitionReads::Lock::None);
    }
    const detail::memory_v3::PublicationWrite write{request, plan, std::move(parent_before), std::move(own_before)};
    if (check_stage_now) {
        attempt.stage.emplace(stage_v3_authoritative(
            LayoutWrite::Publication,
            [&](detail::memory_v3::Stage& s) { return v3->codec().plan_publication(s, v3->layout(), write); },
            attempt.verdict));
    } else {
        detail::memory_v3::Stage     stage = v3->layout().begin_stage();
        detail::memory_v3::WritePlan v3_plan = v3->codec().plan_publication(stage, v3->layout(), write);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        note_plan(LayoutWrite::Publication, v3_plan);
#endif
        detail::memory_v3::MemoryV3Codec::apply_write_plan(stage, v3_plan);
        attempt.stage.emplace(std::move(stage));
    }
    return attempt;
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::commit_planned_v3_publication(
    std::string_view owner, std::string_view expected, const ProgramTransitionPublication& publication,
    PlannedPublicationAttempt& attempt, bool allow_before_commit_fault) {
    const std::string& run_id = publication.run_record.run_id();
    HintRollbackGuard  hint_guard{own_heads, owner, run_id};
    if (allow_before_commit_fault) inject(ProgramTransitionFaultPoint::BeforeCommit);
    commit_v3(*attempt.stage);
    hint_guard.committed();
    own_heads.erase(owner, run_id);
    detail::record_published_head(own_heads, owner, run_id, expected, attempt.previous_hint, publication,
                                  attempt.had_current, std::move(attempt.previous_vouched), true);
    return ProgramTransitionPublishResult::Published;
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::publish_v3_serial_locked(
    std::string_view owner, std::string_view expected, std::uint64_t expected_fence,
    const ProgramTransitionPublication& publication, std::string_view publication_bytes,
    const detail::record_v3::VouchedText& vouched_publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule, const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease) {
    const std::string&        run_id = publication.run_record.run_id();
    HintRollbackGuard         hint_guard{own_heads, owner, run_id};
    PlannedPublicationAttempt attempt = plan_v3_publication_attempt(
        owner, expected, expected_fence, publication, publication_bytes, vouched_publication, safe_point_evidence,
        safe_point_capsule, expected_lease, next_lease, true);
    if (attempt.early_result) {
        return *attempt.early_result;
    }
    if (!attempt.verdict.ok()) {
        if (attempt.verdict.kind == detail::memory_v3::VerdictKind::TargetCollected) {
            return ProgramTransitionPublishResult::Collected;
        }
        if (attempt.verdict.kind == detail::memory_v3::VerdictKind::RefMismatch ||
            attempt.verdict.kind == detail::memory_v3::VerdictKind::SegmentKeyTaken ||
            attempt.verdict.kind == detail::memory_v3::VerdictKind::RetryableConflict) {
            return ProgramTransitionPublishResult::Conflict;
        }
        throw detail::ShadowDisagreement(detail::ShadowFailure::StageVerdict,
                                         "the v3 layout refused the stage: " + attempt.verdict.detail)
            .with_verdict(attempt.verdict.kind);
    }
    hint_guard.committed();
    return commit_planned_v3_publication(owner, expected, publication, attempt, true);
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::Impl::publish_v3(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule,
    const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease) {
    auto vouched_publication = detail::transition::prepare_vouched_transition(
        owner, expected, expected_fence, publication, safe_point_evidence, safe_point_capsule, expected_lease,
        next_lease);
    if (!vouched_publication) return ProgramTransitionPublishResult::Conflict;
    vouched_publication->preparse_best_effort();
    const std::string_view publication_bytes = vouched_publication->text();

#if NEOGRAPH_STORE_HAS_SHARED_MUTEX
    const bool split_eligible =
        !publication.fork_source_lineage.has_value() &&
        !publication.recorded_replay_source_lineage.has_value() &&
        !publication.recorded_replay_source.has_value() &&
        (!publication.run_generation.has_value() || publication.run_generation->generation() == 1) &&
        safe_point_evidence == nullptr &&
        safe_point_capsule == nullptr;
    if (split_eligible) {
        const std::string& run_id = publication.run_record.run_id();
        StoreReadLock      read_lock(mutex);
        if (!fault.has_value() && !plan_hook && !v3->layout().has_fault_hook()) {
            const std::uint64_t       phase1_dv      = v3->layout().data_version();
            PlannedPublicationAttempt attempt;
            auto                      previous_entry = own_heads.get_with_vouched(owner, run_id);
            if (previous_entry) {
                attempt.previous_hint    = previous_entry->hint;
                attempt.previous_vouched = previous_entry->vouched;
            }
            detail::memory_v3::MemoryV3Reader reader(*v3);
            if (reader.writer_is_stale(owner, run_id, expected_fence)) {
                own_heads.erase(owner, run_id);
                return ProgramTransitionPublishResult::Stale;
            }
            const auto current = reader.current_run(owner, run_id, publication.journal_record.id,
                                                    publication.migration_plan.has_value());
            attempt.had_current = current.has_value();
            std::optional<detail::transition::CurrentHead> head;
            if (current) head.emplace(current->head());
            const ProgramExecutionLease* current_lease = (current && current->lease) ? &*current->lease : nullptr;
            const bool                   stored_history_vouched =
                current && previous_entry && previous_entry->hint.journal_record.id == current->journal_record.id;
            detail::memory_v3::MemoryV3Reads base_reads(*v3, owner);
            VouchedMemoryV3Reads             reads(
                base_reads, (stored_history_vouched && previous_entry) ? previous_entry->vouched.get() : nullptr,
                run_id,
                (stored_history_vouched && previous_entry && previous_entry->hint.latest_command_known)
                    ? &previous_entry->hint.latest_command
                    : nullptr);
            const detail::transition::TransitionRequest request{
                owner, expected, expected_fence, publication, publication_bytes, safe_point_evidence,
                safe_point_capsule, expected_lease, next_lease, stored_history_vouched, &*vouched_publication};
            detail::transition::TransitionPlan plan;
            switch (detail::transition::validate_transition_core(
                request, head ? &*head : nullptr, current_lease, reads, plan)) {
            case detail::transition::TransitionVerdict::Conflict:
                own_heads.erase(owner, run_id);
                return ProgramTransitionPublishResult::Conflict;
            case detail::transition::TransitionVerdict::AlreadyPresent:
                own_heads.erase(owner, run_id);
                return ProgramTransitionPublishResult::AlreadyPresent;
            case detail::transition::TransitionVerdict::Proceed:
                break;
            }
            const bool need_serial_generation =
                publication.run_generation.has_value() && plan.lineage_head_exists;
            if (!need_serial_generation) {
                const auto current_own_rel_ref = [&]() -> std::optional<detail::memory_v3::RelationRef> {
                    const auto owner_ord = v3->layout().find_owner(owner);
                    if (!owner_ord) return std::nullopt;
                    const auto logical_ord =
                        v3->layout().find_run(*owner_ord, publication.run_record.logical_run_id());
                    if (!logical_ord) return std::nullopt;
                    return v3->layout().relation_ref(detail::memory_v3::RelationSubject{*logical_ord});
                };
                std::optional<detail::memory_v3::RelationRef> phase1_own_rel_ref;
                if (plan.own_relation_read.has_value()) {
                    phase1_own_rel_ref = current_own_rel_ref();
                }
                auto pre = v3->codec().pre_encode_publication(v3->layout(), request);
                read_lock.unlock();
                StoreWriteLock write_lock(mutex);
                if (v3->layout().data_version() == phase1_dv && !fault.has_value() && !plan_hook &&
                    !v3->layout().has_fault_hook() && v3->codec().pre_encoded_refs_match(v3->layout(), pre) &&
                    (!plan.own_relation_read.has_value() || current_own_rel_ref() == phase1_own_rel_ref)) {
                    detail::memory_v3::MemoryV3Reads base_reads2(*v3, owner);
                    if (!detail::transition::relation_parts_bind(
                            base_reads2, owner, attempt.had_current, publication, plan)) {
                        own_heads.erase(owner, run_id);
                        return ProgramTransitionPublishResult::Conflict;
                    }
                    std::optional<ProgramChildRelationHead> parent_before;
                    std::optional<ProgramChildRelationHead> own_before;
                    if (plan.relation_head) {
                        parent_before = base_reads2.relation_head(
                            plan.relation_head->data().parent_run_id, detail::transition::TransitionReads::Lock::None);
                    }
                    if (plan.closed_relation_head) {
                        own_before = base_reads2.relation_head(
                            plan.closed_relation_head->data().parent_run_id,
                            detail::transition::TransitionReads::Lock::None);
                    }
                    const detail::memory_v3::PublicationWrite write{
                        request, plan, std::move(parent_before), std::move(own_before)};
                    detail::memory_v3::Stage     stage = v3->layout().begin_stage();
                    detail::memory_v3::WritePlan v3_plan =
                        v3->codec().finish_pre_encoded_publication(stage, v3->layout(), std::move(pre), write);
#if defined(NEOGRAPH_PROGRAM_TESTING)
                    note_plan(LayoutWrite::Publication, v3_plan);
#endif
                    detail::memory_v3::MemoryV3Codec::apply_write_plan(stage, v3_plan);
                    attempt.verdict = stage.check();
                    if (attempt.verdict.ok()) {
                        attempt.stage.emplace(std::move(stage));
                        return commit_planned_v3_publication(owner, expected, publication, attempt, false);
                    }
                }
                return publish_v3_serial_locked(owner, expected, expected_fence, publication, publication_bytes,
                                                *vouched_publication, safe_point_evidence, safe_point_capsule,
                                                expected_lease, next_lease);
            }
            read_lock.unlock();
        }
    }
#endif
    StoreWriteLock lock(mutex);
    return publish_v3_serial_locked(owner, expected, expected_fence, publication, publication_bytes,
                                    *vouched_publication, safe_point_evidence, safe_point_capsule, expected_lease,
                                    next_lease);
}

ProgramTransitionPublishResult
InMemoryProgramTransitionStore::compare_publish_takeover_impl(
    std::string_view owner,
    std::string_view run_id,
    std::string_view expected_journal_head,
    std::uint64_t expected_fence,
    const ProgramExecutionLease* expected_lease) {
    const auto gate = impl_->hold_gate();
    const bool      observed = static_cast<bool>(impl_->observer);
    detail::ShadowWrite write;
    if (observed) {
        write.kind  = detail::ShadowWrite::Kind::Takeover;
        write.owner = std::string(owner);
        write.runs.emplace_back(run_id);
    }
    return impl_->run_observed(
        *this, write, observed,
        [&] {
            return impl_->takeover(owner, run_id, expected_journal_head, expected_fence, expected_lease,
                                   observed ? &write : nullptr);
        },
        [](detail::ShadowWrite& w, ProgramTransitionPublishResult result) { w.publish_result = result; });
}

ProgramTransitionPublishResult InMemoryProgramTransitionStore::compare_publish_impl(
    std::string_view owner,
    std::string_view expected,
    std::uint64_t expected_fence,
    ProgramTransitionPublication publication,
    const ProgramGraphSafePointEvidence* safe_point_evidence,
    const GraphMigrationCapsule* safe_point_capsule,
    const ProgramExecutionLease* expected_lease,
    const ProgramExecutionLease* next_lease) {
    const auto gate = impl_->hold_gate();
    const bool      observed = static_cast<bool>(impl_->observer);
    detail::ShadowWrite write;
    if (observed) write = describe_publication(owner, publication, safe_point_capsule, expected_lease, next_lease);
    return impl_->run_observed(
        *this, write, observed,
        [&] {
            return impl_->publish(owner, expected, expected_fence, std::move(publication), safe_point_evidence,
                                  safe_point_capsule, expected_lease, next_lease, observed ? &write : nullptr);
        },
        [](detail::ShadowWrite& w, ProgramTransitionPublishResult result) { w.publish_result = result; });
}

namespace detail {

namespace {
// The store's layout, or the refusal of a store that does not write it.
memory_v3::MemoryV3Storage& written_layout(memory_v3::MemoryV3Storage* layout, std::string_view asked) {
    if (!layout) throw RecordLayoutNotWritten(std::string(asked) + " of an in-memory store that does not write the v3 layout");
    return *layout;
}
}  // namespace

InMemoryProgramTransitionStore InMemoryStoreShadowAccess::make_store(InternalOptions options) {
    const std::size_t hint_capacity = options.own_head_hint_capacity;
    return InMemoryProgramTransitionStore(
        std::make_unique<InMemoryProgramTransitionStore::Impl>(resolve_memory_store_config(options), hint_capacity));
}
std::shared_ptr<InMemoryProgramTransitionStore> InMemoryStoreShadowAccess::make_shared_store(InternalOptions options) {
    const std::size_t hint_capacity = options.own_head_hint_capacity;
    auto              impl =
        std::make_unique<InMemoryProgramTransitionStore::Impl>(resolve_memory_store_config(options), hint_capacity);
    return std::shared_ptr<InMemoryProgramTransitionStore>(new InMemoryProgramTransitionStore(std::move(impl)));
}

void InMemoryStoreShadowAccess::install(InMemoryProgramTransitionStore& store, ShadowObserver observer) {
    if (store.impl_->v3_authoritative) {
        throw std::invalid_argument("cannot install shadow observer on an authoritative v3 in-memory store");
    }
    (void)written_layout(store.impl_->v3.get(), "a check");
    std::lock_guard gate(store.impl_->shadow_gate);
    store.impl_->observer = observer ? std::make_shared<const ShadowObserver>(std::move(observer)) : nullptr;
}
void InMemoryStoreShadowAccess::set_plan_hook(InMemoryProgramTransitionStore& store, ShadowPlanHook hook) {
    (void)written_layout(store.impl_->v3.get(), "a plan hook");
    if (store.impl_->v3_authoritative) {
        InMemoryProgramTransitionStore::Impl::StoreWriteLock lock(store.impl_->mutex);
        store.impl_->plan_hook = std::move(hook);
        return;
    }
    std::lock_guard gate(store.impl_->shadow_gate);
    store.impl_->plan_hook = std::move(hook);
}
const memory_v3::MemoryV3Storage& InMemoryStoreShadowAccess::storage(const InMemoryProgramTransitionStore& store) {
    return written_layout(store.impl_->v3.get(), "the layout");
}
memory_v3::MemoryV3Storage& InMemoryStoreShadowAccess::mutable_storage(InMemoryProgramTransitionStore& store) {
    auto& s = written_layout(store.impl_->v3.get(), "the layout");
    store.impl_->own_heads.clear();
    s.layout().bump_data_version();
    s.codec().drop_kept_scopes();
    return s;
}
memory_v3::LayoutOptions InMemoryStoreShadowAccess::layout_options(const InMemoryProgramTransitionStore& store) {
    return written_layout(store.impl_->v3.get(), "the layout options").layout().options();
}
bool InMemoryStoreShadowAccess::writes_layout(const InMemoryProgramTransitionStore& store) noexcept {
    return store.impl_->writes_layout;
}
std::int64_t InMemoryStoreShadowAccess::write_format(const InMemoryProgramTransitionStore& store) noexcept {
    return store.impl_->write_format;
}
void InMemoryStoreShadowAccess::drop_caches(InMemoryProgramTransitionStore& store) noexcept {
    InMemoryProgramTransitionStore::Impl::StoreWriteLock lock(store.impl_->mutex);
    store.impl_->own_heads.clear();
    if (store.impl_->v3) {
        store.impl_->v3->layout().bump_data_version();
        store.impl_->v3->codec().drop_kept_scopes();
    }
}
std::size_t InMemoryStoreShadowAccess::history_chunk_count(const InMemoryProgramTransitionStore& store,
                                                             std::string_view                    owner_scope,
                                                             std::string_view                    run_id) {
    InMemoryProgramTransitionStore::Impl::StoreReadLock lock(store.impl_->mutex);
    const auto      found = store.impl_->runs.find(ScopedKeyView{owner_scope, run_id});
    if (found == store.impl_->runs.end()) {
        return 0;
    }
    std::size_t count = 0;
    for (auto chunk = found->second->history; chunk; chunk = chunk->previous) {
        ++count;
    }
    return count;
}
#if defined(NEOGRAPH_PROGRAM_TESTING)
struct LineageSnapshot::State {
    std::shared_ptr<const StoredLineage> lineage;
};

std::optional<ProgramRunLineage> LineageSnapshot::head() const {
    return state_ ? std::optional<ProgramRunLineage>(state_->lineage->head) : std::nullopt;
}
std::optional<ProgramRunLineage> LineageSnapshot::find_head(std::string_view head_id) const {
    return state_ ? find_lineage_head(state_->lineage->heads, head_id) : std::nullopt;
}
std::optional<ProgramRunGeneration> LineageSnapshot::generation(std::uint64_t ordinal) const {
    if (!state_ || !state_->lineage->generations) return std::nullopt;
    const auto found = state_->lineage->generations->find(ordinal);
    if (found == state_->lineage->generations->end()) return std::nullopt;
    return *found->second;
}
std::optional<ProgramTransitionPublication> LineageSnapshot::initial_publication(std::uint64_t ordinal) const {
    if (!state_ || !state_->lineage->initial_publications) return std::nullopt;
    const auto found = state_->lineage->initial_publications->find(ordinal);
    if (found == state_->lineage->initial_publications->end()) return std::nullopt;
    return ProgramTransitionPublication::parse(*found->second);
}

LayoutWorkCounts InMemoryStoreShadowAccess::layout_work(const InMemoryProgramTransitionStore& store) {
    const auto& work = store.impl_->layout_work;
    return LayoutWorkCounts{work.publication_plans.load(), work.takeover_plans.load(), work.relation_plans.load(),
                            work.staged_bytes.load(), work.gate_holds.load()};
}
void InMemoryStoreShadowAccess::write_layout_by_default(bool write) { layout_by_default_slot().store(write); }
bool InMemoryStoreShadowAccess::layout_written_by_default() { return neograph::program::layout_written_by_default(); }

LineageCopyCounts InMemoryStoreShadowAccess::lineage_copy_counts(const InMemoryProgramTransitionStore& store) {
    InMemoryProgramTransitionStore::Impl::StoreReadLock lock(store.impl_->mutex);
    return store.impl_->lineage_copy_counts;
}
void InMemoryStoreShadowAccess::reset_lineage_copy_counts(InMemoryProgramTransitionStore& store) {
    InMemoryProgramTransitionStore::Impl::StoreWriteLock lock(store.impl_->mutex);
    store.impl_->lineage_copy_counts = {};
}
std::size_t InMemoryStoreShadowAccess::lineage_head_chunk_count(const InMemoryProgramTransitionStore& store,
                                                                  std::string_view                    owner_scope,
                                                                  std::string_view                    lineage_id) {
    std::shared_ptr<const StoredLineage> snapshot;
    {
        InMemoryProgramTransitionStore::Impl::StoreReadLock lock(store.impl_->mutex);
        const auto                                          found =
            store.impl_->lineages.find(ScopedKeyView{owner_scope, lineage_id});
        if (found == store.impl_->lineages.end()) {
            return 0;
        }
        snapshot = found->second;
    }
    return count_lineage_head_chunks(snapshot->heads);
}
LineageSnapshot InMemoryStoreShadowAccess::lineage_snapshot(const InMemoryProgramTransitionStore& store,
                                                            std::string_view                    owner_scope,
                                                            std::string_view                    lineage_id) {
    std::shared_ptr<const StoredLineage> lineage;
    {
        InMemoryProgramTransitionStore::Impl::StoreReadLock lock(store.impl_->mutex);
        const auto                                          found =
            store.impl_->lineages.find(ScopedKeyView{owner_scope, lineage_id});
        if (found == store.impl_->lineages.end()) {
            return {};
        }
        lineage = found->second;
    }
    LineageSnapshot snapshot;
    snapshot.state_ = std::make_shared<LineageSnapshot::State>(LineageSnapshot::State{std::move(lineage)});
    return snapshot;
}
#endif
void InMemoryStoreShadowAccess::set_next_configuration_hook(ShadowConfigurationHook hook) {
    std::lock_guard lock(default_observer_mutex());
    next_configuration_hook_slot() = std::move(hook);
}
void InMemoryStoreShadowAccess::clear_next_configuration_hook() noexcept {
    std::lock_guard lock(default_observer_mutex());
    next_configuration_hook_slot() = {};
}
void InMemoryStoreShadowAccess::install_default(ShadowObserver observer) {
    std::lock_guard lock(default_observer_mutex());
    default_observer_slot() = observer ? std::make_shared<const ShadowObserver>(std::move(observer)) : nullptr;
}
void InMemoryStoreShadowAccess::clear_default() {
    std::lock_guard lock(default_observer_mutex());
    default_observer_slot() = nullptr;
}
bool InMemoryStoreShadowAccess::default_installed() {
    std::lock_guard lock(default_observer_mutex());
    return static_cast<bool>(default_observer_slot());
}

}  // namespace detail

}  // namespace neograph::program

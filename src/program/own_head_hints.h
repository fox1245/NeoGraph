#pragma once

#include "transition_validator.h"

#include <neograph/program/transition_store.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::program::detail {

/**
 * The head a store instance last published for each run, kept in memory (ProgramTransitionStore::own_head_hint).
 * Bounded and least-recently-used; its own mutex, never the store's connection mutex, so that a reader does not wait
 * for a publication in flight. Capacity 0 keeps nothing.
 */
class OwnHeadHints final {
public:
    struct VouchedRunHistory {
        std::string                                      journal_id;
        bool                                             context_known = false;
        std::optional<ProgramContextPublication>         latest_context;
        bool                                             hooks_known = false;
        std::unordered_map<std::string, HookOutboxEntry> hook_heads;
    };
    struct HintAndVouched {
        ProgramOwnHeadHint                 hint;
        std::shared_ptr<VouchedRunHistory> vouched;
    };
    enum class VouchedLookupKind : std::uint8_t { Unknown, Absent, Found };
    static constexpr std::size_t kMaxCachedHookHeadsPerRun = 65536;

    explicit OwnHeadHints(std::size_t capacity) noexcept : capacity_(capacity) {}

    /// A copy of `source` as it is now: its entries in their order of use and its capacity, with a mutex of its own.
    /// A change of either is not seen by the other.
    struct CopyOf {
        const OwnHeadHints& source;
    };
    explicit OwnHeadHints(CopyOf copy) : capacity_(copy.source.capacity_) {
        std::lock_guard lock(copy.source.mutex_);
        for (const auto& entry : copy.source.entries_) {
            entries_.push_back(Entry{entry.owner_scope, entry.run_id, entry.hint, entry.vouched, kNoSlot});
            const auto it = std::prev(entries_.end());
            index_.emplace(Key{entry.owner_scope, entry.run_id}, it);
            attach_lineage_locked(it);
        }
    }
    OwnHeadHints(const OwnHeadHints&)            = delete;
    OwnHeadHints& operator=(const OwnHeadHints&) = delete;

    std::optional<ProgramOwnHeadHint> get(std::string_view owner_scope, std::string_view run_id) const {
        std::lock_guard lock(mutex_);
        const auto      found = index_.find(KeyView{owner_scope, run_id});
        if (found == index_.end()) return std::nullopt;
        return found->second->hint;
    }

    std::optional<HintAndVouched> get_with_vouched(std::string_view owner_scope, std::string_view run_id) const {
        std::lock_guard lock(mutex_);
        const auto      found = index_.find(KeyView{owner_scope, run_id});
        if (found == index_.end()) return std::nullopt;
        return HintAndVouched{found->second->hint, found->second->vouched};
    }

    std::optional<HintAndVouched> take_with_vouched(std::string_view owner_scope, std::string_view run_id) noexcept {
        std::lock_guard lock(mutex_);
        const auto      found = index_.find(KeyView{owner_scope, run_id});
        if (found == index_.end()) return std::nullopt;
        const auto it = found->second;
        detach_lineage_locked(it);
        std::optional<HintAndVouched> out(
            std::in_place, HintAndVouched{std::move(it->hint), std::move(it->vouched)});
        index_.erase(found);
        entries_.erase(it);
        return out;
    }

    void erase(std::string_view owner_scope, std::string_view run_id) noexcept {
        std::lock_guard lock(mutex_);
        erase_locked(KeyView{owner_scope, run_id});
    }

    void clear() noexcept {
        std::lock_guard lock(mutex_);
        by_lineage_.clear();
        index_.clear();
        entries_.clear();
    }

    /// Remembers the head a publication wrote; every other run of the same lineage forgets its own, since the
    /// lineage head moved under it.
    void record(std::string_view owner_scope, std::string_view run_id, ProgramOwnHeadHint hint,
                std::shared_ptr<VouchedRunHistory> vouched = nullptr) noexcept {
        if (capacity_ == 0) return;
        try {
            std::lock_guard lock(mutex_);
            if (hint.lineage) forget_lineage_locked(owner_scope, hint.lineage->lineage_id(), run_id);
            erase_locked(KeyView{owner_scope, run_id});
            if (entries_.size() >= capacity_) {
                const auto victim = std::prev(entries_.end());
                detach_lineage_locked(victim);
                if (const auto victim_it = index_.find(KeyView{victim->owner_scope, victim->run_id});
                    victim_it != index_.end()) {
                    index_.erase(victim_it);
                }
                entries_.pop_back();
            }
            Key key{std::string(owner_scope), std::string(run_id)};
            entries_.push_front(Entry{key.owner_scope, key.run_id, std::move(hint), std::move(vouched), kNoSlot});
            const auto inserted_it = entries_.begin();
            try {
                auto [idx_it, _] = index_.emplace(std::move(key), inserted_it);
                try {
                    attach_lineage_locked(inserted_it);
                } catch (...) {
                    index_.erase(idx_it);
                    throw;
                }
            } catch (...) {
                entries_.erase(inserted_it);
                throw;
            }
        } catch (...) {
            erase(owner_scope, run_id);
        }
    }

    /// A lineage head moved without a publication of the run that holds a hint of it (a fork or a replay debits its
    /// source, a successor generation replaces the run): the runs of the lineage forget theirs.
    void forget_lineage(std::string_view owner_scope, std::string_view lineage_id,
                        std::string_view except_run_id = {}) noexcept {
        std::lock_guard lock(mutex_);
        forget_lineage_locked(owner_scope, lineage_id, except_run_id);
    }

private:
    static constexpr std::size_t kNoSlot = static_cast<std::size_t>(-1);

    struct Entry {
        std::string                        owner_scope;
        std::string                        run_id;
        ProgramOwnHeadHint                 hint;
        std::shared_ptr<VouchedRunHistory> vouched;
        std::size_t                        lineage_slot = kNoSlot;
    };
    struct Key {
        std::string owner_scope;
        std::string run_id;
    };
    struct KeyView {
        std::string_view owner_scope;
        std::string_view run_id;
    };
    struct KeyLess {
        using is_transparent = void;
        static std::pair<std::string_view, std::string_view> view(const Key& k) noexcept {
            return {k.owner_scope, k.run_id};
        }
        static std::pair<std::string_view, std::string_view> view(const KeyView& k) noexcept {
            return {k.owner_scope, k.run_id};
        }
        template <typename Lhs, typename Rhs>
        bool operator()(const Lhs& lhs, const Rhs& rhs) const noexcept {
            return view(lhs) < view(rhs);
        }
    };
    struct LineageKey {
        std::string owner_scope;
        std::string lineage_id;
    };
    struct LineageKeyView {
        std::string_view owner_scope;
        std::string_view lineage_id;
    };
    struct LineageKeyLess {
        using is_transparent = void;
        static std::pair<std::string_view, std::string_view> view(const LineageKey& k) noexcept {
            return {k.owner_scope, k.lineage_id};
        }
        static std::pair<std::string_view, std::string_view> view(const LineageKeyView& k) noexcept {
            return {k.owner_scope, k.lineage_id};
        }
        template <typename Lhs, typename Rhs>
        bool operator()(const Lhs& lhs, const Rhs& rhs) const noexcept {
            return view(lhs) < view(rhs);
        }
    };

    void attach_lineage_locked(std::list<Entry>::iterator it) {
        if (!it->hint.lineage) return;
        const auto lineage_id = it->hint.lineage->lineage_id();
        auto       lineage_it = by_lineage_.find(LineageKeyView{it->owner_scope, lineage_id});
        bool       inserted   = false;
        if (lineage_it == by_lineage_.end()) {
            std::tie(lineage_it, inserted) = by_lineage_.emplace(
                LineageKey{it->owner_scope, lineage_id}, std::vector<std::list<Entry>::iterator>{});
        }
        try {
            lineage_it->second.push_back(it);
        } catch (...) {
            if (inserted && lineage_it->second.empty()) by_lineage_.erase(lineage_it);
            throw;
        }
        it->lineage_slot = lineage_it->second.size() - 1;
    }

    void detach_lineage_locked(std::list<Entry>::iterator it) noexcept {
        if (!it->hint.lineage || it->lineage_slot == kNoSlot) return;
        const auto lineage_it =
            by_lineage_.find(LineageKeyView{it->owner_scope, it->hint.lineage->lineage_id()});
        if (lineage_it == by_lineage_.end()) {
            it->lineage_slot = kNoSlot;
            return;
        }
        auto&             bucket = lineage_it->second;
        const std::size_t slot   = it->lineage_slot;
        if (slot < bucket.size()) {
            const std::size_t last_idx = bucket.size() - 1;
            if (slot != last_idx) {
                bucket[slot]               = bucket[last_idx];
                bucket[slot]->lineage_slot = slot;
            }
            bucket.pop_back();
        }
        it->lineage_slot = kNoSlot;
        if (bucket.empty()) by_lineage_.erase(lineage_it);
    }

    void erase_locked(KeyView key) noexcept {
        const auto found = index_.find(key);
        if (found == index_.end()) return;
        detach_lineage_locked(found->second);
        entries_.erase(found->second);
        index_.erase(found);
    }

    void forget_lineage_locked(std::string_view owner_scope, std::string_view lineage_id,
                               std::string_view except_run_id) noexcept {
        const auto lineage_it = by_lineage_.find(LineageKeyView{owner_scope, lineage_id});
        if (lineage_it == by_lineage_.end()) return;
        auto& bucket = lineage_it->second;
        for (std::size_t i = 0; i < bucket.size();) {
            const auto entry_it = bucket[i];
            if (entry_it->run_id == except_run_id) {
                ++i;
                continue;
            }
            const std::size_t last_idx = bucket.size() - 1;
            if (i != last_idx) {
                bucket[i]               = bucket[last_idx];
                bucket[i]->lineage_slot = i;
            }
            bucket.pop_back();
            entry_it->lineage_slot = kNoSlot;
            if (const auto idx_it = index_.find(KeyView{entry_it->owner_scope, entry_it->run_id});
                idx_it != index_.end()) {
                index_.erase(idx_it);
            }
            entries_.erase(entry_it);
        }
        if (bucket.empty()) by_lineage_.erase(lineage_it);
    }

    mutable std::mutex                                                             mutex_;
    std::size_t                                                                    capacity_ = 0;
    std::list<Entry>                                                               entries_;
    std::map<Key, std::list<Entry>::iterator, KeyLess>                             index_;
    std::map<LineageKey, std::vector<std::list<Entry>::iterator>, LineageKeyLess>  by_lineage_;
};

/**
 * Records what a publication wrote, after it published. The command at the head is the publication's newest command, or
 * the one the previous hint already knew when this publication builds on exactly that head, or none for a new run.
 * A run that ended keeps no hint. A fork or a replay debits another lineage's head, and a publication writes its own
 * lineage head: the hints that held the old heads are dropped.
 */
inline void record_published_head(OwnHeadHints& hints, std::string_view owner_scope, std::string_view run_id,
                                  std::string_view expected_journal_head,
                                  const std::optional<ProgramOwnHeadHint>& previous,
                                  const ProgramTransitionPublication& publication, bool run_existed,
                                  std::shared_ptr<OwnHeadHints::VouchedRunHistory> previous_vouched = nullptr,
                                  bool record_vouched = false) noexcept {
    if (publication.fork_source_lineage)
        hints.forget_lineage(owner_scope, publication.fork_source_lineage->lineage_id());
    if (publication.recorded_replay_source_lineage)
        hints.forget_lineage(owner_scope, publication.recorded_replay_source_lineage->lineage_id());
    // A record that carries a terminal result or state its bytes do not is what a later reader must take from the
    // store.
    if (transition::is_final(publication.run_record.continuation().state) ||
        publication.run_record.terminal_result() || publication.run_record.has_runtime_overlay()) {
        if (publication.run_lineage) hints.forget_lineage(owner_scope, publication.run_lineage->lineage_id(), run_id);
        return;
    }
    try {
        ProgramOwnHeadHint hint{publication.run_record, publication.journal_record, std::nullopt, false,
                                publication.run_lineage};
        if (!publication.commands.empty()) {
            hint.latest_command = *std::max_element(
                publication.commands.begin(), publication.commands.end(),
                [](const auto& left, const auto& right) { return left.sequence() < right.sequence(); });
            hint.latest_command_known = true;
        } else if (!run_existed) {
            hint.latest_command_known = true;
        } else if (previous && previous->latest_command_known && previous->journal_record.id == expected_journal_head) {
            hint.latest_command       = previous->latest_command;
            hint.latest_command_known = true;
        }

        std::shared_ptr<OwnHeadHints::VouchedRunHistory> next_vouched;
        if (record_vouched) {
            const auto apply_delta = [&](OwnHeadHints::VouchedRunHistory& target) {
                target.journal_id = publication.journal_record.id;
                if (publication.context_publication) {
                    target.context_known  = true;
                    target.latest_context = *publication.context_publication;
                }
                if (target.hooks_known && !publication.hook_outbox_entries.empty()) {
                    for (const auto& entry : publication.hook_outbox_entries) {
                        target.hook_heads.insert_or_assign(entry.data().invocation.id(), entry);
                    }
                    if (target.hook_heads.size() > OwnHeadHints::kMaxCachedHookHeadsPerRun) {
                        target.hook_heads.clear();
                        target.hooks_known = false;
                    }
                }
            };
            if (!run_existed) {
                next_vouched                = std::make_shared<OwnHeadHints::VouchedRunHistory>();
                next_vouched->context_known = true;
                next_vouched->hooks_known   = true;
                apply_delta(*next_vouched);
            } else if (previous_vouched && previous && previous->journal_record.id == expected_journal_head &&
                       previous_vouched->journal_id == expected_journal_head) {
                if (previous_vouched.use_count() == 1) {
                    next_vouched = std::move(previous_vouched);
                    apply_delta(*next_vouched);
                } else {
                    next_vouched                 = std::make_shared<OwnHeadHints::VouchedRunHistory>();
                    next_vouched->context_known  = previous_vouched->context_known;
                    next_vouched->latest_context = previous_vouched->latest_context;
                    next_vouched->hooks_known    = previous_vouched->hooks_known;
                    if (previous_vouched->hooks_known) {
                        next_vouched->hook_heads = previous_vouched->hook_heads;
                    }
                    apply_delta(*next_vouched);
                }
            } else if (publication.context_publication) {
                next_vouched                 = std::make_shared<OwnHeadHints::VouchedRunHistory>();
                next_vouched->journal_id     = publication.journal_record.id;
                next_vouched->context_known  = true;
                next_vouched->latest_context = *publication.context_publication;
                next_vouched->hooks_known    = false;
            }
        }
        hints.record(owner_scope, run_id, std::move(hint), std::move(next_vouched));
    } catch (...) {
        hints.erase(owner_scope, run_id);
    }
}

/**
 * Bounded least-recently-used cache of stored run generations. A stored generation never changes: its id is the digest of
 * its bytes and the row is insert-only. A reader still compares the generation it takes from here with the lineage head
 * that names it. Used under the store's connection mutex. Capacity 0 keeps nothing.
 */
class GenerationCache final {
public:
    explicit GenerationCache(std::size_t capacity = 256) noexcept : capacity_(capacity) {}

    std::optional<ProgramRunGeneration> get(std::string_view owner_scope, std::string_view lineage_id,
                                            std::uint64_t ordinal) {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = index_.find(KeyView{owner_scope, lineage_id, ordinal});
        if (found == index_.end()) return std::nullopt;
        entries_.splice(entries_.begin(), entries_, found->second);
        return found->second->generation;
    }

    void put(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t ordinal,
             const ProgramRunGeneration& generation) noexcept {
        if (capacity_ == 0) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        try {
            if (const auto found = index_.find(KeyView{owner_scope, lineage_id, ordinal}); found != index_.end()) {
                entries_.splice(entries_.begin(), entries_, found->second);
                return;
            }
            if (entries_.size() >= capacity_) {
                const auto& last = entries_.back();
                if (const auto last_it = index_.find(KeyView{last.owner_scope, last.lineage_id, last.ordinal});
                    last_it != index_.end()) {
                    index_.erase(last_it);
                }
                entries_.pop_back();
            }
            Key key{std::string(owner_scope), std::string(lineage_id), ordinal};
            entries_.push_front(Entry{key.owner_scope, key.lineage_id, ordinal, generation});
            index_.emplace(std::move(key), entries_.begin());
        } catch (...) {
            entries_.clear();
            index_.clear();
        }
    }

    void erase(std::string_view owner_scope, std::string_view lineage_id, std::uint64_t ordinal) noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        const auto found = index_.find(KeyView{owner_scope, lineage_id, ordinal});
        if (found == index_.end()) return;
        entries_.erase(found->second);
        index_.erase(found);
    }

    void clear() noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        index_.clear();
        entries_.clear();
    }

private:
    struct Entry {
        std::string          owner_scope;
        std::string          lineage_id;
        std::uint64_t        ordinal = 0;
        ProgramRunGeneration generation;
    };
    struct Key {
        std::string   owner_scope;
        std::string   lineage_id;
        std::uint64_t ordinal = 0;
    };
    struct KeyView {
        std::string_view owner_scope;
        std::string_view lineage_id;
        std::uint64_t    ordinal = 0;
    };
    struct KeyLess {
        using is_transparent = void;
        static std::tuple<std::string_view, std::string_view, std::uint64_t> view(const Key& k) noexcept {
            return {k.owner_scope, k.lineage_id, k.ordinal};
        }
        static std::tuple<std::string_view, std::string_view, std::uint64_t> view(const KeyView& k) noexcept {
            return {k.owner_scope, k.lineage_id, k.ordinal};
        }
        template <typename Lhs, typename Rhs>
        bool operator()(const Lhs& lhs, const Rhs& rhs) const noexcept {
            return view(lhs) < view(rhs);
        }
    };

    mutable std::mutex                                 mutex_;
    std::size_t                                         capacity_ = 0;
    std::list<Entry>                                    entries_;
    std::map<Key, std::list<Entry>::iterator, KeyLess>  index_;
};

}  // namespace neograph::program::detail

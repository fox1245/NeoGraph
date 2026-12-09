#pragma once

#include "record_v3_typed.h"

#include <neograph/program/run_record.h>

#include <cstddef>
#include <iterator>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace neograph::program::detail {

/**
 * Bounded least-recently-used cache of parsed ProgramRunRecord values keyed by
 * (owner_scope, run_id) and validated against the exact stored bytes read from
 * the database row.
 *
 * A write scope (open_write_scope) defers what the calls made inside it do to the
 * cache until the write is known to have committed. Inside it, parse() and intern()
 * are answered by an entry held before the scope opened when its stored bytes are
 * the bytes given, and otherwise from those bytes, as without a cache; nothing in
 * the cache changes. Each call records instead, in order, the change it makes when
 * no scope is open. commit_write_scope() applies those changes in that order, so
 * the cache ends as if every call had changed it when it was made;
 * discard_write_scope() drops them, so the cache is exactly as before the scope,
 * order included. An entry that a call of the same scope would have put is not
 * served inside it: that read decodes the stored bytes again. Neither path can
 * change what a call returns: an entry is served only for bytes equal to its own,
 * and a decode of the bytes is what a store without a cache returns. Outside a
 * scope, every call changes the cache at once.
 */
class RunRecordCache final {
public:
    struct CachedEntrySnapshot {
        std::string      owner_scope;
        std::string      run_id;
        std::string      stored_bytes;
        ProgramRunRecord record;
    };

    explicit RunRecordCache(std::size_t capacity = 256) noexcept : capacity_(capacity) {}

    RunRecordCache(const RunRecordCache& other)
        : RunRecordCache(CopyTag{}, other, std::lock_guard<std::mutex>(other.mutex_)) {}

    RunRecordCache& operator=(const RunRecordCache& other) {
        if (this == &other) return *this;
        RunRecordCache copy(other);
        swap(copy);
        return *this;
    }

    RunRecordCache(RunRecordCache&& other) noexcept
        : RunRecordCache(MoveTag{}, other, std::lock_guard<std::mutex>(other.mutex_)) {}

    RunRecordCache& operator=(RunRecordCache&& other) noexcept {
        if (this == &other) return *this;
        std::scoped_lock lock(mutex_, other.mutex_);
        capacity_           = other.capacity_;
        entries_            = std::move(other.entries_);
        index_              = std::move(other.index_);
        scope_open_         = std::exchange(other.scope_open_, false);
        scope_lost_         = std::exchange(other.scope_lost_, false);
        scope_owner_thread_ = std::exchange(other.scope_owner_thread_, std::thread::id{});
        pending_            = std::move(other.pending_);
        other.capacity_     = 0;
        other.pending_.clear();
        return *this;
    }

    void swap(RunRecordCache& other) {
        if (this == &other) return;
        std::scoped_lock lock(mutex_, other.mutex_);
        std::swap(capacity_, other.capacity_);
        entries_.swap(other.entries_);
        index_.swap(other.index_);
        std::swap(scope_open_, other.scope_open_);
        std::swap(scope_lost_, other.scope_lost_);
        std::swap(scope_owner_thread_, other.scope_owner_thread_);
        pending_.swap(other.pending_);
    }

    std::size_t capacity() const noexcept { return capacity_; }

    /// The entries held now (not counting what an open write scope would add).
    std::size_t size() const noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        return entries_.size();
    }

    /// Opens a write scope (see the class comment). One scope at a time: a second open is refused.
    void open_write_scope() {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (scope_open_) throw std::logic_error("A run record cache write scope is already open");
        pending_.clear();
        scope_lost_         = false;
        scope_open_         = true;
        scope_owner_thread_ = std::this_thread::get_id();
    }

    /// Applies, in order, the changes the calls of the open write scope recorded, and closes it. When a change could
    /// not be recorded (memory ran out), the cache is emptied instead, which is what a store without a cache holds.
    void commit_write_scope() noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (!scope_open_) return;
        scope_open_         = false;
        scope_owner_thread_ = std::thread::id{};
        if (scope_lost_) {
            index_.clear();
            entries_.clear();
        } else {
            for (const PendingChange& change : pending_) apply(change);
        }
        pending_.clear();
        scope_lost_ = false;
    }

    /// Drops the changes the calls of the open write scope recorded, and closes it: the cache is as before the scope.
    void discard_write_scope() noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        scope_open_         = false;
        scope_lost_         = false;
        scope_owner_thread_ = std::thread::id{};
        pending_.clear();
    }

    bool write_scope_open() const noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        return scope_open_;
    }

    /// The entries the open write scope holds to put when it commits: one per parse(), intern() and put() inside it.
    std::size_t write_scope_entries() const noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::size_t                       held = 0;
        for (const PendingChange& change : pending_) {
            if (change.record.has_value()) ++held;
        }
        return held;
    }

    std::vector<CachedEntrySnapshot> snapshot() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        std::vector<CachedEntrySnapshot>  out;
        out.reserve(entries_.size());
        for (const auto& entry : entries_) {
            out.push_back(CachedEntrySnapshot{
                entry.owner_scope, entry.run_id, entry.stored_bytes, entry.record});
        }
        return out;
    }

    ProgramRunRecord parse(std::string_view owner_scope,
                           std::string_view run_id,
                           std::string_view stored_bytes) {
        if (capacity_ == 0) {
            auto parsed = ProgramRunRecord::parse(stored_bytes);
            if (parsed.owner_scope() != owner_scope || parsed.run_id() != run_id) {
                throw std::invalid_argument("Stored Program run record key binding is corrupt");
            }
            return parsed;
        }
        bool other_write_scope = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const std::thread::id             self            = std::this_thread::get_id();
            const bool                        own_write_scope = scope_open_ && scope_owner_thread_ == self;
            other_write_scope                                 = scope_open_ && scope_owner_thread_ != self;
            if (const auto found = index_.find(KeyView{owner_scope, run_id});
                found != index_.end()) {
                if (found->second->stored_bytes == stored_bytes) {
                    if (own_write_scope) {
                        defer(PendingChange::Kind::Touch, owner_scope, run_id, stored_bytes,
                              &found->second->record);
                    } else if (!scope_open_) {
                        entries_.splice(entries_.begin(), entries_, found->second);
                    }
                    return found->second->record;
                }
                if (own_write_scope) {
                    defer(PendingChange::Kind::Erase, owner_scope, run_id, {}, nullptr);
                } else if (!scope_open_) {
                    entries_.erase(found->second);
                    index_.erase(found);
                }
            }
        }
        auto parsed = ProgramRunRecord::parse(stored_bytes);
        if (parsed.owner_scope() != owner_scope || parsed.run_id() != run_id) {
            throw std::invalid_argument("Stored Program run record key binding is corrupt");
        }
        if (!other_write_scope) put(owner_scope, run_id, stored_bytes, parsed);
        return parsed;
    }

    ProgramRunRecord intern(std::string_view        owner_scope,
                            std::string_view        run_id,
                            const ProgramRunRecord& decoded) {
        if (decoded.owner_scope() != owner_scope || decoded.run_id() != run_id) {
            throw std::invalid_argument("Stored Program run record key binding is corrupt");
        }
        if (capacity_ == 0) return decoded;
        const std::string_view stored_bytes = detail::RunRecordAccess::canonical_bytes(decoded);
        bool                   other_write_scope = false;
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            const std::thread::id             self            = std::this_thread::get_id();
            const bool                        own_write_scope = scope_open_ && scope_owner_thread_ == self;
            other_write_scope                                 = scope_open_ && scope_owner_thread_ != self;
            if (const auto found = index_.find(KeyView{owner_scope, run_id});
                found != index_.end()) {
                if (found->second->stored_bytes == stored_bytes) {
                    if (own_write_scope) {
                        defer(PendingChange::Kind::Touch, owner_scope, run_id, stored_bytes,
                              &found->second->record);
                    } else if (!scope_open_) {
                        entries_.splice(entries_.begin(), entries_, found->second);
                    }
                    return found->second->record;
                }
                if (own_write_scope) {
                    defer(PendingChange::Kind::Erase, owner_scope, run_id, {}, nullptr);
                } else if (!scope_open_) {
                    entries_.erase(found->second);
                    index_.erase(found);
                }
            }
        }
        if (!other_write_scope) put(owner_scope, run_id, stored_bytes, decoded);
        return decoded;
    }

    void put(std::string_view        owner_scope,
             std::string_view        run_id,
             std::string_view        stored_bytes,
             const ProgramRunRecord& record) noexcept {
        if (capacity_ == 0) return;
        const std::lock_guard<std::mutex> lock(mutex_);
        if (scope_open_) {
            if (scope_owner_thread_ == std::this_thread::get_id()) {
                defer(PendingChange::Kind::Put, owner_scope, run_id, stored_bytes, &record);
            }
            return;
        }
        put_now(owner_scope, run_id, stored_bytes, record);
    }

    void erase(std::string_view owner_scope, std::string_view run_id) noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (scope_open_) {
            if (scope_owner_thread_ == std::this_thread::get_id() && capacity_ != 0) {
                defer(PendingChange::Kind::Erase, owner_scope, run_id, {}, nullptr);
            }
            return;
        }
        erase_now(owner_scope, run_id);
    }

    void clear() noexcept {
        const std::lock_guard<std::mutex> lock(mutex_);
        entries_.clear();
        index_.clear();
        pending_.clear();
        scope_lost_ = false;
    }

private:
    struct CopyTag {};
    struct MoveTag {};

    RunRecordCache(CopyTag, const RunRecordCache& other, const std::lock_guard<std::mutex>&)
        : capacity_(other.capacity_),
          scope_open_(other.scope_open_),
          scope_lost_(other.scope_lost_),
          scope_owner_thread_(other.scope_owner_thread_),
          pending_(other.pending_) {
        for (const auto& entry : other.entries_) {
            entries_.push_back(entry);
            auto it = std::prev(entries_.end());
            index_.emplace(Key{it->owner_scope, it->run_id}, it);
        }
    }

    RunRecordCache(MoveTag, RunRecordCache& other, const std::lock_guard<std::mutex>&) noexcept
        : capacity_(other.capacity_),
          entries_(std::move(other.entries_)),
          index_(std::move(other.index_)),
          scope_open_(std::exchange(other.scope_open_, false)),
          scope_lost_(std::exchange(other.scope_lost_, false)),
          scope_owner_thread_(std::exchange(other.scope_owner_thread_, std::thread::id{})),
          pending_(std::move(other.pending_)) {
        other.capacity_ = 0;
        other.pending_.clear();
    }
    // A change a call inside a write scope makes when the scope commits. Touch: what a parse() or intern() served by a
    // held entry does (that entry becomes the most recent, or, when an earlier change of the scope removed it or changed
    // its bytes, the record is put as a parse of the same bytes would put it); Put: what put() and a parse() or intern()
    // that decoded do; Erase: what erase() does.
    struct PendingChange {
        enum class Kind { Touch, Put, Erase };
        Kind                            kind = Kind::Erase;
        std::string                     owner_scope;
        std::string                     run_id;
        std::string                     stored_bytes;
        std::optional<ProgramRunRecord> record;
    };

    void defer(PendingChange::Kind     kind,
               std::string_view        owner_scope,
               std::string_view        run_id,
               std::string_view        stored_bytes,
               const ProgramRunRecord* record) noexcept {
        if (scope_lost_) return;
        try {
            PendingChange change;
            change.kind         = kind;
            change.owner_scope  = std::string(owner_scope);
            change.run_id       = std::string(run_id);
            change.stored_bytes = std::string(stored_bytes);
            if (record != nullptr) change.record.emplace(*record);
            pending_.push_back(std::move(change));
        } catch (...) {
            scope_lost_ = true;
            pending_.clear();
        }
    }

    void apply(const PendingChange& change) noexcept {
        switch (change.kind) {
            case PendingChange::Kind::Erase:
                erase_now(change.owner_scope, change.run_id);
                return;
            case PendingChange::Kind::Touch:
                if (const auto found = index_.find(KeyView{change.owner_scope, change.run_id});
                    found != index_.end() && found->second->stored_bytes == change.stored_bytes) {
                    entries_.splice(entries_.begin(), entries_, found->second);
                    return;
                }
                put_now(change.owner_scope, change.run_id, change.stored_bytes, *change.record);
                return;
            case PendingChange::Kind::Put:
                put_now(change.owner_scope, change.run_id, change.stored_bytes, *change.record);
                return;
        }
    }

    void put_now(std::string_view        owner_scope,
                 std::string_view        run_id,
                 std::string_view        stored_bytes,
                 const ProgramRunRecord& record) noexcept {
        if (record.owner_scope() != owner_scope || record.run_id() != run_id) {
            erase_now(owner_scope, run_id);
            return;
        }

        try {
            std::string bytes_copy(stored_bytes);
            if (const auto found = index_.find(KeyView{owner_scope, run_id});
                found != index_.end()) {
                found->second->stored_bytes = std::move(bytes_copy);
                found->second->record       = record;
                entries_.splice(entries_.begin(), entries_, found->second);
                return;
            }

            Entry entry{std::string(owner_scope), std::string(run_id), std::move(bytes_copy),
                        record};
            Key   key{entry.owner_scope, entry.run_id};

            if (entries_.size() >= capacity_) {
                const auto lru =
                    index_.find(KeyView{entries_.back().owner_scope, entries_.back().run_id});
                if (lru != index_.end()) index_.erase(lru);
                entries_.pop_back();
            }

            entries_.push_front(std::move(entry));
            try {
                index_.emplace(std::move(key), entries_.begin());
            } catch (...) {
                entries_.pop_front();
                throw;
            }
        } catch (...) {
            erase_now(owner_scope, run_id);
        }
    }

    void erase_now(std::string_view owner_scope, std::string_view run_id) noexcept {
        const auto found = index_.find(KeyView{owner_scope, run_id});
        if (found == index_.end()) return;
        entries_.erase(found->second);
        index_.erase(found);
    }

    struct Entry {
        std::string      owner_scope;
        std::string      run_id;
        std::string      stored_bytes;
        ProgramRunRecord record;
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

        static KeyView view(const Key& key) noexcept {
            return {key.owner_scope, key.run_id};
        }
        static KeyView view(KeyView key) noexcept { return key; }

        template <typename Left, typename Right>
        bool operator()(const Left& left, const Right& right) const noexcept {
            const auto l = view(left);
            const auto r = view(right);
            if (l.owner_scope != r.owner_scope) return l.owner_scope < r.owner_scope;
            return l.run_id < r.run_id;
        }
    };

    mutable std::mutex                                        mutex_;
    std::size_t                                               capacity_ = 0;
    std::list<Entry>                                          entries_;
    std::map<Key, typename std::list<Entry>::iterator, KeyLess> index_;
    bool                                                      scope_open_ = false;
    bool                                                      scope_lost_ = false;  // a change was not recorded
    std::thread::id                                           scope_owner_thread_{};
    std::vector<PendingChange>                                pending_;
};

}  // namespace neograph::program::detail

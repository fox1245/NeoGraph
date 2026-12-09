#include "sqlite_v3_seeded_source.h"

#include "record_v3_peers.h"
#include "record_v3_segment.h"
#include "sqlite_v3_sql.h"

#include <algorithm>
#include <functional>
#include <set>
#include <stdexcept>

namespace neograph::program::detail::sqlite_v3 {

class SeededSqliteV3LayoutSource::CachedSource final : public record_v3::SegmentSource {
public:
    CachedSource(const SeededSqliteV3LayoutSource&                                outer,
                 std::set<record_v3::SegmentKey>                                 direct_keys,
                 std::optional<record_v3::SegmentKey>                            point_target,
                 std::function<std::unique_ptr<record_v3::SegmentSource>()>      open_fallback)
        : outer_(outer),
          direct_keys_(std::move(direct_keys)),
          point_target_(point_target),
          open_fallback_(std::move(open_fallback)) {}

    CachedSource(const SeededSqliteV3LayoutSource&                           outer,
                 std::set<record_v3::SegmentKey>                            direct_keys,
                 std::function<std::unique_ptr<record_v3::SegmentSource>()> open_fallback)
        : CachedSource(outer, std::move(direct_keys), std::nullopt, std::move(open_fallback)) {}

    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t         subject) const override {
        return outer_.first_sequence(kind, subject).value_or(1);
    }

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override {
        if (keys.empty()) return {};
        std::vector<record_v3::SegmentKey> local_keys;
        local_keys.reserve(keys.size() + 1);
        for (const auto& k : keys) {
            if (outer_.is_local_subject(k)) {
                local_keys.push_back(k);
            }
        }
        if (point_target_ && !peers_expanded_ && outer_.is_local_subject(*point_target_)) {
            local_keys.push_back(*point_target_);
        }
        outer_.ensure_local_fetched(local_keys);

        if (point_target_ && !peers_expanded_ && outer_.is_local_subject(*point_target_)) {
            peers_expanded_ = true;
            const auto pit  = outer_.fetched_rows_.find(*point_target_);
            if (pit != outer_.fetched_rows_.end() && pit->second.row && pit->second.row->stored.peers) {
                for (const auto& peer : record_v3::decode_transaction_peers(*pit->second.row->stored.peers)) {
                    direct_keys_.emplace(peer.kind, peer.subject, peer.sequence);
                }
            }
        }

        std::vector<std::optional<record_v3::StoredSegment>> out;
        out.reserve(keys.size());
        for (const auto& k : keys) {
            if (outer_.is_local_subject(k)) {
                const auto it = outer_.fetched_rows_.find(k);
                if (it != outer_.fetched_rows_.end() && it->second.row) {
                    if (!it->second.source_counted) {
                        outer_.base_.record_segment_fetch(direct_keys_.count(k) == 0);
                        it->second.source_counted = true;
                    }
                    out.push_back(it->second.row->stored);
                } else {
                    out.emplace_back(std::nullopt);
                }
            } else {
                if (!fallback_) {
                    fallback_ = open_fallback_();
                }
                auto single = fallback_->fetch(std::span<const record_v3::SegmentKey>(&k, 1));
                out.push_back(single.empty() ? std::optional<record_v3::StoredSegment>{} : std::move(single[0]));
            }
        }
        return out;
    }

private:
    const SeededSqliteV3LayoutSource&                          outer_;
    std::set<record_v3::SegmentKey>                            direct_keys_;
    std::optional<record_v3::SegmentKey>                       point_target_;
    bool                                                       peers_expanded_ = false;
    std::function<std::unique_ptr<record_v3::SegmentSource>()> open_fallback_;
    std::unique_ptr<record_v3::SegmentSource>                  fallback_;
};

SeededSqliteV3LayoutSource::SeededSqliteV3LayoutSource(sqlite3*            db,
                                                       SqliteLayoutSource& base,
                                                       std::string_view    owner_scope,
                                                       std::uint64_t       layout_serial,
                                                       bool                cache_segments,
                                                       const EmptyV2Cache* empty_v2_cache)
    : db_(db),
      base_(base),
      owner_scope_(owner_scope),
      layout_serial_(layout_serial),
      cache_segments_(cache_segments),
      empty_v2_cache_(empty_v2_cache) {
    if (empty_v2_cache_ != nullptr && base_.sql() != nullptr && empty_v2_cache_->sql() != nullptr) {
        require_compatible_sqlite_v3_statements(
            *base_.sql(), *empty_v2_cache_->sql(), "SeededSqliteV3LayoutSource");
    }
}

SeededSqliteV3LayoutSource::~SeededSqliteV3LayoutSource() = default;

void SeededSqliteV3LayoutSource::seed_lock_plan(const transition::PublicationLockPlan& lock_plan) {
    const auto&                        sql      = base_.sql();
    const std::optional<std::uint64_t> known_dv = (empty_v2_cache_ != nullptr) ? data_version() : std::nullopt;
    for (const auto& lid : lock_plan.lineage_ids) {
        const auto read = base_.read_lineage_by_id(owner_scope_, lid);
        note_owner_and_next(read.owner_ordinal, read.next_owner_ordinal);
        if (read.next_lineage_ordinal) {
            base_lineage_       = *read.next_lineage_ordinal;
            base_lineage_known_ = true;
        }
        lineage_by_id_[lid] = read.ordinal;
        if (read.ordinal) {
            if (read.owner_ordinal) lineage_owner_[*read.ordinal] = *read.owner_ordinal;
            lineage_id_by_ord_[*read.ordinal] = lid;
            lineage_refs_[*read.ordinal]      = read.ref;
            first_sequences_[memory_v3::StreamId{record_v3::StreamKind::Lineage, *read.ordinal}] =
                read.first_sequence;
            if (read.owner_ordinal && read.head_generation_ordinal && read.head_generation_locator) {
                generations_[GenKey{*read.owner_ordinal, *read.ordinal, *read.head_generation_ordinal}] =
                    read.head_generation_locator;
            }
        }
        lineage_routes_[lid] = route_lineage_stream(db_, *this, owner_scope_, lid, empty_v2_cache_, known_dv, sql);
    }

    for (const auto& rid : lock_plan.run_ids) {
        const auto read = base_.read_run_by_id(owner_scope_, rid);
        note_owner_and_next(read.owner_ordinal, read.next_owner_ordinal);
        if (read.next_run_ordinal) {
            base_run_       = *read.next_run_ordinal;
            base_run_known_ = true;
        }
        run_by_id_[rid] = read.ordinal;
        if (read.ordinal) {
            if (read.owner_ordinal) run_owner_[*read.ordinal] = *read.owner_ordinal;
            run_lineage_[*read.ordinal] = read.lineage_ordinal;
            run_refs_[*read.ordinal]    = read.ref;
            first_sequences_[memory_v3::StreamId{record_v3::StreamKind::Run, *read.ordinal}] = read.first_sequence;
            if (read.lineage_ordinal && read.lineage_id) {
                lineage_id_by_ord_[*read.lineage_ordinal] = *read.lineage_id;
                lineage_by_id_.try_emplace(*read.lineage_id, read.lineage_ordinal);
                if (read.owner_ordinal) {
                    lineage_owner_.try_emplace(*read.lineage_ordinal, *read.owner_ordinal);
                }
            }
        }
        run_routes_[rid] = route_run_stream(db_, *this, owner_scope_, rid, empty_v2_cache_, known_dv, sql);
    }

    const bool can_skip_absent = !base_.has_ref_read_observer();
    const bool v2_known_empty =
        empty_v2_cache_ != nullptr && known_dv.has_value() && empty_v2_cache_->all_v2_tables_empty(db_, known_dv);
    for (const auto& pid : lock_plan.relation_parent_ids) {
        if (can_skip_absent) {
            if (const auto run_it = run_by_id_.find(pid); run_it != run_by_id_.end() && !run_it->second.has_value()) {
                relation_routes_[pid] =
                    v2_known_empty ? SqliteStreamLayout::Absent
                                   : route_relation_stream(db_, *this, owner_scope_, pid, empty_v2_cache_, known_dv, sql);
                continue;
            }
        }
        const auto read = base_.read_relation_by_id(owner_scope_, pid);
        note_owner_and_next(read.owner_ordinal, read.next_owner_ordinal);
        if (read.next_run_ordinal) {
            base_run_       = *read.next_run_ordinal;
            base_run_known_ = true;
        }
        if (read.parent_run_ordinal) {
            run_by_id_.try_emplace(pid, read.parent_run_ordinal);
            if (read.owner_ordinal) run_owner_.try_emplace(*read.parent_run_ordinal, *read.owner_ordinal);
            relation_refs_[*read.parent_run_ordinal] = read.ref;
            first_sequences_[memory_v3::StreamId{record_v3::StreamKind::Relation, *read.parent_run_ordinal}] =
                read.first_sequence;
        } else {
            run_by_id_.try_emplace(pid, std::nullopt);
        }
        relation_routes_[pid] =
            route_relation_stream(db_, *this, owner_scope_, pid, empty_v2_cache_, known_dv, sql);
    }

    for (const auto& [pid, cid] : lock_plan.relation_rows) {
        if (can_skip_absent) {
            const auto p_it       = run_by_id_.find(pid);
            const auto c_it       = run_by_id_.find(cid);
            const bool pid_absent = (p_it != run_by_id_.end() && !p_it->second.has_value());
            const bool cid_absent = (c_it != run_by_id_.end() && !c_it->second.has_value());
            if (pid_absent || cid_absent) {
                if (relation_routes_.find(pid) == relation_routes_.end()) {
                    relation_routes_[pid] =
                        (pid_absent && v2_known_empty)
                            ? SqliteStreamLayout::Absent
                            : route_relation_stream(db_, *this, owner_scope_, pid, empty_v2_cache_, known_dv, sql);
                }
                continue;
            }
        }
        const auto read = base_.read_child_by_ids(owner_scope_, pid, cid);
        note_owner_and_next(read.owner_ordinal, read.next_owner_ordinal);
        if (read.next_run_ordinal) {
            base_run_       = *read.next_run_ordinal;
            base_run_known_ = true;
        }
        run_by_id_.try_emplace(pid, read.parent_run_ordinal);
        run_by_id_.try_emplace(cid, read.child_run_ordinal);
        if (read.owner_ordinal) {
            if (read.parent_run_ordinal) run_owner_.try_emplace(*read.parent_run_ordinal, *read.owner_ordinal);
            if (read.child_run_ordinal) run_owner_.try_emplace(*read.child_run_ordinal, *read.owner_ordinal);
            if (read.parent_run_ordinal && read.child_run_ordinal) {
                child_segments_[ChildKey{*read.owner_ordinal, *read.parent_run_ordinal, *read.child_run_ordinal}] =
                    read.child_segment;
            }
        }
        if (relation_routes_.find(pid) == relation_routes_.end()) {
            relation_routes_[pid] =
                route_relation_stream(db_, *this, owner_scope_, pid, empty_v2_cache_, known_dv, sql);
        }
    }
}

std::optional<SqliteStreamLayout> SeededSqliteV3LayoutSource::cached_run_route(
    std::string_view owner, std::string_view run_id) const {
    if (owner != owner_scope_) return std::nullopt;
    if (const auto it = run_routes_.find(run_id); it != run_routes_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<SqliteStreamLayout> SeededSqliteV3LayoutSource::cached_lineage_route(
    std::string_view owner, std::string_view lineage_id) const {
    if (owner != owner_scope_) return std::nullopt;
    if (const auto it = lineage_routes_.find(lineage_id); it != lineage_routes_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<SqliteStreamLayout> SeededSqliteV3LayoutSource::cached_relation_route(
    std::string_view owner, std::string_view parent_run_id) const {
    if (owner != owner_scope_) return std::nullopt;
    if (const auto it = relation_routes_.find(parent_run_id); it != relation_routes_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::optional<std::string> SeededSqliteV3LayoutSource::cached_lineage_id(std::uint64_t lineage_ordinal) const {
    if (const auto it = lineage_id_by_ord_.find(lineage_ordinal); it != lineage_id_by_ord_.end()) {
        return it->second;
    }
    return std::nullopt;
}

std::uint64_t SeededSqliteV3LayoutSource::serial() const noexcept {
    return layout_serial_;
}

bool SeededSqliteV3LayoutSource::has_external_writers() const noexcept {
    return base_.has_external_writers();
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::data_version() const {
    if (!data_version_known_) {
        data_version_       = base_.data_version();
        data_version_known_ = true;
    }
    return data_version_;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::find_owner(std::string_view owner_scope) const {
    if (owner_scope == owner_scope_) return ensure_owner_ordinal();
    return base_.find_owner(owner_scope);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::find_run(std::uint64_t owner, std::string_view run_id) const {
    if (is_provisional_owner(owner)) return std::nullopt;
    const auto owner_ord = ensure_owner_ordinal();
    if (owner_ord && owner == *owner_ord) {
        if (const auto it = run_by_id_.find(run_id); it != run_by_id_.end()) {
            return it->second;
        }
        for (const auto& [key, entry] : fetched_rows_) {
            (void)key;
            if (entry.row && entry.row->child_run_id && *entry.row->child_run_id == run_id) {
                return entry.row->columns.child_run_ordinal;
            }
        }
        const auto ord = base_.find_run(owner, run_id);
        run_by_id_.emplace(std::string(run_id), ord);
        if (ord) run_owner_.emplace(*ord, owner);
        return ord;
    }
    return base_.find_run(owner, run_id);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::find_lineage(
    std::uint64_t owner, std::string_view lineage_id) const {
    if (is_provisional_owner(owner)) return std::nullopt;
    const auto owner_ord = ensure_owner_ordinal();
    if (owner_ord && owner == *owner_ord) {
        if (const auto it = lineage_by_id_.find(lineage_id); it != lineage_by_id_.end()) {
            return it->second;
        }
        const auto ord = base_.find_lineage(owner, lineage_id);
        lineage_by_id_.emplace(std::string(lineage_id), ord);
        if (ord) lineage_owner_.emplace(*ord, owner);
        return ord;
    }
    return base_.find_lineage(owner, lineage_id);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::run_owner(std::uint64_t run_ordinal) const {
    if (is_provisional_run(run_ordinal)) return std::nullopt;
    if (const auto it = run_owner_.find(run_ordinal); it != run_owner_.end()) {
        return it->second;
    }
    if (owner_ordinal_known_ && owner_ordinal_) {
        for (const auto& [key, entry] : fetched_rows_) {
            (void)key;
            if (entry.row && entry.row->columns.child_run_ordinal == run_ordinal) {
                return *owner_ordinal_;
            }
        }
    }
    const auto owner = base_.run_owner(run_ordinal);
    if (owner) run_owner_.emplace(run_ordinal, *owner);
    return owner;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::lineage_owner(std::uint64_t lineage_ordinal) const {
    if (is_provisional_lineage(lineage_ordinal)) return std::nullopt;
    if (const auto it = lineage_owner_.find(lineage_ordinal); it != lineage_owner_.end()) {
        return it->second;
    }
    const auto owner = base_.lineage_owner(lineage_ordinal);
    if (owner) lineage_owner_.emplace(lineage_ordinal, *owner);
    return owner;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::run_lineage(std::uint64_t run_ordinal) const {
    if (is_provisional_run(run_ordinal)) return std::nullopt;
    if (const auto it = run_lineage_.find(run_ordinal); it != run_lineage_.end()) {
        return it->second;
    }
    const auto lin = base_.run_lineage(run_ordinal);
    run_lineage_.emplace(run_ordinal, lin);
    return lin;
}

bool SeededSqliteV3LayoutSource::has_owner(std::uint64_t owner_ordinal) const {
    if (is_provisional_owner(owner_ordinal)) return false;
    const auto owner_ord = ensure_owner_ordinal();
    if (owner_ord && owner_ordinal == *owner_ord) return true;
    return base_.has_owner(owner_ordinal);
}

std::uint64_t SeededSqliteV3LayoutSource::next_ordinal(memory_v3::OrdinalSpace space) const {
    switch (space) {
        case memory_v3::OrdinalSpace::Owner:
            return ensure_base_owner();
        case memory_v3::OrdinalSpace::Run:
            return ensure_base_run();
        case memory_v3::OrdinalSpace::Lineage:
            return ensure_base_lineage();
    }
    return base_.next_ordinal(space);
}

std::optional<memory_v3::RunRef> SeededSqliteV3LayoutSource::run_ref(std::uint64_t run_ordinal) const {
    if (is_provisional_run(run_ordinal)) return std::nullopt;
    if (const auto it = run_refs_.find(run_ordinal); it != run_refs_.end()) {
        return it->second;
    }
    const auto ref = base_.run_ref(run_ordinal);
    run_refs_.emplace(run_ordinal, ref);
    return ref;
}

std::optional<memory_v3::RelationRef> SeededSqliteV3LayoutSource::relation_ref(
    memory_v3::RelationSubject subject) const {
    if (is_provisional_run(subject.ordinal)) return std::nullopt;
    if (const auto it = relation_refs_.find(subject.ordinal); it != relation_refs_.end()) {
        return it->second;
    }
    const auto ref = base_.relation_ref(subject);
    relation_refs_.emplace(subject.ordinal, ref);
    return ref;
}

std::optional<memory_v3::LineageRef> SeededSqliteV3LayoutSource::lineage_ref(std::uint64_t lineage_ordinal) const {
    if (is_provisional_lineage(lineage_ordinal)) return std::nullopt;
    if (const auto it = lineage_refs_.find(lineage_ordinal); it != lineage_refs_.end()) {
        return it->second;
    }
    const auto ref = base_.lineage_ref(lineage_ordinal);
    lineage_refs_.emplace(lineage_ordinal, ref);
    return ref;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::effect_id_segment(
    std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest) const {
    if (is_provisional_owner(owner) || is_provisional_run(run)) return std::nullopt;
    return base_.effect_id_segment(owner, run, effect_id_digest);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::capsule_segment(
    std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const {
    if (is_provisional_owner(owner) || is_provisional_run(source_run)) return std::nullopt;
    return base_.capsule_segment(owner, source_run, lineage_head_digest);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::synthesis_head_segment(
    std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const {
    if (is_provisional_owner(owner) || is_provisional_run(run)) return std::nullopt;
    return base_.synthesis_head_segment(owner, run, head_id_digest);
}

std::optional<memory_v3::GenerationLocator> SeededSqliteV3LayoutSource::generation(
    std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const {
    if (is_provisional_owner(owner) || is_provisional_lineage(lineage)) return std::nullopt;
    const GenKey key{owner, lineage, generation_ordinal};
    if (const auto it = generations_.find(key); it != generations_.end()) {
        return it->second;
    }
    const auto loc = base_.generation(owner, lineage, generation_ordinal);
    generations_.emplace(key, loc);
    return loc;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::child_segment(
    std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run) const {
    if (is_provisional_owner(owner) || is_provisional_run(parent.ordinal) || is_provisional_run(child_run)) {
        return std::nullopt;
    }
    const ChildKey key{owner, parent.ordinal, child_run};
    if (const auto it = child_segments_.find(key); it != child_segments_.end()) {
        return it->second;
    }
    const auto seq = base_.child_segment(owner, parent, child_run);
    child_segments_.emplace(key, seq);
    return seq;
}

bool SeededSqliteV3LayoutSource::has_child_row(std::uint64_t              owner,
                                               memory_v3::RelationSubject parent,
                                               std::uint64_t              child_run,
                                               std::uint64_t              relation_segment_sequence) const {
    if (is_provisional_owner(owner) || is_provisional_run(parent.ordinal) || is_provisional_run(child_run)) {
        return false;
    }
    if (cache_segments_ && owner_ordinal_ && owner == *owner_ordinal_) {
        const record_v3::SegmentKey key{record_v3::StreamKind::Relation, parent.ordinal, relation_segment_sequence};
        if (const auto it = fetched_rows_.find(key); it != fetched_rows_.end()) {
            if (it->second.row && it->second.row->columns.child_run_ordinal == child_run) {
                return it->second.row->has_child_row;
            }
        }
    }
    return base_.has_child_row(owner, parent, child_run, relation_segment_sequence);
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> SeededSqliteV3LayoutSource::children_of(
    std::uint64_t owner, memory_v3::RelationSubject parent) const {
    if (is_provisional_owner(owner) || is_provisional_run(parent.ordinal)) return {};
    return base_.children_of(owner, parent);
}

std::optional<memory_v3::StoredSegmentColumns> SeededSqliteV3LayoutSource::segment_columns(
    const record_v3::SegmentKey& key) const {
    if (key.sequence == 0 || is_provisional_subject(key.kind, key.subject)) return std::nullopt;
    if (cache_segments_ && is_local_subject(key)) {
        ensure_local_fetched(std::span<const record_v3::SegmentKey>(&key, 1));
        const auto it = fetched_rows_.find(key);
        if (it == fetched_rows_.end() || !it->second.row) return std::nullopt;
        return it->second.row->columns;
    }
    return base_.segment_columns(key);
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::first_sequence(
    record_v3::StreamKind kind, std::uint64_t subject) const {
    if (is_provisional_subject(kind, subject)) return std::nullopt;
    const memory_v3::StreamId id{kind, subject};
    if (const auto it = first_sequences_.find(id); it != first_sequences_.end()) {
        return it->second;
    }
    const auto first = base_.first_sequence(kind, subject);
    first_sequences_.emplace(id, first);
    return first;
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::head_sequence(
    record_v3::StreamKind kind, std::uint64_t subject) const {
    switch (kind) {
        case record_v3::StreamKind::Run: {
            const auto ref = run_ref(subject);
            return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Relation: {
            const auto ref = relation_ref(memory_v3::RelationSubject{subject});
            return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Lineage: {
            const auto ref = lineage_ref(subject);
            return ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::CoreThread:
            break;
    }
    return base_.head_sequence(kind, subject);
}

std::optional<record_v3::StreamHead> SeededSqliteV3LayoutSource::head(
    record_v3::StreamKind kind, std::uint64_t subject) const {
    const auto seq = head_sequence(kind, subject);
    if (!seq) return std::nullopt;
    const record_v3::SegmentKey key{kind, subject, *seq};
    if (cache_segments_ && is_local_subject(key)) {
        ensure_local_fetched(std::span<const record_v3::SegmentKey>(&key, 1));
        const auto it = fetched_rows_.find(key);
        if (it == fetched_rows_.end() || !it->second.row) {
            throw std::logic_error("a stream's ref names a segment the stream does not hold");
        }
        return record_v3::StreamHead{*seq, record_v3::decode_segment_header(it->second.row->stored.segment.header)};
    }
    const auto hdr = base_.segment_header(key);
    if (!hdr) {
        throw std::logic_error("a stream's ref names a segment the stream does not hold");
    }
    return record_v3::StreamHead{*seq, *hdr};
}

std::unique_ptr<record_v3::SegmentSource> SeededSqliteV3LayoutSource::open_write_source(
    std::span<const memory_v3::StreamId> streams) const {
    if (!cache_segments_) {
        return base_.open_write_source(streams);
    }
    std::set<record_v3::SegmentKey> direct_keys;
    for (const auto& s : streams) {
        if (const auto seq = head_sequence(s.kind, s.subject)) {
            direct_keys.emplace(s.kind, s.subject, *seq);
        }
    }
    std::vector<memory_v3::StreamId> fallback_streams(streams.begin(), streams.end());
    return std::make_unique<CachedSource>(
        *this, std::move(direct_keys),
        [this, fallback_streams = std::move(fallback_streams)] {
            return base_.open_write_source(fallback_streams);
        });
}

std::unique_ptr<record_v3::SegmentSource> SeededSqliteV3LayoutSource::open_point_read_source(
    const record_v3::SegmentKey& target) const {
    if (!cache_segments_) {
        return base_.open_point_read_source(target);
    }
    std::set<record_v3::SegmentKey> direct_keys;
    direct_keys.insert(target);
    return std::make_unique<CachedSource>(
        *this, std::move(direct_keys), target,
        [this, target] { return base_.open_point_read_source(target); });
}

std::unique_ptr<record_v3::SegmentSource> SeededSqliteV3LayoutSource::open_replay_source(
    memory_v3::StreamId stream) const {
    return base_.open_replay_source(stream);
}

std::optional<memory_v3::ReencodedStreamInfo> SeededSqliteV3LayoutSource::reencoded_stream_info(
    memory_v3::StreamId stream) const {
    if (is_provisional_subject(stream.kind, stream.subject)) return std::nullopt;
    if (const auto it = reencoded_streams_.find(stream); it != reencoded_streams_.end()) {
        return it->second;
    }
    return reencoded_streams_.emplace(stream, base_.reencoded_stream_info(stream)).first->second;
}

std::optional<memory_v3::SharedBlobRow> SeededSqliteV3LayoutSource::find_shared_blob(std::uint64_t    owner_ordinal,
                                                                                   std::string_view digest) const {
    if (is_provisional_owner(owner_ordinal)) {
        return std::nullopt;
    }
    return base_.find_shared_blob(owner_ordinal, digest);
}

bool SeededSqliteV3LayoutSource::has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                                     record_v3::StreamKind src_stream_kind,
                                                     std::uint64_t       src_subject_ordinal,
                                                     std::uint64_t       src_sequence,
                                                     std::string_view    blob_digest) const {
    if (is_provisional_owner(owner_ordinal) || is_provisional_subject(src_stream_kind, src_subject_ordinal)) {
        return false;
    }
    return base_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest);
}

void SeededSqliteV3LayoutSource::note_owner_and_next(std::optional<std::uint64_t> owner_ord,
                                                     std::optional<std::uint64_t> next_owner) const noexcept {
    if (!owner_ordinal_known_) {
        owner_ordinal_       = owner_ord;
        owner_ordinal_known_ = true;
    } else if (!owner_ordinal_ && owner_ord) {
        owner_ordinal_ = owner_ord;
    }
    if (next_owner && !base_owner_known_) {
        base_owner_       = *next_owner;
        base_owner_known_ = true;
    }
}

std::optional<std::uint64_t> SeededSqliteV3LayoutSource::ensure_owner_ordinal() const {
    if (!owner_ordinal_known_) {
        owner_ordinal_       = base_.find_owner(owner_scope_);
        owner_ordinal_known_ = true;
    }
    return owner_ordinal_;
}

std::uint64_t SeededSqliteV3LayoutSource::ensure_base_owner() const {
    if (!base_owner_known_) {
        base_owner_       = base_.next_ordinal(memory_v3::OrdinalSpace::Owner);
        base_owner_known_ = true;
    }
    return base_owner_;
}

std::uint64_t SeededSqliteV3LayoutSource::ensure_base_run() const {
    if (!base_run_known_) {
        base_run_       = base_.next_ordinal(memory_v3::OrdinalSpace::Run);
        base_run_known_ = true;
    }
    return base_run_;
}

std::uint64_t SeededSqliteV3LayoutSource::ensure_base_lineage() const {
    if (!base_lineage_known_) {
        base_lineage_       = base_.next_ordinal(memory_v3::OrdinalSpace::Lineage);
        base_lineage_known_ = true;
    }
    return base_lineage_;
}

bool SeededSqliteV3LayoutSource::is_local_subject(const record_v3::SegmentKey& key) const {
    const auto owner_ord = ensure_owner_ordinal();
    if (!owner_ord) return false;
    const auto subj_owner = (key.kind == record_v3::StreamKind::Lineage)
                                ? lineage_owner(key.subject)
                                : run_owner(key.subject);
    return subj_owner && *subj_owner == *owner_ord;
}

void SeededSqliteV3LayoutSource::ensure_local_fetched(std::span<const record_v3::SegmentKey> keys) const {
    if (keys.empty()) return;
    const auto owner_ord = ensure_owner_ordinal();
    if (!owner_ord) return;
    std::vector<record_v3::SegmentKey> missing;
    missing.reserve(keys.size());
    for (const auto& k : keys) {
        if (fetched_rows_.find(k) == fetched_rows_.end() &&
            std::find(missing.begin(), missing.end(), k) == missing.end()) {
            missing.push_back(k);
        }
    }
    if (missing.empty()) return;
    if (!fetcher_) {
        fetcher_.emplace(db_, static_cast<std::int64_t>(*owner_ord), base_.sql());
    }
    auto rows = fetcher_->fetch(missing);
    for (std::size_t i = 0; i < missing.size(); ++i) {
        CachedSegmentEntry entry;
        if (i < rows.size()) entry.row = std::move(rows[i]);
        fetched_rows_.emplace(missing[i], std::move(entry));
    }
}

bool SeededSqliteV3LayoutSource::is_provisional_owner(std::uint64_t owner) const noexcept {
    if (owner == 0) return true;
    if (owner_ordinal_known_ && owner_ordinal_ && owner == *owner_ordinal_) return false;
    return base_owner_known_ && owner >= base_owner_;
}

bool SeededSqliteV3LayoutSource::is_provisional_run(std::uint64_t run) const noexcept {
    if (run == 0) return true;
    if (run_owner_.find(run) != run_owner_.end()) return false;
    return base_run_known_ && run >= base_run_;
}

bool SeededSqliteV3LayoutSource::is_provisional_lineage(std::uint64_t lineage) const noexcept {
    if (lineage == 0) return true;
    if (lineage_owner_.find(lineage) != lineage_owner_.end()) return false;
    return base_lineage_known_ && lineage >= base_lineage_;
}

bool SeededSqliteV3LayoutSource::is_provisional_subject(record_v3::StreamKind kind,
                                                        std::uint64_t         subject) const noexcept {
    if (kind == record_v3::StreamKind::Lineage) return is_provisional_lineage(subject);
    return is_provisional_run(subject);
}

}  // namespace neograph::program::detail::sqlite_v3

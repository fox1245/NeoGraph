#pragma once

#include "memory_v3_layout.h"
#include "publication_plan.h"
#include "sqlite_v3_api.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_source.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

struct sqlite3;

namespace neograph::program::detail::sqlite_v3 {

/// Captures ordered transaction-scoped ref reads and serves them without re-reading SQLite refs.
class NEOGRAPH_SQLITE_V3_API SeededSqliteV3LayoutSource final : public memory_v3::V3LayoutSource,
                                                               public SqliteStreamRouteCache {
public:
    SeededSqliteV3LayoutSource(sqlite3*            db,
                               SqliteLayoutSource& base,
                               std::string_view    owner_scope,
                               std::uint64_t       layout_serial  = 0,
                               bool                cache_segments = true,
                               const EmptyV2Cache* empty_v2_cache = nullptr);
    ~SeededSqliteV3LayoutSource() override;

    SeededSqliteV3LayoutSource(const SeededSqliteV3LayoutSource&)            = delete;
    SeededSqliteV3LayoutSource& operator=(const SeededSqliteV3LayoutSource&) = delete;

    void seed_lock_plan(const transition::PublicationLockPlan& lock_plan);

    [[nodiscard]] std::optional<SqliteStreamLayout> cached_run_route(
        std::string_view owner, std::string_view run_id) const override;
    [[nodiscard]] std::optional<SqliteStreamLayout> cached_lineage_route(
        std::string_view owner, std::string_view lineage_id) const override;
    [[nodiscard]] std::optional<SqliteStreamLayout> cached_relation_route(
        std::string_view owner, std::string_view parent_run_id) const override;
    [[nodiscard]] std::optional<std::string> cached_lineage_id(std::uint64_t lineage_ordinal) const override;

    [[nodiscard]] std::uint64_t                serial() const noexcept override;
    [[nodiscard]] bool                         has_external_writers() const noexcept override;
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override;

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t    owner,
                                                        std::string_view run_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t    owner,
                                                            std::string_view lineage_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override;
    [[nodiscard]] bool                         has_owner(std::uint64_t owner_ordinal) const override;
    [[nodiscard]] std::uint64_t                next_ordinal(memory_v3::OrdinalSpace space) const override;

    [[nodiscard]] std::optional<memory_v3::RunRef>      run_ref(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(memory_v3::RelationSubject subject) const override;
    [[nodiscard]] std::optional<memory_v3::LineageRef>  lineage_ref(std::uint64_t lineage_ordinal) const override;

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(
        std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override;
    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> child_segment(
        std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run) const override;
    [[nodiscard]] bool has_child_row(std::uint64_t                owner,
                                     memory_v3::RelationSubject   parent,
                                     std::uint64_t                child_run,
                                     std::uint64_t                relation_segment_sequence) const override;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, memory_v3::RelationSubject parent) const override;

    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey& key) const override;
    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t         subject) const override;
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t         subject) const override;
    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t         subject) const override;

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId> streams) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey& target) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_replay_source(
        memory_v3::StreamId stream) const override;
    [[nodiscard]] std::optional<memory_v3::ReencodedStreamInfo> reencoded_stream_info(
        memory_v3::StreamId stream) const override;
    [[nodiscard]] std::optional<memory_v3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                           std::string_view digest) const override;
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                             record_v3::StreamKind src_stream_kind,
                                             std::uint64_t       src_subject_ordinal,
                                             std::uint64_t       src_sequence,
                                             std::string_view    blob_digest) const override;

private:
    class CachedSource;
    friend class CachedSource;

    using ChildKey = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;
    using GenKey   = std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>;

    struct CachedSegmentEntry {
        std::optional<FetchedSegmentRow> row;
        bool                             source_counted = false;
    };

    void note_owner_and_next(std::optional<std::uint64_t> owner_ord,
                             std::optional<std::uint64_t> next_owner) const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> ensure_owner_ordinal() const;
    [[nodiscard]] std::uint64_t                ensure_base_owner() const;
    [[nodiscard]] std::uint64_t                ensure_base_run() const;
    [[nodiscard]] std::uint64_t                ensure_base_lineage() const;
    [[nodiscard]] bool                         is_local_subject(const record_v3::SegmentKey& key) const;
    void                                       ensure_local_fetched(std::span<const record_v3::SegmentKey> keys) const;
    [[nodiscard]] bool                         is_provisional_owner(std::uint64_t owner) const noexcept;
    [[nodiscard]] bool                         is_provisional_run(std::uint64_t run) const noexcept;
    [[nodiscard]] bool                         is_provisional_lineage(std::uint64_t lineage) const noexcept;
    [[nodiscard]] bool                         is_provisional_subject(record_v3::StreamKind kind,
                                                                      std::uint64_t         subject) const noexcept;

    sqlite3*                           db_ = nullptr;
    SqliteLayoutSource&                base_;
    std::string                        owner_scope_;
    std::uint64_t                      layout_serial_        = 0;
    bool                               cache_segments_       = true;
    const EmptyV2Cache*                empty_v2_cache_       = nullptr;
    mutable bool                       data_version_known_   = false;
    mutable std::optional<std::uint64_t> data_version_;
    mutable std::optional<std::uint64_t> owner_ordinal_;
    mutable bool                       owner_ordinal_known_  = false;
    mutable std::uint64_t              base_owner_           = 1;
    mutable std::uint64_t              base_run_             = 1;
    mutable std::uint64_t              base_lineage_         = 1;
    mutable bool                       base_owner_known_     = false;
    mutable bool                       base_run_known_       = false;
    mutable bool                       base_lineage_known_   = false;

    mutable std::map<std::string, std::optional<std::uint64_t>, std::less<>>         lineage_by_id_;
    mutable std::map<std::string, std::optional<std::uint64_t>, std::less<>>         run_by_id_;
    mutable std::map<std::string, SqliteStreamLayout, std::less<>>                   lineage_routes_;
    mutable std::map<std::string, SqliteStreamLayout, std::less<>>                   run_routes_;
    mutable std::map<std::string, SqliteStreamLayout, std::less<>>                   relation_routes_;
    mutable std::unordered_map<std::uint64_t, std::string>                           lineage_id_by_ord_;
    mutable std::unordered_map<std::uint64_t, std::uint64_t>                         lineage_owner_;
    mutable std::unordered_map<std::uint64_t, std::uint64_t>                         run_owner_;
    mutable std::unordered_map<std::uint64_t, std::optional<std::uint64_t>>          run_lineage_;
    mutable std::unordered_map<std::uint64_t, std::optional<memory_v3::LineageRef>>  lineage_refs_;
    mutable std::unordered_map<std::uint64_t, std::optional<memory_v3::RunRef>>      run_refs_;
    mutable std::unordered_map<std::uint64_t, std::optional<memory_v3::RelationRef>> relation_refs_;
    mutable std::map<memory_v3::StreamId, std::optional<std::uint64_t>>              first_sequences_;
    mutable std::map<memory_v3::StreamId, std::optional<memory_v3::ReencodedStreamInfo>> reencoded_streams_;
    mutable std::map<ChildKey, std::optional<std::uint64_t>>                         child_segments_;
    mutable std::map<GenKey, std::optional<memory_v3::GenerationLocator>>            generations_;
    mutable std::optional<SqliteColumnSegmentFetcher>                                fetcher_;
    mutable std::map<record_v3::SegmentKey, CachedSegmentEntry>                      fetched_rows_;
};

}  // namespace neograph::program::detail::sqlite_v3

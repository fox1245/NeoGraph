#pragma once

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "sqlite_v3_api.h"
#include "sqlite_v3_sql.h"

#include <atomic>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace neograph::program::detail::sqlite_v3 {

/// Caches whether all three legacy v2 head tables are empty at the current `PRAGMA main.data_version`.
/// Invalidated automatically across connections by `data_version` changes and explicitly on same-connection v2 writes.
class NEOGRAPH_SQLITE_V3_API EmptyV2Cache final {
public:
    class ScopedV2Write final {
    public:
        explicit ScopedV2Write(EmptyV2Cache& cache) noexcept : cache_(&cache) { cache_->begin_v2_write(); }
        ~ScopedV2Write() {
            if (cache_ != nullptr) cache_->end_v2_write();
        }
        ScopedV2Write(const ScopedV2Write&)            = delete;
        ScopedV2Write& operator=(const ScopedV2Write&) = delete;

    private:
        EmptyV2Cache* cache_ = nullptr;
    };

    explicit EmptyV2Cache(std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());
    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept { return sql_; }

    [[nodiscard]] bool all_v2_tables_empty(sqlite3* db, std::optional<std::uint64_t> data_version) const;
    void               refresh(sqlite3* db, std::optional<std::uint64_t> known_data_version = std::nullopt) const;
    void               warm_statement(sqlite3* db) const;
    void               begin_v2_write() noexcept;
    void               end_v2_write() noexcept;
    void               invalidate(std::uint64_t min_valid_dv = 0) noexcept;

private:
    std::shared_ptr<const SqliteV3Statements> sql_;
    mutable std::mutex                   mutex_;
    mutable std::optional<std::uint64_t> cached_dv_;
    mutable bool                         cached_empty_     = false;
    mutable std::uint64_t                generation_       = 0;
    mutable std::uint64_t                active_v2_writes_ = 0;
    mutable std::uint64_t                min_valid_dv_     = 0;
};

/// Reads persisted v3 segments across run, lineage, and relation segment tables in one prepared
/// SQL statement per non-empty fetch call.
class NEOGRAPH_SQLITE_V3_API SqliteSegmentSource final : public record_v3::SegmentSource {
public:
    SqliteSegmentSource(sqlite3*                                  db,
                        std::int64_t                              owner_ordinal,
                        std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());
    ~SqliteSegmentSource() override;
    SqliteSegmentSource(const SqliteSegmentSource&) = delete;
    SqliteSegmentSource& operator=(const SqliteSegmentSource&) = delete;

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override;
    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t           subject) const override;

private:
    sqlite3*                                               db_            = nullptr;
    std::int64_t                                           owner_ordinal_ = 0;
    std::shared_ptr<const SqliteV3Statements>              sql_;
    mutable std::map<memory_v3::StreamId, std::uint64_t>   first_sequences_;
};

struct FetchedSegmentRow {
    record_v3::StoredSegment        stored;
    memory_v3::StoredSegmentColumns columns;
    std::optional<std::string>      child_run_id;
    bool                            has_child_row = false;
};

/// Reads persisted v3 segments together with their auxiliary metadata columns in one prepared
/// SQL statement per non-empty fetch call.
class NEOGRAPH_SQLITE_V3_API SqliteColumnSegmentFetcher final {
public:
    SqliteColumnSegmentFetcher(sqlite3*                                  db,
                               std::int64_t                              owner_ordinal,
                               std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());
    ~SqliteColumnSegmentFetcher();
    SqliteColumnSegmentFetcher(const SqliteColumnSegmentFetcher&)            = delete;
    SqliteColumnSegmentFetcher& operator=(const SqliteColumnSegmentFetcher&) = delete;

    std::vector<std::optional<FetchedSegmentRow>> fetch(
        std::span<const record_v3::SegmentKey> keys);

private:
    sqlite3*                                  db_            = nullptr;
    std::int64_t                              owner_ordinal_ = 0;
    std::shared_ptr<const SqliteV3Statements> sql_;
};

/// Read-only view of SQLite v3 ordinal, ref, segment, and index tables implementing `V3LayoutSource`.
class NEOGRAPH_SQLITE_V3_API SqliteLayoutSource final : public memory_v3::V3LayoutSource {
public:
    enum class RefReadKind : std::uint8_t {
        Lineage,
        Run,
        RelationParent,
        RelationRow,
    };

    struct RefReadObservation {
        RefReadKind                  kind = RefReadKind::Run;
        std::string                  owner_scope;
        std::string                  key;
        std::string                  secondary_key;
        std::optional<std::uint64_t> sequence;
        std::optional<std::uint64_t> fence;
        std::string                  head_id;
        bool                         in_transaction = false;
    };

    /// Called right after a ref row is read, on the reading thread, inside the read's statement sequence (and, for the
    /// SQLite store, while the store holds its lock and the call's transaction). It must not call into the store that
    /// read the ref; the SQLite store refuses such a call (`SqliteV3ErrorReason::ReentrantStoreCall`). It may use
    /// other connections.
    using RefReadObserver = std::function<void(const RefReadObservation&)>;

    struct LineageByIdRead {
        std::optional<std::uint64_t>                owner_ordinal;
        std::optional<std::uint64_t>                ordinal;
        std::optional<memory_v3::LineageRef>        ref;
        std::optional<std::uint64_t>                first_sequence;
        std::optional<std::uint64_t>                head_generation_ordinal;
        std::optional<memory_v3::GenerationLocator> head_generation_locator;
        std::optional<std::uint64_t>                next_owner_ordinal;
        std::optional<std::uint64_t>                next_lineage_ordinal;
    };

    struct RunByIdRead {
        std::optional<std::uint64_t>     owner_ordinal;
        std::optional<std::uint64_t>     ordinal;
        std::optional<std::uint64_t>     lineage_ordinal;
        std::optional<std::string>       lineage_id;
        std::optional<memory_v3::RunRef> ref;
        std::optional<std::uint64_t>     first_sequence;
        std::optional<std::uint64_t>     next_owner_ordinal;
        std::optional<std::uint64_t>     next_run_ordinal;
    };

    struct RelationByIdRead {
        std::optional<std::uint64_t>          owner_ordinal;
        std::optional<std::uint64_t>          parent_run_ordinal;
        std::optional<memory_v3::RelationRef> ref;
        std::optional<std::uint64_t>          first_sequence;
        std::optional<std::uint64_t>          next_owner_ordinal;
        std::optional<std::uint64_t>          next_run_ordinal;
    };

    struct ChildByIdsRead {
        std::optional<std::uint64_t> owner_ordinal;
        std::optional<std::uint64_t> parent_run_ordinal;
        std::optional<std::uint64_t> child_run_ordinal;
        std::optional<std::uint64_t> child_segment;
        std::optional<std::uint64_t> next_owner_ordinal;
        std::optional<std::uint64_t> next_run_ordinal;
    };

    struct RoutedRunHeadRead {
        bool                                        has_v2 = false;
        bool                                        lineage_has_v2 = false;
        std::optional<std::uint64_t>                owner_ordinal;
        std::optional<std::uint64_t>                run_ordinal;
        std::optional<std::uint64_t>                lineage_ordinal;
        std::optional<std::string>                  lineage_id;
        std::optional<memory_v3::RunRef>            ref;
        std::optional<std::uint64_t>                first_sequence;
        std::optional<memory_v3::LineageRef>        lineage_ref;
        std::optional<std::uint64_t>                lineage_first_sequence;
        std::optional<std::uint64_t>                head_generation_ordinal;
        std::optional<memory_v3::GenerationLocator> head_generation_locator;
    };

    struct RoutedLineageHeadRead {
        bool                                        has_v2 = false;
        std::optional<std::uint64_t>                owner_ordinal;
        std::optional<std::uint64_t>                lineage_ordinal;
        std::optional<memory_v3::LineageRef>        ref;
        std::optional<std::uint64_t>                first_sequence;
        std::optional<std::uint64_t>                head_generation_ordinal;
        std::optional<memory_v3::GenerationLocator> head_generation_locator;
    };

    struct RoutedRelationHeadRead {
        bool                                  has_v2 = false;
        std::optional<std::uint64_t>          owner_ordinal;
        std::optional<std::uint64_t>          parent_run_ordinal;
        std::optional<memory_v3::RelationRef> ref;
        std::optional<std::uint64_t>          first_sequence;
    };

    explicit SqliteLayoutSource(sqlite3*                                  db,
                                std::uint64_t                             layout_serial = 0,
                                std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());
    ~SqliteLayoutSource() override;
    SqliteLayoutSource(const SqliteLayoutSource&) = delete;
    SqliteLayoutSource& operator=(const SqliteLayoutSource&) = delete;

    [[nodiscard]] sqlite3*                                  db() const noexcept { return db_; }
    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept { return sql_; }
    void                   record_segment_fetch(bool is_frame_segment) const noexcept;

    void set_ref_read_observer(RefReadObserver observer);
    void clear_ref_read_observer() noexcept;
    bool set_ref_read_observer_enabled(bool enabled) noexcept;
    [[nodiscard]] bool has_ref_read_observer() const noexcept { return has_active_ref_read_observer(); }

    using DataVersionTransform = std::function<std::optional<std::uint64_t>(std::uint64_t raw_data_version)>;
    void set_data_version_transform(DataVersionTransform transform);

    [[nodiscard]] std::uint64_t fetched_segment_count() const noexcept;
    [[nodiscard]] std::uint64_t fetched_frame_segment_count() const noexcept;
    void                        reset_segment_fetch_stats() noexcept;
    void                        set_data_version_unavailable(bool unavailable) noexcept;
    [[nodiscard]] bool          data_version_unavailable() const noexcept;
    void                        invalidate_reencoded_cache() noexcept;

    [[nodiscard]] LineageByIdRead        read_lineage_by_id(std::string_view owner_scope, std::string_view lineage_id) const;
    [[nodiscard]] RunByIdRead            read_run_by_id(std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] RelationByIdRead       read_relation_by_id(std::string_view owner_scope,
                                                             std::string_view parent_run_id) const;
    [[nodiscard]] ChildByIdsRead         read_child_by_ids(std::string_view owner_scope,
                                                           std::string_view parent_run_id,
                                                           std::string_view child_run_id) const;
    [[nodiscard]] std::optional<std::uint64_t> read_child_segment_by_ids(std::string_view owner_scope,
                                                                           std::string_view parent_run_id,
                                                                           std::string_view child_run_id) const;
    [[nodiscard]] RoutedRunHeadRead      read_routed_run_head(std::string_view owner_scope,
                                                              std::string_view run_id) const;
    [[nodiscard]] RoutedLineageHeadRead  read_routed_lineage_head(std::string_view owner_scope,
                                                                  std::string_view lineage_id) const;
    [[nodiscard]] RoutedRelationHeadRead read_routed_relation_head(std::string_view owner_scope,
                                                                   std::string_view parent_run_id) const;
    [[nodiscard]] std::optional<record_v3::SegmentHeader> segment_header(const record_v3::SegmentKey& key) const;

    [[nodiscard]] std::uint64_t                serial() const noexcept override;
    [[nodiscard]] bool                         has_external_writers() const noexcept override;
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override;

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override;
    [[nodiscard]] bool                         has_owner(std::uint64_t owner_ordinal) const override;
    [[nodiscard]] std::uint64_t                next_ordinal(memory_v3::OrdinalSpace space) const override;

    [[nodiscard]] std::optional<memory_v3::RunRef>      run_ref(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(memory_v3::RelationSubject subject) const override;
    [[nodiscard]] std::optional<memory_v3::LineageRef>  lineage_ref(std::uint64_t lineage_ordinal) const override;

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override;
    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner,
                                                             memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override;
    [[nodiscard]] bool has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent,
                                     std::uint64_t child_run, std::uint64_t relation_segment_sequence) const override;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, memory_v3::RelationSubject parent) const override;

    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey& key) const override;
    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t subject) const override;
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override;
    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t subject) const override;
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
    [[nodiscard]] bool has_active_ref_read_observer() const noexcept;
    void               emit_ref_read(RefReadObservation observation) const;

    sqlite3*                                  db_            = nullptr;
    std::uint64_t                             layout_serial_ = 0;
    std::shared_ptr<const SqliteV3Statements> sql_;
    mutable std::mutex                        observer_mutex_;
    RefReadObserver                    ref_read_observer_;
    bool                               observer_enabled_ = true;
    mutable std::atomic<std::uint64_t> fetched_segments_{0};
    mutable std::atomic<std::uint64_t> fetched_frame_segments_{0};
    std::atomic<bool>                  data_version_unavailable_{false};
    DataVersionTransform               data_version_transform_;
    mutable std::mutex                 reencoded_cache_mutex_;
    mutable int                        has_any_reencoded_{-1};
    mutable std::optional<std::uint64_t> has_any_reencoded_dv_;
};

struct SqliteStageState {
    sqlite3*                                                     db            = nullptr;
    std::uint64_t                                                layout_serial = 0;
    bool                                                         committed     = false;
    memory_v3::V3StageState                                      staged;
    std::vector<std::shared_ptr<const memory_v3::CommitAction>>  after_commit;
};

/// Stages provisional ordinals, segments, index rows, ref moves, and read expectations for one
/// SQLite v3 write transaction before validation and commit.
class NEOGRAPH_SQLITE_V3_API SqliteStage final : public memory_v3::V3Stage {
public:
    explicit SqliteStage(sqlite3*                                  db,
                         std::uint64_t                             layout_serial = 0,
                         std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements());
    SqliteStage(sqlite3*                                  db,
                const memory_v3::V3LayoutSource&          layout,
                std::uint64_t                             layout_serial = 0,
                std::shared_ptr<const SqliteV3Statements> sql           = {});
    ~SqliteStage() override;
    SqliteStage(const SqliteStage&) = delete;
    SqliteStage& operator=(const SqliteStage&) = delete;

    std::uint64_t              owner_ordinal(std::string_view owner_scope) override;
    std::uint64_t              run_ordinal(std::uint64_t owner, std::string_view run_id) override;
    std::uint64_t              lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) override;
    memory_v3::RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                                std::optional<std::string_view> logical_run_id) override;

    void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) override;
    void append_segment(const record_v3::SegmentKey& key, record_v3::Segment segment,
                        memory_v3::SegmentColumns columns = {}) override;

    void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                       std::uint64_t run_segment_sequence) override;
    void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                     std::uint64_t run_segment_sequence) override;
    void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                            std::uint64_t run_segment_sequence) override;
    void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                        const memory_v3::GenerationLocator& locator) override;
    void add_child(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                   std::uint64_t relation_segment_sequence) override;
    void add_segment_edge(const memory_v3::SegmentEdge& edge) override;
    void upsert_shared_blob(const memory_v3::SharedBlobRow& blob) override;
    void add_segment_blob_edge(const memory_v3::SegmentBlobEdge& edge) override;

    void move_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected,
                      memory_v3::RunRef next) override;
    void move_relation_ref(memory_v3::RelationSubject subject, std::optional<memory_v3::RefTuple> expected,
                           memory_v3::RelationRef next) override;
    void move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected,
                          memory_v3::LineageRef next) override;

    void expect_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected) override;
    void expect_relation_ref(memory_v3::RelationSubject subject,
                             std::optional<memory_v3::RefTuple> expected) override;
    void expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected) override;

    void after_commit(std::shared_ptr<const memory_v3::CommitAction> action) override;
    [[nodiscard]] std::uint64_t layout_serial() const noexcept override;

    [[nodiscard]] sqlite3*                                         db() const noexcept;
    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept;
    [[nodiscard]] bool                                             committed() const noexcept;
    [[nodiscard]] const SqliteStageState&  state() const noexcept;
    [[nodiscard]] memory_v3::StageVerdict  check() const;
    void                                   mark_committed() noexcept;
    void                                   complete_commit();

private:
    void require_open() const;
    void ensure_base_ordinal(memory_v3::OrdinalSpace space);

    SqliteStageState                          state_;
    const memory_v3::V3LayoutSource*          layout_ = nullptr;
    std::shared_ptr<const SqliteV3Statements> sql_;
    bool                             base_owner_initialized_   = true;
    bool                             base_run_initialized_     = true;
    bool                             base_lineage_initialized_ = true;
};

/// Restores and interns v3 codec profiles in the SQLite `codec_profile` table and supplies `V3CodecEnv`.
class NEOGRAPH_SQLITE_V3_API SqliteV3Codec final {
public:
    struct ProfileStateSnapshot {
        record_v3::CodecProfileTable profiles;
        std::optional<std::uint64_t> write_profile_id;
        record_v3::CodecProfileTable pre_tx_profiles;
        std::optional<std::uint64_t> pre_tx_write_profile_id;
        bool                         uncommitted_registration = false;
        bool                         reload_pending           = false;
    };

    SqliteV3Codec(sqlite3*                                  db,
                  const record_v3::Configuration&           configuration = record_v3::schema_data().configuration,
                  bool                                      register_write_profile = true,
                  std::shared_ptr<const SqliteV3Statements> sql = default_sqlite_v3_statements(),
                  std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache = {});
    SqliteV3Codec(sqlite3*                                  db,
                  const SqliteV3Codec&                      shared_from,
                  std::optional<std::uint64_t>              initial_profiles_data_version,
                  bool (*extra_keep_allowed)(const void*) noexcept                   = nullptr,
                  const void*                               extra_keep_ctx         = nullptr,
                  std::shared_ptr<const SqliteV3Statements> sql                    = {});
    ~SqliteV3Codec();
    SqliteV3Codec(const SqliteV3Codec&)            = delete;
    SqliteV3Codec& operator=(const SqliteV3Codec&) = delete;

    [[nodiscard]] const std::shared_ptr<memory_v3::SharedV3CodecCache>& shared_cache() const noexcept;

    /// Reads the profile table again. A definition that changed under an id this codec holds drops every kept frame: a
    /// kept entry names its profile by the id only.
    void reload_profiles();
    /// reload_profiles, and records `data_version` (read in the caller's transaction, before the table) as the one the
    /// table was read under.
    void reload_profiles_at(std::optional<std::uint64_t> data_version);
    /// Reads the profile table again when `data_version`, read in the caller's transaction before any segment of the call
    /// is decoded, is not the one the table was last read under (another connection changed the file since); none rereads.
    void follow_data_version(std::optional<std::uint64_t> data_version);
    void set_profiles_data_version(std::optional<std::uint64_t> data_version) noexcept;
    void drop_kept_scopes() const noexcept;

    [[nodiscard]] sqlite3*                                         db() const noexcept;
    [[nodiscard]] const std::shared_ptr<const SqliteV3Statements>& sql() const noexcept;
    [[nodiscard]] ProfileStateSnapshot                             snapshot_profile_state() const;
    void                                              restore_profile_state(ProfileStateSnapshot snapshot) noexcept;
    [[nodiscard]] std::optional<std::uint64_t>        optional_write_profile_id() const noexcept;
    [[nodiscard]] std::uint64_t                       write_profile_id() const;
    [[nodiscard]] const record_v3::CodecProfile&      write_profile() const;
    [[nodiscard]] const record_v3::CodecProfileTable& profiles() const noexcept;
    [[nodiscard]] const record_v3::ContainerRules&    rules() const noexcept;
    [[nodiscard]] std::size_t                         kept_budget_bytes() const noexcept;
    [[nodiscard]] memory_v3::ScopeStats               scope_stats() const noexcept;
    [[nodiscard]] std::vector<memory_v3::KeptStream>  kept_streams() const;
    [[nodiscard]] record_v3::StreamReadEnv            read_env() const noexcept;
    [[nodiscard]] memory_v3::V3CodecEnv               env(bool keep_cold_reads = true) const noexcept;
    [[nodiscard]] memory_v3::V3CodecEnv               deferred_write_eval_env(
        memory_v3::PendingKeepBatch* pending_keeps = nullptr) const noexcept;
    [[nodiscard]] memory_v3::V3CodecEnv               write_env() const;

private:
    [[nodiscard]] memory_v3::V3CodecEnv make_env(std::optional<std::uint64_t> profile_id,
                                                 bool                         keep_cold_reads,
                                                 bool (*allow_keep)(const void*) noexcept,
                                                 const void*                  allow_keep_ctx,
                                                 memory_v3::PendingKeepBatch* pending_keeps,
                                                 bool                         keep_head_content) const noexcept;
    void sync_uncommitted_registration() const noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Validates an existing prefixed `store_header` row and `codec_profile` table.
[[nodiscard]] NEOGRAPH_SQLITE_V3_API record_v3::CodecProfileTable verify_sqlite_v3_store_header_and_profiles(
    sqlite3*                          db,
    const memory_v3::MemoryV3Codec&   codec,
    const SqliteV3Statements&         sql,
    bool*                             out_is_v3_write_format = nullptr);

/// Creates prefixed SQLite v3 tables if needed and validates or seeds `store_header` and `codec_profile`.
/// Caller must hold an active write transaction (`BEGIN IMMEDIATE`).
[[nodiscard]] NEOGRAPH_SQLITE_V3_API record_v3::CodecProfileTable initialize_sqlite_v3_schema(
    sqlite3*                          db,
    const memory_v3::MemoryV3Codec&   codec,
    const SqliteV3Statements&         sql,
    std::int64_t                      initial_write_format,
    bool*                             out_is_v3_write_format = nullptr);

/// Registers the scalar SQL function queried by older-binary guard triggers.
NEOGRAPH_SQLITE_V3_API void register_sqlite_v3_writer_generation_function(sqlite3* db);

/// Enables `PRAGMA foreign_keys` and reads it back as ON (`1`), throwing `SqliteV3Error(ForeignKeysOff)` otherwise.
NEOGRAPH_SQLITE_V3_API void apply_and_verify_sqlite_foreign_keys(
    sqlite3*                            db,
    const std::function<void(sqlite3*)>& after_enable_hook = {});

}  // namespace neograph::program::detail::sqlite_v3

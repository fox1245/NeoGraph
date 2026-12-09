#pragma once

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "postgres_pipeline.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"

#include <libpq-fe.h>
#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program {
class PostgreSQLProgramTransitionStore;
}  // namespace neograph::program

namespace neograph::program::detail {
struct PreparedPublicationCall;
namespace postgres_v3 {
class PostgresLayoutSource;
struct PostgresV3GcHooks;
#if defined(NEOGRAPH_PROGRAM_TESTING)
struct PostgresSeedLog;
#endif
}  // namespace postgres_v3

/// Internal test-only seam reading open wire counters and bootstrap state owned by a store instance.
struct NEOGRAPH_PROGRAM_API PostgresStoreTestAccess {
    static PgWireCounters open_wire_counters(const PostgreSQLProgramTransitionStore& store) noexcept;
    static bool           has_v3_bootstrap(const PostgreSQLProgramTransitionStore& store) noexcept;
    static PGconn*        connection_handle(PostgreSQLProgramTransitionStore& store) noexcept;
    static int            recorded_session_pid(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::string    recorded_session_backend_start(const PostgreSQLProgramTransitionStore& store);
    /// What the store's codec of the binary layout has done with kept frames (all zero for a store of the older format).
    static memory_v3::ScopeStats v3_scope_stats(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// What the store has sent on its connection since the connection was opened (statements, round trips, pipeline
    /// synchronization points) and what its codec has done with kept frames, read together: the counters a
    /// measurement takes before and after the work it measures.
    struct StoreCounters {
        PgWireCounters        wire;
        memory_v3::ScopeStats scopes;
    };
    static StoreCounters store_counters(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// The fetch statements the store's replays of the binary layout sent.
    static std::uint64_t v3_replay_fetch_statements(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// Gives a store of the v3 format a codec of `configuration` (its write profile registered when absent).
    static void reconfigure_v3_codec(PostgreSQLProgramTransitionStore& store, const record_v3::Configuration& configuration);
    static void arm_v3_fault(PostgreSQLProgramTransitionStore& store, ProgramTransitionFaultPoint point);
    static void clear_v3_faults(PostgreSQLProgramTransitionStore& store) noexcept;
    [[nodiscard]] static bool has_armed_v3_fault(const PostgreSQLProgramTransitionStore& store) noexcept;
    [[nodiscard]] static std::string sha256_bytes(std::string_view value);
    /// How often the store's writes of the binary layout started again on a newer snapshot, and why the last one did.
    static std::uint64_t v3_write_retries(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::string   v3_last_retry_cause(const PostgreSQLProgramTransitionStore& store);
    /// What the commit of the store's last write of the binary layout sent (the guarded rows and the COMMIT).
    static PgWireCounters v3_last_commit_spent(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// Reads of the store's writes that their seed did not hold (each answered by its statement), the last of them, and
    /// the history replays the writes read; and whether writes read a seed at all.
    static std::uint64_t v3_seed_misses(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// The store's reads of the binary layout: the pipelines they sent, how often a read was sent again (a lookup its
    /// rows did not hold, or a profile its snapshot did not name), the lookups their rows did not hold, and the last.
    static std::uint64_t v3_read_pipelines(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::uint64_t v3_read_retries(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::uint64_t v3_read_misses(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::string   v3_last_read_miss(const PostgreSQLProgramTransitionStore& store);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// Statements a test has the store's reads send right after the one that takes a read's snapshot, and what runs
    /// before a read is sent again.
    static void set_v3_read_hooks(PostgreSQLProgramTransitionStore& store, std::vector<std::string> after_snapshot,
                                  std::function<void()> before_read_again);
    /// The store's next read of the binary layout sends its pipeline and then does not leave pipeline mode, once (the
    /// state a failed exit from pipeline mode leaves the connection in).
    static void fail_next_v3_read_pipeline_leave(PostgreSQLProgramTransitionStore& store);
    /// Whether the store records what its read pipelines and its writes' first batches send (off when it opens).
    static void record_v3_reads(PostgreSQLProgramTransitionStore& store, bool recording);
    /// Whether the store's reads ask for everything a read can ask for about the runs they name (a test's reference).
    static void set_v3_reads_ask_for_everything(PostgreSQLProgramTransitionStore& store, bool everything);
    /// What each of the store's read pipelines sent and the lookups made of its rows, and what each write's first batch
    /// sent, since the last call (handed over and cleared).
    static std::vector<postgres_v3::PostgresSeedLog> take_v3_read_log(PostgreSQLProgramTransitionStore& store);
    static std::vector<postgres_v3::PostgresSeedLog> take_v3_write_seed_log(PostgreSQLProgramTransitionStore& store);
#endif
    /// The store's layout of the binary format (none for a store of the older format): its ref-read observer sees the
    /// refs the store's reads read.
    static postgres_v3::PostgresLayoutSource* v3_layout(PostgreSQLProgramTransitionStore& store) noexcept;
    static std::string   v3_last_seed_miss(const PostgreSQLProgramTransitionStore& store);
    static std::uint64_t v3_history_reads(const PostgreSQLProgramTransitionStore& store) noexcept;
    static void          set_v3_seeding(PostgreSQLProgramTransitionStore& store, bool seeding);
    /// Commits of the store's writes refused at the guards and answered from the stored state (not started again).
    static std::uint64_t v3_commit_refusals(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// What the store's last lost COMMIT answer turned out to be: "stored", "not stored", "unknown" or "in progress".
    static std::string v3_last_lost_commit_status(const PostgreSQLProgramTransitionStore& store);
    /// Whether the check after the store's last lost COMMIT ended the old session (either layout).
    static bool recheck_ended_old_session(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// Current number of open connections held in this store instance's lazy pool.
    static std::size_t open_pool_connections(const PostgreSQLProgramTransitionStore& store) noexcept;
    /// Runs three-phase v3 garbage collection with test fault/timing hooks on the store's pooled connection.
    static ProgramTransitionGcResult collect_garbage_with_hooks(PostgreSQLProgramTransitionStore&    store,
                                                                  std::string_view                     owner_scope,
                                                                  const ProgramTransitionGcOptions&    options,
                                                                  const postgres_v3::PostgresV3GcHooks& hooks);
    static bool supports_runtime_batching(const PostgreSQLProgramTransitionStore& store) noexcept;
    static std::optional<std::vector<ProgramPublicationMemberResult>> try_compare_publish_batch(
        PostgreSQLProgramTransitionStore& store, std::vector<ProgramPublicationCall>& calls);
    static std::optional<std::vector<ProgramPublicationMemberResult>> try_compare_publish_prepared_batch(
        PostgreSQLProgramTransitionStore& store, std::vector<PreparedPublicationCall>& calls);
    static std::optional<ProgramPublicationMemberResult> try_compare_publish_prepared_single(
        PostgreSQLProgramTransitionStore& store, PreparedPublicationCall& call);

    class NEOGRAPH_PROGRAM_API StoreTransaction final {
    public:
        explicit StoreTransaction(PGconn* connection);
        explicit StoreTransaction(PostgreSQLProgramTransitionStore& store);
        StoreTransaction(const StoreTransaction&)            = delete;
        StoreTransaction& operator=(const StoreTransaction&) = delete;
        ~StoreTransaction();

        void commit();

    private:
        struct State;
        std::unique_ptr<State> state_;
    };
};

}  // namespace neograph::program::detail

namespace neograph::program::detail::postgres_v3 {

struct BootstrapV3Result {
    std::int64_t                 stored_write_format = 0;
    record_v3::CodecProfileTable profiles;
    std::optional<std::uint64_t> write_profile_id;
};

NEOGRAPH_PROGRAM_API BootstrapV3Result ensure_v3_schema(
    PGconn*                         connection,
    const record_v3::Configuration& configuration          = record_v3::schema_data().configuration,
    bool                            register_write_profile = true,
    bool                            use_pipeline           = true);

NEOGRAPH_PROGRAM_API std::optional<BootstrapV3Result> inspect_v3_schema_if_present(
    PGconn*                         connection,
    const record_v3::Configuration& configuration = record_v3::schema_data().configuration,
    bool                            use_pipeline  = true);

NEOGRAPH_PROGRAM_API void drop_v3_tables(PGconn* connection);

NEOGRAPH_PROGRAM_API detail::PgWireCounters store_open_wire_counters(
    const PostgreSQLProgramTransitionStore& store) noexcept;

NEOGRAPH_PROGRAM_API detail::PgWireCounters run_legacy_v2_open_sequence(PGconn* connection);

/// Resolves static generated v3 SQL text to a per-connection prepared statement descriptor.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<detail::PgPreparedDescriptor> lookup_v3_prepared_statement(
    std::string_view sql) noexcept;

/// Enables automatic per-connection prepared statements for generated v3 SQL on `connection`.
NEOGRAPH_PROGRAM_API void enable_v3_prepared_statements(PGconn* connection);

/// Pre-prepares the hot generated v3 SQL statements on an idle v3 connection in a single pipeline without
/// touching wire counters, avoiding cold server planning inside critical-path operations.
NEOGRAPH_PROGRAM_API void prewarm_v3_prepared_statements(PGconn* connection) noexcept;

/// Reads persisted v3 segments across run, lineage, and relation segment tables in one binary
/// `unnest` query per non-empty fetch call.
class NEOGRAPH_PROGRAM_API PostgresSegmentSource final : public record_v3::SegmentSource {
public:
    PostgresSegmentSource(PGconn* connection, std::int64_t owner_ordinal, bool use_pipeline = true);
    ~PostgresSegmentSource() override = default;
    PostgresSegmentSource(const PostgresSegmentSource&)            = delete;
    PostgresSegmentSource& operator=(const PostgresSegmentSource&) = delete;

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override;
    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t           subject) const override;

    [[nodiscard]] std::uint64_t statements_sent() const noexcept { return statements_sent_; }
    [[nodiscard]] std::uint64_t pipeline_syncs_sent() const noexcept { return pipeline_syncs_sent_; }

private:
    PGconn*                                           connection_          = nullptr;
    std::int64_t                                      owner_ordinal_       = 0;
    bool                                              use_pipeline_        = true;
    std::uint64_t                                     statements_sent_     = 0;
    std::uint64_t                                     pipeline_syncs_sent_ = 0;
    mutable std::map<memory_v3::StreamId, std::uint64_t> first_sequences_;
};

/// The largest ordinal or sequence a row of this layout holds: the schema keeps them in BIGINT columns.
inline constexpr std::uint64_t kMaxStoredInteger = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

/// The stream kind entry of a segment this layout holds. Refuses CoreThread and a kind no segment table declares, before
/// anything is sent.
NEOGRAPH_PROGRAM_API const record_v3::StreamKindEntry& require_segment_stream_kind(record_v3::StreamKind kind);

/// The array parameters of one segment fetch (`schema::kFetchSegmentsSql`) for `keys`, in the order asked. A key whose
/// subject or sequence no row of this layout can hold is sent as -1, which no row has, so that key is answered absent.
/// Refuses a kind `require_segment_stream_kind` refuses.
struct SegmentFetchArrays {
    std::string kinds;
    std::string subjects;
    std::string sequences;
};
NEOGRAPH_PROGRAM_API SegmentFetchArrays segment_fetch_arrays(std::span<const record_v3::SegmentKey> keys);

/// The answer of one segment fetch that asked for `count` keys, by the position each key was asked at (none: no stored
/// segment). Refuses an answer of another shape: a statement that failed, the columns or their formats, a row count
/// other than `count`, a position out of range or repeated, a key column out of range, a stream kind this layout does
/// not hold.
NEOGRAPH_PROGRAM_API std::vector<std::optional<record_v3::StoredSegment>> parse_fetched_segments(PGconn*     connection,
                                                                                                PGresult*   answer,
                                                                                                std::size_t count);

/// A ref's columns as the layout's reads of a ref by ordinal give them (text, from column `first` of the first row):
/// a NULL, a negative value or text that is not an integer is refused.
NEOGRAPH_PROGRAM_API memory_v3::RunRef      read_run_ref_columns(PGresult* answer, int first);
NEOGRAPH_PROGRAM_API memory_v3::LineageRef  read_lineage_ref_columns(PGresult* answer, int first);
NEOGRAPH_PROGRAM_API memory_v3::RelationRef read_relation_ref_columns(PGresult* answer, int first);
/// An ordinal column as text, as the layout's reads of an ordinal by ordinal give it: NULL is none, and a negative value
/// or text that is not an integer is refused.
NEOGRAPH_PROGRAM_API std::optional<std::uint64_t> read_text_opt_ordinal(PGresult* answer, int row, int col,
                                                                        std::string_view field);
/// An ordinal as the text of an int8 parameter; none for one no row of this layout holds (0, or above
/// `kMaxStoredInteger`): the layout's reads answer such an ordinal absent without a statement.
NEOGRAPH_PROGRAM_API std::optional<std::string> format_stored_ordinal(std::uint64_t value);

/// Read-only view of PostgreSQL v3 ordinal, ref, segment, and index tables implementing `V3LayoutSource`.
class NEOGRAPH_PROGRAM_API PostgresLayoutSource final : public memory_v3::V3LayoutSource {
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

    using RefReadObserver = std::function<void(const RefReadObservation&)>;

    struct LineageByIdRead {
        std::optional<std::uint64_t>         ordinal;
        std::optional<memory_v3::LineageRef> ref;
    };

    struct RunByIdRead {
        std::optional<std::uint64_t>     ordinal;
        std::optional<std::uint64_t>     lineage_ordinal;
        std::optional<memory_v3::RunRef> ref;
    };

    struct RelationByIdRead {
        std::optional<std::uint64_t>          parent_run_ordinal;
        std::optional<memory_v3::RelationRef> ref;
    };

    explicit PostgresLayoutSource(PGconn* connection, bool use_pipeline = true);
    /// A layout whose serial is `layout_serial`: the serial of the codec that keeps frames of it (`PostgresV3Codec`).
    PostgresLayoutSource(PGconn* connection, std::uint64_t layout_serial, bool use_pipeline);
    ~PostgresLayoutSource() override;
    PostgresLayoutSource(const PostgresLayoutSource&)            = delete;
    PostgresLayoutSource& operator=(const PostgresLayoutSource&) = delete;

    void set_ref_read_observer(RefReadObserver observer);
    void clear_ref_read_observer() noexcept;
    bool set_ref_read_observer_enabled(bool enabled) noexcept;

    [[nodiscard]] LineageByIdRead  read_lineage_by_id(std::string_view owner_scope, std::string_view lineage_id) const;
    [[nodiscard]] RunByIdRead      read_run_by_id(std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] RelationByIdRead read_relation_by_id(std::string_view owner_scope,
                                                         std::string_view parent_run_id) const;
    [[nodiscard]] std::optional<std::uint64_t> read_child_segment_by_ids(std::string_view owner_scope,
                                                                           std::string_view parent_run_id,
                                                                           std::string_view child_run_id) const;
    [[nodiscard]] std::optional<record_v3::SegmentHeader> segment_header(const record_v3::SegmentKey& key) const;

    [[nodiscard]] std::uint64_t                           serial() const noexcept override;
    /// Other connections and processes write the database.
    [[nodiscard]] bool has_external_writers() const noexcept override;
    /// PostgreSQL tells a connection nothing that counts the commits of other connections: a kept frame of this layout
    /// is used only after every segment it was built from has been fetched and compared by digest.
    [[nodiscard]] bool                                    has_data_version() const noexcept override;
    [[nodiscard]] std::unique_ptr<memory_v3::V3ReadScope> open_read_scope() const override;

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
                                                              std::uint64_t           subject) const override;
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override;
    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t subject) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId> streams) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey& target) const override;
    /// A replay's segments come in chunks of the declared history_chunk_entries: the segment asked for and the ones
    /// after it, in one statement, so a replay of N segments sends ceil(N / chunk) fetch statements.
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
    /// The fetch statements the replay sources of this layout sent.
    [[nodiscard]] std::uint64_t replay_fetch_statements() const noexcept;

private:
    [[nodiscard]] bool has_active_ref_read_observer() const noexcept;
    void               emit_ref_read(RefReadObservation observation) const;
    /// The same with the observation's own `in_transaction`: a read seed reports refs its pipeline read inside the
    /// read's transaction after that transaction ended (`PostgresSeededLayout::read_snapshot`).
    void               emit_ref_read_as_read(RefReadObservation observation) const;
    void               clear_shared_blob_presence_cache() const noexcept { shared_blob_tables_cache_.reset(); }
    friend class PostgresSeededLayout;

    PGconn*                            connection_    = nullptr;
    std::uint64_t                      layout_serial_ = 0;
    bool                               use_pipeline_  = true;
    std::size_t                        replay_chunk_  = 0;
    mutable std::atomic<std::uint64_t> replay_fetches_{0};
    mutable std::optional<std::pair<bool, bool>> shared_blob_tables_cache_;
    mutable std::mutex observer_mutex_;
    RefReadObserver    ref_read_observer_;
    bool               observer_enabled_ = true;
};

struct PostgresStageState {
    std::uint64_t                                               layout_serial = 0;
    bool                                                        committed     = false;
    memory_v3::V3StageState                                     staged;
    /// The owner of every run and lineage the stage named, by ordinal: what the writer stores each row under.
    std::map<std::uint64_t, std::uint64_t>                      run_owners;
    std::map<std::uint64_t, std::uint64_t>                      lineage_owners;
    std::set<std::uint64_t>                                     owners;
    std::map<memory_v3::StreamId, std::uint64_t>                first_sequences;
    std::map<memory_v3::StreamId, bool>                         ref_from_v2;
    std::vector<std::shared_ptr<const memory_v3::CommitAction>> after_commit;
};

class PostgresV3Codec;

/// The stage of one PostgreSQL v3 write transaction. It begins the transaction on an idle connection, at repeatable read
/// so that every read the plan makes in it sees one snapshot, reads the codec's profile table again in it, and owns it
/// until the writer commits it or the stage is dropped (rolled back). An owner, run or lineage the plan names for the
/// first time is inserted at once, inside that transaction (the database assigns the ordinal and the insert returns it),
/// so a stage that does not commit leaves no row; it may leave a gap in the ordinals. Everything else is recorded and
/// written by `commit_postgres_stage`.
class NEOGRAPH_PROGRAM_API PostgresStage final : public memory_v3::V3Stage {
public:
    PostgresStage(PGconn* connection, PostgresV3Codec& codec);
    /// A stage whose transaction the write's first batch begins (PostgresSeededLayout::read_first_batch, sent right
    /// after this): nothing is sent here, and the stage rolls back whatever that batch began.
    struct BegunByBatch {};
    PostgresStage(PGconn* connection, PostgresV3Codec& codec, BegunByBatch);
    ~PostgresStage() override;

    /// Ordinals the write's seed holds (found, or inserted by the write): the planning takes them without a statement.
    void know_owner(std::string_view owner_scope, std::uint64_t ordinal);
    void know_run(std::uint64_t owner, std::string_view run_id, std::uint64_t ordinal);
    void know_lineage(std::uint64_t owner, std::string_view lineage_id, std::uint64_t ordinal);
    void know_first_sequence(record_v3::StreamKind kind, std::uint64_t subject, std::uint64_t sequence);
    void know_from_v2(record_v3::StreamKind kind, std::uint64_t subject, bool from_v2);
    PostgresStage(const PostgresStage&)            = delete;
    PostgresStage& operator=(const PostgresStage&) = delete;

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

    [[nodiscard]] PGconn*                   connection() const noexcept;
    [[nodiscard]] bool                      committed() const noexcept;
    [[nodiscard]] const PostgresStageState& state() const noexcept;
    /// The COMMIT was answered: the stage is closed and its after-commit actions run, once.
    void complete_commit() noexcept;
    /// Ends the stage's transaction without committing it (a refusal, a fault). Nothing of the stage stays.
    void rollback() noexcept;

private:
    void require_open() const;

    void end_write() noexcept;

    PGconn*                                                    connection_ = nullptr;
    PostgresV3Codec*                                           codec_      = nullptr;
    PostgresStageState                                         state_;
    std::map<std::string, std::uint64_t, std::less<>>          owner_by_scope_;
    std::map<memory_v3::V3OwnerIdKey, std::uint64_t, memory_v3::V3KeyLess> run_by_id_;
    std::map<memory_v3::V3OwnerIdKey, std::uint64_t, memory_v3::V3KeyLess> lineage_by_id_;
    bool                                                       transaction_open_ = false;
};

/// The codec of one PostgreSQL store object: the profile table of the database and the kept frames of the store's
/// streams, within the declared kept budget. Opening it bootstraps the v3 tables for writing (`ensure_v3_schema`).
class NEOGRAPH_PROGRAM_API PostgresV3Codec final {
public:
    explicit PostgresV3Codec(PGconn*                         connection,
                             const record_v3::Configuration& configuration = record_v3::schema_data().configuration,
                             bool                            use_pipeline  = true);
    /// The same, keeping at most `scopes.budget_bytes` bytes of frames (0 keeps nothing).
    PostgresV3Codec(PGconn* connection, const record_v3::Configuration& configuration,
                    memory_v3::KeptScopeOptions scopes, bool use_pipeline,
                    std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache = {});
    /// The codec of a store that bootstrapped the tables itself: no statement is sent.
    PostgresV3Codec(PGconn* connection, const record_v3::Configuration& configuration, BootstrapV3Result bootstrap,
                    std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache = {});
    ~PostgresV3Codec();
    PostgresV3Codec(const PostgresV3Codec&)            = delete;
    PostgresV3Codec& operator=(const PostgresV3Codec&) = delete;

    [[nodiscard]] const std::shared_ptr<memory_v3::SharedV3CodecCache>& shared_cache() const noexcept;

    /// The serial its kept entries are keyed by: the layout of this store (never 0).
    [[nodiscard]] std::uint64_t layout_serial() const noexcept;
    /// Reads the profile table again, in the caller's transaction (a stage does at its start). A definition that differs
    /// under an id this codec holds drops every kept frame: a kept entry names its profile by the id only.
    void reload_profiles();
    /// The same from an answer to the profile table's statement (sent in a write's first batch).
    void reload_profiles_from(PGresult* answer);
    /// The longest restart frame (segments) among the profiles the codec holds: how far back from a head its frame
    /// may start.
    [[nodiscard]] std::uint64_t longest_frame() const;

    [[nodiscard]] memory_v3::V3CodecEnv               write_env() const;
    /// The environment of a read. A read keeps the frames it built only while no write stage of this codec is open: a
    /// read inside a write transaction that may not commit keeps nothing.
    [[nodiscard]] memory_v3::V3CodecEnv               read_env(bool keep_cold_reads = true) const noexcept;
    [[nodiscard]] std::optional<std::uint64_t>        write_profile_id() const noexcept;
    [[nodiscard]] const record_v3::CodecProfileTable& profiles() const noexcept;
    [[nodiscard]] std::size_t                         kept_budget_bytes() const noexcept;
    [[nodiscard]] memory_v3::ScopeStats               scope_stats() const noexcept;
    [[nodiscard]] std::vector<memory_v3::KeptStream>  kept_streams() const;
    void                                              drop_kept_scopes() noexcept;

private:
    friend class PostgresStage;
    static bool allows_keep(const void* impl) noexcept;
    static void note_write_begun(PostgresV3Codec& codec) noexcept;
    static void note_write_ended(PostgresV3Codec& codec) noexcept;

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program::detail::postgres_v3

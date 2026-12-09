#pragma once

// The in-memory layout of the v3 transition store (design 4.2, 4.4 and 6.1): ordinal tables, refs moved by
// compare-and-swap, append-only immutable segment streams, and the index rows. It stores bytes and columns; it decodes
// nothing and includes no compression header, so a build without the compression library builds it unchanged.
//
// LOCKING. The layout takes no lock; its user holds the store's mutex, or a gate that keeps every write out for the whole
// call (reads may then run together; see memory_v3_codec.h).
//   * Under the mutex: every member of MemoryV3Layout, every member of Stage (a stage is planned, checked and
//     committed inside one critical section), capture(), capture_point_read() and describe().
//   * Without any lock: StreamHandle (all members), StreamSnapshotSource (all members, so a reader takes its snapshot
//     under the mutex and then fetches, decodes and rebuilds outside it), and the SegmentRecord a handle returns. A
//     segment, a chunk of the chain and a record are immutable once they are reachable, so a later commit never
//     changes what a snapshot answers. MemoryV3Layout::serial() and Stage::layout_serial() are fixed at construction and
//     need no lock.
//
// ORDINALS are store-wide: one counter per table, never reset, so an ordinal names its subject without the owner
// ordinal (a SegmentKey and a peers column carry none). The owner ordinal stays a column of the run and lineage rows
// and a part of the index keys, and a row that names an ordinal under another owner is refused.

#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"

#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph::program::detail::memory_v3 {

using record_v3::Segment;
using record_v3::SegmentKey;
using record_v3::StoredSegment;
using record_v3::StreamHead;
using record_v3::StreamKind;
using record_v3::TransactionPeer;

/// A stream: its kind and the store's ordinal of its subject. The subject of a run stream is the run ordinal, of a
/// lineage stream the lineage ordinal, of a relation stream the ordinal of the parent's logical run. The Core thread
/// streams are not held by this layout.
struct StreamId {
    StreamKind    kind = StreamKind::Run;
    std::uint64_t subject = 0;
    std::strong_ordering operator<=>(const StreamId&) const = default;
    bool                 operator==(const StreamId&) const = default;
};

// ---------------------------------------------------------------------------------------------------------------------
// Refs (design 4.2): one row per stream subject, moved in place by the compare-and-swap.
// ---------------------------------------------------------------------------------------------------------------------

/// The columns a compare-and-swap compares. A run ref has a fence; a relation or lineage ref has none (nullopt).
struct RefTuple {
    std::uint64_t                sequence = 0;
    std::optional<std::uint64_t> fence;
    std::string                  head_id;
    bool operator==(const RefTuple&) const = default;
};

struct RunRef {
    std::uint64_t                sequence = 0;   // the journal record's sequence: the run stream's head
    std::uint64_t                fence = 0;
    std::string                  head_id;        // the journal head
    std::optional<std::string>   lease_id;       // absent without a lease; set together with lease_segment_sequence
    std::optional<std::uint64_t> lease_segment_sequence;
    std::optional<std::uint64_t> latest_command_sequence;  // the run segment of the latest command; absent before one
    bool                         from_v2 = false;
    bool operator==(const RunRef&) const = default;
};

struct RelationRef {
    std::uint64_t sequence = 0;  // the epoch: the relation stream's head
    std::string   head_id;
    bool          from_v2 = false;
    bool operator==(const RelationRef&) const = default;
};

struct LineageRef {
    std::uint64_t sequence = 0;  // the lineage stream's own counter: its head
    std::string   head_id;
    bool          from_v2 = false;
    bool operator==(const LineageRef&) const = default;
};

/// The relation stream (and ref) of a parent run is keyed by the parent's LOGICAL run, so that the physical runs of
/// one logical run share one relation stream. Stage::relation_subject is the one way to build it.
struct RelationSubject {
    std::uint64_t ordinal = 0;
    bool operator==(const RelationSubject&) const = default;
};

// ---------------------------------------------------------------------------------------------------------------------
// Segments and their streams.
// ---------------------------------------------------------------------------------------------------------------------

/// The uncompressed columns a caller gives a segment (design 4.2). Peers are the other segments of the same
/// transaction that the segment's tagged references point into, in any order (the stored column is sorted and has no
/// repeats; a repeat is refused when the segment is staged).
struct SegmentColumns {
    std::optional<std::uint64_t> child_run_ordinal;   // relation segments that hold a row
    std::optional<std::uint64_t> generation_ordinal;  // lineage segments that add a generation
    std::vector<TransactionPeer> peers;
};

/// One stored segment, immutable.
struct SegmentRecord {
    Segment                      segment;
    std::optional<std::uint64_t> child_run_ordinal;
    std::optional<std::uint64_t> generation_ordinal;
    std::vector<TransactionPeer> peers;         // the column's peers, sorted
    std::optional<std::string>   peers_column;  // the column's bytes as record_v3::encode_transaction_peers gives
                                                // them; absent for a segment without a peer
};

struct SegmentChunk;

/// A stream's segments as a shared persistent chain of immutable chunks, like the history chain of the current
/// in-memory store. A handle is a value: copying it takes the chain as it is, and an append makes a new chunk and a
/// new handle without changing any chunk a copy holds.
class NEOGRAPH_PROGRAM_API StreamHandle {
public:
    StreamHandle() = default;
    /// The first sequence held in the v3 chain, or 0 when empty.
    [[nodiscard]] std::uint64_t first_sequence() const noexcept;
    /// The highest sequence held, or 0 when empty (a dense chain from `first_sequence()` through `length()`).
    [[nodiscard]] std::uint64_t length() const noexcept;
    /// The record at `sequence`, or null for 0 and for a sequence outside `[first_sequence(), length()]`.
    [[nodiscard]] std::shared_ptr<const SegmentRecord> at(std::uint64_t sequence) const;
    [[nodiscard]] bool empty() const noexcept { return tail_ == nullptr; }
    /// The handle after one more segment at `initial_sequence` (when empty) or `length() + 1`: a new chunk, or the last
    /// chunk grown by a copy when it holds fewer than `chunk_segments` segments. No chunk of this handle changes.
    /// std::invalid_argument for a null record, a zero chunk size, or `initial_sequence == 0` on an empty stream.
    [[nodiscard]] StreamHandle appended(std::shared_ptr<const SegmentRecord> record, std::size_t chunk_segments,
                                        std::uint64_t initial_sequence = 1) const;
    /// Builds a sparse-friendly handle over surviving `(sequence, record)` pairs sorted strictly ascending by sequence.
    [[nodiscard]] static StreamHandle from_surviving(
        const std::vector<std::pair<std::uint64_t, std::shared_ptr<const SegmentRecord>>>& sorted_pairs,
        std::size_t                                                                        chunk_segments);

private:
    std::shared_ptr<const SegmentChunk>  tail_;
    std::shared_ptr<const SegmentRecord> first_;  // the segment at first_sequence_, which every point read asks for
    std::uint64_t                        first_sequence_ = 0;
};

/// The stream accessor of the readers in record_v3_stream.h over a snapshot taken under the store's mutex: the streams
/// it holds, each with its head sequence from the ref and its chain, as they were at capture. fetch() answers each key
/// with the key it was asked under, a held segment, or nullopt for a segment its stream does not hold. A key of a
/// stream the snapshot did not capture is a logic error (std::logic_error) from a direct fetch(), never an absent
/// segment, so that a capture that missed a stream does not look like corrupt stored data there. A record_v3::StreamReplay
/// over the source rethrows that error once and then refuses its later calls with its own refusal (a RecordV3Error), as
/// it does after any failure. A snapshot needs no lock.
class NEOGRAPH_PROGRAM_API StreamSnapshotSource final : public record_v3::SegmentSource {
public:
    std::vector<std::optional<StoredSegment>> fetch(std::span<const SegmentKey> keys) override;
    [[nodiscard]] std::uint64_t stream_first_sequence(StreamKind kind, std::uint64_t subject) const override;

    [[nodiscard]] bool captured(StreamKind kind, std::uint64_t subject) const;
    /// The captured stream's head sequence as its ref said it (nullopt when the stream has no ref). std::logic_error
    /// for a stream that was not captured.
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(StreamKind kind, std::uint64_t subject) const;
    /// The head sequence with the stored header of the head segment: the argument of record_v3::build_write_scope.
    [[nodiscard]] std::optional<StreamHead> head(StreamKind kind, std::uint64_t subject) const;

private:
    friend class MemoryV3Layout;
    struct Captured {
        StreamId                     id;
        std::optional<std::uint64_t> head_sequence;
        StreamHandle                 handle;
    };
    [[nodiscard]] const Captured& find(StreamKind kind, std::uint64_t subject) const;
    std::vector<Captured> streams_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Index rows.
// ---------------------------------------------------------------------------------------------------------------------

/// Where the generation-initial publication is (design 4.2, the generation index value).
struct GenerationLocator {
    std::uint64_t lineage_segment_sequence = 0;  // the lineage segment that added the generation
    std::uint64_t run_ordinal = 0;               // the run whose segment holds the generation-initial publication
    std::uint64_t run_segment_sequence = 0;      // that run segment: the journal record's sequence
    bool operator==(const GenerationLocator&) const = default;
};

enum class IndexKind : std::uint8_t { EffectId, Capsule, SynthesisHead, Generation, Child };

enum class EdgeKind : std::uint8_t { FramePrefix = 1, TransactionPeer = 2, CrossTxRef = 3 };

struct SegmentEdge {
    std::uint64_t owner = 0;
    SegmentKey    src{};
    SegmentKey    dst{};
    EdgeKind      kind = EdgeKind::FramePrefix;

    std::strong_ordering operator<=>(const SegmentEdge&) const = default;
    bool                 operator==(const SegmentEdge&) const  = default;
};

struct SharedBlobKey {
    std::uint64_t owner_ordinal = 0;
    std::string   digest;

    std::strong_ordering operator<=>(const SharedBlobKey&) const = default;
    bool                 operator==(const SharedBlobKey&) const  = default;
};

struct SharedBlobRow {
    std::uint64_t                      owner_ordinal = 0;
    std::string                        digest;
    std::uint64_t                      codec         = 0;
    std::uint64_t                      raw_bytes_len = 0;
    std::uint64_t                      max_rel_depth = 0;
    std::shared_ptr<const std::string> body;

    bool operator==(const SharedBlobRow&) const = default;
};

struct SegmentBlobEdge {
    std::uint64_t owner_ordinal       = 0;
    StreamKind    src_stream_kind     = StreamKind::Run;
    std::uint64_t src_subject_ordinal = 0;
    std::uint64_t src_sequence        = 0;
    std::string   blob_digest;

    std::strong_ordering operator<=>(const SegmentBlobEdge&) const = default;
    bool                 operator==(const SegmentBlobEdge&) const  = default;
};

struct GcState {
    std::uint64_t gc_epoch      = 0;
    bool          edges_checked = false;
    bool          operator==(const GcState&) const = default;
};

// ---------------------------------------------------------------------------------------------------------------------
// The result of a stage check.
// ---------------------------------------------------------------------------------------------------------------------

enum class OrdinalSpace : std::uint8_t { Owner, Run, Lineage };

enum class VerdictKind : std::uint8_t {
    Ok,
    RefMismatch,           // at least one ref is not at the tuple the stage was planned against; see `refs`
    OrdinalKeyTaken,       // a new ordinal's key exists since the stage was planned
    OrdinalCounterMoved,   // an ordinal counter moved since the stage was planned
    RunLineageOrdinalSet,  // the run's set-once lineage ordinal is set, to another ordinal
    UnknownOrdinal,        // a segment, ref, index row or column names an ordinal no table holds
    OwnerMismatch,         // a row names an ordinal under another owner than its key
    SegmentKeyTaken,       // the (stream, sequence) key is held
    NotDense,              // an append is not at ref.sequence + 1 (the ref's epoch + 1 on a relation)
    AppendRefMismatch,     // an append has no ref move to its sequence, or a ref move has no such append
    UniqueKeyTaken,        // an index key is held, or is staged twice; see `index`
    DanglingIndexRow,      // an index row and the segment it names, or that segment's column, disagree; see `index`
    BadPeer,               // a peer is not another segment of the same transaction
    BadRefColumns,         // lease columns set apart, or a column beyond the ref's own sequence
    ConflictingRefExpectation,  // a read expectation and a move on the same ref expect different tuples
    TargetCollected,            // a staged edge or ref target segment was already garbage-collected
    RetryableConflict,          // a concurrent FK / serialization race rejected a shared-blob stage
};

/// One ref whose current tuple is not the one the stage was planned against. The tuples are given whole so that the
/// caller can tell a fence mismatch from a sequence or a head id mismatch, and which way a fence differs
/// (`expected->fence` against `actual->fence`); the layout does not decide what a fence below the stored one means.
struct RefMismatch {
    StreamKind                 kind = StreamKind::Run;
    std::uint64_t              subject = 0;
    std::optional<RefTuple>    expected;  // nullopt: the stage was planned to create the ref
    std::optional<RefTuple>    actual;    // nullopt: the ref does not exist
    bool                       presence_differs = false;  // exactly one of expected and actual is absent
    bool                       sequence_differs = false;  // only meaningful when both are present
    bool                       fence_differs = false;
    bool                       head_id_differs = false;
};

struct StageVerdict {
    VerdictKind              kind = VerdictKind::Ok;
    std::vector<RefMismatch> refs;                      // every mismatching ref, when kind is RefMismatch; and
                                                        // nothing else is checked then
    std::optional<SegmentKey> segment;                  // the segment of SegmentKeyTaken, NotDense, BadPeer, AppendRefMismatch
    std::uint64_t            expected_sequence = 0;     // NotDense: the sequence the append had to take
    std::optional<IndexKind> index;                     // UniqueKeyTaken, DanglingIndexRow
    std::optional<OrdinalSpace> ordinal_space;          // OrdinalKeyTaken, OrdinalCounterMoved, UnknownOrdinal, OwnerMismatch
    std::uint64_t            ordinal = 0;
    std::string              detail;                    // for messages and logs only

    [[nodiscard]] bool ok() const noexcept { return kind == VerdictKind::Ok; }
};

/// The steps at which a test hook may fail a stage. The hook runs before the step allocates anything.
enum class FaultStep : std::uint8_t {
    NewOrdinal,
    SetRunLineage,
    AppendSegment,
    IndexRow,
    RefMove,
    PrepareOrdinals,
    PrepareStreams,
    PrepareRefs,
};
using FaultHook = std::function<void(FaultStep)>;

struct LayoutOptions {
    /// The segments one chunk of a stream's chain holds before the chain starts another; at least 1.
    std::size_t chunk_segments = 0;
};

class Stage;

struct MemoryV3GcHooks {
    std::function<void(std::uint64_t)> after_fence_before_mark;
    std::function<void(std::uint64_t)> after_mark_before_sweep;
    std::set<SegmentKey>               quarantined_segments;
    bool                               live_v2_writer_override = false;
    std::function<bool(std::uint64_t owner, std::vector<SegmentEdge>& out_edges)> extract_run_cross_edges;
};

/// Something to do once, right after a stage has committed. run() is called by commit() only when commit() returns true,
/// under the same mutex as the commit, and it must not throw or block: commit() cannot fail once it applies.
class NEOGRAPH_PROGRAM_API CommitAction {
public:
    virtual ~CommitAction() = default;
    virtual void run() const noexcept = 0;
};

class NEOGRAPH_PROGRAM_API MemoryV3Layout {
public:
    /// std::invalid_argument when options.chunk_segments is 0.
    explicit MemoryV3Layout(LayoutOptions options);
    ~MemoryV3Layout();
    MemoryV3Layout(const MemoryV3Layout&) = delete;
    MemoryV3Layout& operator=(const MemoryV3Layout&) = delete;

    /// A number that no other layout of this process has, for the whole life of this one: what a holder of data derived
    /// from the layout's segments names the layout by.
    [[nodiscard]] std::uint64_t serial() const noexcept;
    [[nodiscard]] LayoutOptions options() const noexcept;
    [[nodiscard]] std::uint64_t data_version() const noexcept;
    void                        bump_data_version() noexcept;
    [[nodiscard]] bool          has_fault_hook() const noexcept;

    // Ordinal tables. A key that has no row has no ordinal.
    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const;
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner, std::string_view lineage_id) const;
    /// The owner of a run or lineage ordinal; nullopt for an ordinal no table holds.
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const;
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const;
    /// The run's set-once lineage ordinal; nullopt when unset or when the run has no row.
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const;
    /// Whether `owner_ordinal` is held in the owner table.
    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const;
    /// The ordinal the next new owner, run or lineage takes.
    [[nodiscard]] std::uint64_t next_ordinal(OrdinalSpace space) const;

    // Refs. A run exists when its run ref exists (design 4.4); an ordinal alone is not a run.
    [[nodiscard]] std::optional<RunRef>      run_ref(std::uint64_t run_ordinal) const;
    [[nodiscard]] std::optional<RelationRef> relation_ref(RelationSubject subject) const;
    [[nodiscard]] std::optional<LineageRef>  lineage_ref(std::uint64_t lineage_ordinal) const;

    // Index rows.
    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const;
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const;
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                      std::string_view head_id_digest) const;
    [[nodiscard]] std::optional<GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                              std::uint64_t generation_ordinal) const;
    /// The latest relation segment sequence of a child: the last row of the child index for
    /// (owner, parent, child). The index keeps one row per relation segment that holds the child.
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, RelationSubject parent,
                                                             std::uint64_t child_run) const;
    /// Whether the child index holds the row of this relation segment for the child.
    [[nodiscard]] bool has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const;
    /// Every child of a parent with its latest relation segment sequence, ascending by child ordinal.
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>>
    children_of(std::uint64_t owner, RelationSubject parent) const;

    // Streams. kind must not be CoreThread (std::invalid_argument).
    [[nodiscard]] StreamHandle stream(StreamKind kind, std::uint64_t subject) const;
    /// First sequence stored in the v3 stream, or nullopt when empty.
    [[nodiscard]] std::optional<std::uint64_t> first_sequence(StreamKind kind, std::uint64_t subject) const;
    /// The head sequence of a stream as its ref says it; nullopt when the stream has no ref.
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(StreamKind kind, std::uint64_t subject) const;
    /// The head sequence with the head segment's stored header (the argument of record_v3::build_write_scope).
    [[nodiscard]] std::optional<StreamHead> head(StreamKind kind, std::uint64_t subject) const;

    /// A snapshot of the named streams for a reader that holds no lock: each stream's ref sequence and chain.
    [[nodiscard]] StreamSnapshotSource capture(std::initializer_list<StreamId> streams) const;
    [[nodiscard]] StreamSnapshotSource capture(const std::vector<StreamId>& streams) const;
    /// A snapshot for one point read of `target` (record_v3::assemble_point_read): the target's stream, and the streams
    /// that the target's stored peers column names. A target the layout does not hold captures its own stream only.
    [[nodiscard]] StreamSnapshotSource capture_point_read(const SegmentKey& target) const;

    /// A stage plans one transaction against this layout. The layout outlives its stages; a stage is used inside one
    /// critical section.
    [[nodiscard]] Stage begin_stage();

    /// For tests: a hook that runs before each step of a stage that allocates (FaultStep); it may throw.
    void set_fault_hook(FaultHook hook);

    /// Every table, ref, chain and index as one deterministic text, for tests and diagnostics.
    [[nodiscard]] std::string describe() const;

    [[nodiscard]] std::optional<GcState> gc_state(std::uint64_t owner) const;
    [[nodiscard]] std::vector<SegmentKey> owner_run_segments(std::uint64_t owner) const;
    void set_gc_edges_checked_for_testing(std::uint64_t owner, bool checked);
    void clear_edges_for_testing(std::uint64_t owner);
    [[nodiscard]] std::optional<SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                std::string_view digest) const;
    [[nodiscard]] bool                         has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                                     StreamKind       src_stream_kind,
                                                                     std::uint64_t    src_subject_ordinal,
                                                                     std::uint64_t    src_sequence,
                                                                     std::string_view blob_digest) const;
    [[nodiscard]] std::vector<SharedBlobRow>   shared_blobs_for_testing(std::uint64_t owner_ordinal) const;
    [[nodiscard]] std::vector<SegmentBlobEdge> segment_blob_edges_for_testing(std::uint64_t owner_ordinal) const;
    void                                       tamper_shared_blob_body_for_testing(std::uint64_t    owner_ordinal,
                                                                                   std::string_view digest,
                                                                                   std::string      new_body);
    void                                       erase_segment_blob_edge_for_testing(const SegmentBlobEdge& edge);
    [[nodiscard]] ProgramTransitionGcResult collect_garbage(
        std::uint64_t                     owner,
        const ProgramTransitionGcOptions& options = {},
        const MemoryV3GcHooks&            hooks   = {});

    struct State;

private:
    friend class Stage;
    std::unique_ptr<State> state_;
};

/// One transaction's changes, collected and then committed whole. Nothing in the layout changes before commit():
///   * the staging members only record, so a throw from any of them (or from a fault hook) leaves the layout as it
///     was; it leaves the stage as it was, too, so the caller may repeat the call or go on with the stage. A call that
///     is a caller error (std::invalid_argument) changes nothing either;
///   * a committed stage is closed: every staging member and check() throw std::invalid_argument on it, and commit()
///     returns false, so a committed stage never reports Ok again;
///   * check() compares every expected ref tuple with the current ref, checks every key and every invariant of the
///     rows, and, when all hold, allocates everything commit() needs;
///   * commit() applies the prepared changes with moves, swaps and node merges only. It allocates nothing and cannot
///     throw. It applies only a stage whose last check() was Ok, with the layout unchanged since: otherwise it
///     changes nothing and returns false. After the layout has changed it runs the actions registered with
///     after_commit (CommitAction): those may allocate, and must not throw.
/// Ordinals handed out by a stage are provisional until commit(): they continue the layout's counters, which only
/// commit() advances, so a stage that is discarded or refused leaves no ordinal behind.
class NEOGRAPH_PROGRAM_API Stage {
public:
    ~Stage();
    Stage(Stage&&) noexcept;
    Stage& operator=(Stage&&) noexcept;
    Stage(const Stage&) = delete;
    Stage& operator=(const Stage&) = delete;

    // Ordinals: the existing one when the table holds the key (or the stage already named it), else the next one.
    std::uint64_t owner_ordinal(std::string_view owner_scope);
    std::uint64_t run_ordinal(std::uint64_t owner, std::string_view run_id);
    std::uint64_t lineage_ordinal(std::uint64_t owner, std::string_view lineage_id);
    /// The relation stream of a run: its logical run's ordinal. `logical_run_id` is the run's logical run id when the
    /// run record sets one, else the run is its own logical run.
    RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                     std::optional<std::string_view> logical_run_id);
    /// Sets the run's lineage ordinal once. Setting the ordinal the run already has is a no-op; another ordinal
    /// is refused by check() when the layout holds the run, and by this call when the stage created it. A call for the
    /// ordinal the stage will create the run under (before run_ordinal() hands it out) is kept and becomes that run's
    /// lineage when the run is created; a call for an ordinal that no table holds and the stage never creates is
    /// refused by check() (UnknownOrdinal).
    void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal);

    /// Appends one segment. A stream takes at most one append per stage (std::invalid_argument for a second); the
    /// sequence is at least 1; kind is not CoreThread; child_run_ordinal belongs to relation segments and
    /// generation_ordinal to lineage segments; the peers must be valid for record_v3::encode_transaction_peers.
    /// Whether the sequence is the next one is for check().
    void append_segment(const SegmentKey& key, Segment segment, SegmentColumns columns = {});

    // Index rows. A digest is the key bytes the caller chose; the segment sequence names a segment this stage appends.
    void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                       std::uint64_t run_segment_sequence);
    void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                     std::uint64_t run_segment_sequence);
    void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                            std::uint64_t run_segment_sequence);
    void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                        const GenerationLocator& locator);
    void add_child(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                   std::uint64_t relation_segment_sequence);
    void add_segment_edge(const SegmentEdge& edge);
    void upsert_shared_blob(const SharedBlobRow& blob);
    void add_segment_blob_edge(const SegmentBlobEdge& edge);

    // Ref moves. `expected` is the tuple the stage was planned against, nullopt to create the ref; `next` is the ref
    // after the commit. A ref takes one move per stage (std::invalid_argument for a second). A run ref's expected
    // tuple has a fence, a relation or lineage ref's has none (std::invalid_argument otherwise).
    void move_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected, RunRef next);
    void move_relation_ref(RelationSubject subject, std::optional<RefTuple> expected, RelationRef next);
    void move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected, LineageRef next);

    // Read refs. A ref the transaction was planned from: `expected` is the tuple the plan read (nullopt when the ref did
    // not exist). check() compares unmoved read refs with the current ref as it does for a moved ref, and reports a
    // mismatch the same way without changing the ref. A run ref's expected tuple has a fence, a relation or lineage
    // ref's has none (std::invalid_argument otherwise). The same ref may be read more than once and may also be moved
    // when both expect the same tuple; differing expected tuples on a moved ref are refused with
    // VerdictKind::ConflictingRefExpectation.
    void expect_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected);
    void expect_relation_ref(RelationSubject subject, std::optional<RefTuple> expected);
    void expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected);

    /// Registers `action` to run once if this stage commits (commit() returned true), after the layout has changed. A
    /// stage that is dropped, refused by check() or declined by commit() never runs it. std::invalid_argument for a null
    /// action and for a committed stage; a throw (allocation) leaves the stage as it was.
    void after_commit(std::shared_ptr<const CommitAction> action);

    /// The serial of the layout this stage was begun on (MemoryV3Layout::serial()).
    [[nodiscard]] std::uint64_t layout_serial() const noexcept;

    /// Checks the stage against the layout as it is now. Every mismatching ref is collected, and while one exists
    /// nothing else is reported, so that a caller who must tell a fence mismatch from a sequence or head id mismatch
    /// sees them all. On Ok everything commit() needs is allocated.
    [[nodiscard]] StageVerdict check();

    /// Applies the stage. noexcept. False, with nothing changed, when check() was not Ok since the last staging call
    /// or the layout has changed since that check, or when the stage was committed already.
    [[nodiscard]] bool commit() noexcept;

    struct Impl;

private:
    friend class MemoryV3Layout;
    explicit Stage(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Store-neutral seam interfaces and their in-memory adapters (used by memory_v3_codec, memory_v3_reads, and SQLite v3).
// ---------------------------------------------------------------------------------------------------------------------

enum class SnapshotErrorReason : std::uint8_t {
    UncapturedStream = 1,
};

/// Raised when a captured `SegmentSource` snapshot is asked for a stream that was not captured.
class NEOGRAPH_PROGRAM_API SnapshotSourceError final : public std::logic_error {
public:
    SnapshotSourceError(SnapshotErrorReason reason, const std::string& message)
        : std::logic_error(message), reason_(reason) {}

    [[nodiscard]] SnapshotErrorReason reason() const noexcept { return reason_; }

private:
    SnapshotErrorReason reason_;
};

/// Non-body metadata columns of one stored segment, needed by readers to check index/subject consistency without
/// allocating or copying the segment body.
struct StoredSegmentColumns {
    std::optional<std::uint64_t> child_run_ordinal;
    std::optional<std::uint64_t> generation_ordinal;
    bool                         operator==(const StoredSegmentColumns&) const = default;
};

struct ReencodedStreamInfo {
    std::uint64_t                head_sequence = 0;
    std::optional<std::uint64_t> initial_sequence;
    bool                         operator==(const ReencodedStreamInfo&) const = default;
};

/// Ordinal allocation and subject mapping for one transaction plan.
class NEOGRAPH_PROGRAM_API V3OrdinalStage {
public:
    virtual ~V3OrdinalStage() = default;

    virtual std::uint64_t   owner_ordinal(std::string_view owner_scope) = 0;
    virtual std::uint64_t   run_ordinal(std::uint64_t owner, std::string_view run_id) = 0;
    virtual std::uint64_t   lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) = 0;
    virtual RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                             std::optional<std::string_view> logical_run_id) = 0;
};

/// Full write-staging interface driven by `plan_v3_*` and `apply_v3_write_plan`.
class NEOGRAPH_PROGRAM_API V3Stage : public V3OrdinalStage {
public:
    virtual void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) = 0;
    virtual void append_segment(const SegmentKey& key, Segment segment, SegmentColumns columns = {}) = 0;

    virtual void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                               std::uint64_t run_segment_sequence) = 0;
    virtual void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                             std::uint64_t run_segment_sequence) = 0;
    virtual void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                                    std::uint64_t run_segment_sequence) = 0;
    virtual void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                                const GenerationLocator& locator) = 0;
    virtual void add_child(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                           std::uint64_t relation_segment_sequence) = 0;
    virtual void add_segment_edge(const SegmentEdge& edge) = 0;
    virtual void upsert_shared_blob(const SharedBlobRow& blob) {
        (void)blob;
        throw std::logic_error("shared_blob staging not supported by this V3Stage");
    }
    virtual void add_segment_blob_edge(const SegmentBlobEdge& edge) {
        (void)edge;
        throw std::logic_error("segment_blob_edge staging not supported by this V3Stage");
    }

    virtual void move_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected, RunRef next) = 0;
    virtual void move_relation_ref(RelationSubject subject, std::optional<RefTuple> expected, RelationRef next) = 0;
    virtual void move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected, LineageRef next) = 0;

    virtual void expect_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected) = 0;
    virtual void expect_relation_ref(RelationSubject subject, std::optional<RefTuple> expected) = 0;
    virtual void expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected) = 0;

    virtual void after_commit(std::shared_ptr<const CommitAction> action) = 0;
    [[nodiscard]] virtual std::uint64_t layout_serial() const noexcept = 0;
};

/// 1:1 adapter exposing an in-memory `Stage` as a `V3Stage`.
class NEOGRAPH_PROGRAM_API MemoryV3StageAdapter final : public V3Stage {
public:
    explicit MemoryV3StageAdapter(Stage& stage) noexcept : stage_(&stage) {}

    std::uint64_t   owner_ordinal(std::string_view owner_scope) override;
    std::uint64_t   run_ordinal(std::uint64_t owner, std::string_view run_id) override;
    std::uint64_t   lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) override;
    RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                     std::optional<std::string_view> logical_run_id) override;

    void set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) override;
    void append_segment(const SegmentKey& key, Segment segment, SegmentColumns columns = {}) override;

    void add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                       std::uint64_t run_segment_sequence) override;
    void add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                     std::uint64_t run_segment_sequence) override;
    void add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                            std::uint64_t run_segment_sequence) override;
    void add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                        const GenerationLocator& locator) override;
    void add_child(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                   std::uint64_t relation_segment_sequence) override;
    void add_segment_edge(const SegmentEdge& edge) override;
    void upsert_shared_blob(const SharedBlobRow& blob) override;
    void add_segment_blob_edge(const SegmentBlobEdge& edge) override;

    void move_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected, RunRef next) override;
    void move_relation_ref(RelationSubject subject, std::optional<RefTuple> expected, RelationRef next) override;
    void move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected, LineageRef next) override;

    void expect_run_ref(std::uint64_t run_ordinal, std::optional<RefTuple> expected) override;
    void expect_relation_ref(RelationSubject subject, std::optional<RefTuple> expected) override;
    void expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<RefTuple> expected) override;

    void after_commit(std::shared_ptr<const CommitAction> action) override;
    [[nodiscard]] std::uint64_t layout_serial() const noexcept override;

private:
    Stage* stage_;
};

/// RAII scope holding one consistent read snapshot across multiple `V3LayoutSource` statements.
class NEOGRAPH_PROGRAM_API V3ReadScope {
public:
    virtual ~V3ReadScope() = default;
    virtual void finish() = 0;
};

class V3LayoutSource;
class V3LayoutReadScope;

/// Capability token proving the caller holds an active `V3LayoutReadScope` for direct layout reads and planning.
class NEOGRAPH_PROGRAM_API V3ScopedLayout final {
public:
    [[nodiscard]] const V3LayoutSource& source() const noexcept { return *source_; }
    [[nodiscard]] const V3LayoutSource* operator->() const noexcept { return source_; }
    [[nodiscard]] const V3LayoutSource& operator*() const noexcept { return *source_; }

private:
    friend class V3LayoutReadScope;
    explicit constexpr V3ScopedLayout(const V3LayoutSource& source) noexcept : source_(&source) {}
    const V3LayoutSource* source_;
};

/// Store-neutral read view of a v3 layout: ordinals, refs, index rows, and stream/segment access.
class NEOGRAPH_PROGRAM_API V3LayoutSource {
public:
    virtual ~V3LayoutSource() = default;

    [[nodiscard]] virtual std::uint64_t                serial() const noexcept = 0;
    [[nodiscard]] virtual bool                         has_external_writers() const noexcept { return false; }
    [[nodiscard]] virtual bool                         validates_external_segment_existence() const noexcept {
        return true;
    }
    [[nodiscard]] virtual bool                         has_complete_ordinal_table() const noexcept { return true; }
    /// Whether data_version() tells when another writer changed the layout. A layout that has other writers and no
    /// such counter answers false: a kept entry of it carries no data version and is used only after every segment it
    /// was built from has been fetched and compared by digest, on every use.
    [[nodiscard]] virtual bool                         has_data_version() const noexcept { return true; }
    [[nodiscard]] virtual std::optional<std::uint64_t> data_version() const { return std::nullopt; }
    /// Monotonic invalidation version for local in-memory layouts without external writers (`!has_external_writers()`).
    [[nodiscard]] virtual std::optional<std::uint64_t> local_invalidation_version() const { return std::nullopt; }
    [[nodiscard]] virtual std::unique_ptr<V3ReadScope> open_read_scope() const { return nullptr; }

    [[nodiscard]] virtual std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                                    std::string_view lineage_id) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const = 0;
    [[nodiscard]] virtual bool                         has_owner(std::uint64_t owner_ordinal) const = 0;
    [[nodiscard]] virtual std::uint64_t                next_ordinal(OrdinalSpace space) const = 0;

    [[nodiscard]] virtual std::optional<RunRef>      run_ref(std::uint64_t run_ordinal) const = 0;
    [[nodiscard]] virtual std::optional<RelationRef> relation_ref(RelationSubject subject) const = 0;
    [[nodiscard]] virtual std::optional<LineageRef>  lineage_ref(std::uint64_t lineage_ordinal) const = 0;

    [[nodiscard]] virtual std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                         std::string_view effect_id_digest) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                                       std::string_view lineage_head_digest) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                              std::string_view head_id_digest) const = 0;
    [[nodiscard]] virtual std::optional<GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                                      std::uint64_t generation_ordinal) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t> child_segment(std::uint64_t owner, RelationSubject parent,
                                                                     std::uint64_t child_run) const = 0;
    [[nodiscard]] virtual bool has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                             std::uint64_t relation_segment_sequence) const = 0;
    [[nodiscard]] virtual std::vector<std::pair<std::uint64_t, std::uint64_t>>
    children_of(std::uint64_t owner, RelationSubject parent) const = 0;

    [[nodiscard]] virtual std::optional<StoredSegmentColumns> segment_columns(const SegmentKey& key) const = 0;
    [[nodiscard]] virtual std::optional<std::uint64_t>        first_sequence(StreamKind kind, std::uint64_t subject) const;
    [[nodiscard]] virtual std::optional<std::uint64_t>        head_sequence(StreamKind kind, std::uint64_t subject) const = 0;
    [[nodiscard]] virtual std::optional<StreamHead>           head(StreamKind kind, std::uint64_t subject) const = 0;
    [[nodiscard]] virtual std::unique_ptr<record_v3::SegmentSource>
    open_write_source(std::span<const StreamId> streams) const = 0;
    [[nodiscard]] virtual std::unique_ptr<record_v3::SegmentSource>
    open_point_read_source(const SegmentKey& target) const = 0;
    [[nodiscard]] virtual std::unique_ptr<record_v3::SegmentSource>
    open_replay_source(StreamId stream) const;
    [[nodiscard]] virtual std::optional<ReencodedStreamInfo> reencoded_stream_info(StreamId stream) const {
        (void)stream;
        return std::nullopt;
    }
    [[nodiscard]] virtual std::optional<SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                        std::string_view digest) const {
        (void)owner_ordinal;
        (void)digest;
        return std::nullopt;
    }
    [[nodiscard]] virtual bool has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                     StreamKind       src_stream_kind,
                                                     std::uint64_t    src_subject_ordinal,
                                                     std::uint64_t    src_sequence,
                                                     std::string_view blob_digest) const {
        (void)owner_ordinal;
        (void)src_stream_kind;
        (void)src_subject_ordinal;
        (void)src_sequence;
        (void)blob_digest;
        return false;
    }
};

/// Owns a `V3ReadScope` over an lvalue `V3LayoutSource` and yields the `V3ScopedLayout` capability for its lifetime.
class NEOGRAPH_PROGRAM_API V3LayoutReadScope final {
public:
    explicit V3LayoutReadScope(const V3LayoutSource& source) : source_(&source), scope_(source.open_read_scope()) {}
    explicit V3LayoutReadScope(const V3LayoutSource&&) = delete;
    V3LayoutReadScope(const V3LayoutReadScope&)            = delete;
    V3LayoutReadScope& operator=(const V3LayoutReadScope&) = delete;
    V3LayoutReadScope(V3LayoutReadScope&&)                 = delete;
    V3LayoutReadScope& operator=(V3LayoutReadScope&&)      = delete;
    ~V3LayoutReadScope()                                   = default;

    [[nodiscard]] V3ScopedLayout layout() const& noexcept { return V3ScopedLayout(*source_); }
    V3ScopedLayout               layout() const&& = delete;

    void finish() {
        if (scope_ && !finished_) {
            scope_->finish();
            finished_ = true;
        }
    }

private:
    const V3LayoutSource*        source_;
    std::unique_ptr<V3ReadScope> scope_;
    bool                         finished_ = false;
};

/// Executes `fn(scoped_layout)` inside a `V3LayoutReadScope` and finishes the scope cleanly on return.
template <typename Fn>
auto with_v3_read_scope(const V3LayoutSource& source, Fn&& fn) {
    V3LayoutReadScope scope(source);
    if constexpr (std::is_void_v<decltype(std::forward<Fn>(fn)(scope.layout()))>) {
        std::forward<Fn>(fn)(scope.layout());
        scope.finish();
    } else {
        auto result = std::forward<Fn>(fn)(scope.layout());
        scope.finish();
        return result;
    }
}

/// 1:1 adapter exposing a `MemoryV3Layout` as a `V3LayoutSource`.
class NEOGRAPH_PROGRAM_API MemoryV3LayoutAdapter final : public V3LayoutSource {
public:
    explicit MemoryV3LayoutAdapter(const MemoryV3Layout& layout) noexcept : layout_(&layout) {}

    [[nodiscard]] std::uint64_t                serial() const noexcept override;
    [[nodiscard]] std::optional<std::uint64_t> local_invalidation_version() const override;

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override;
    [[nodiscard]] bool                         has_owner(std::uint64_t owner_ordinal) const override;
    [[nodiscard]] std::uint64_t                next_ordinal(OrdinalSpace space) const override;

    [[nodiscard]] std::optional<RunRef>      run_ref(std::uint64_t run_ordinal) const override;
    [[nodiscard]] std::optional<RelationRef> relation_ref(RelationSubject subject) const override;
    [[nodiscard]] std::optional<LineageRef>  lineage_ref(std::uint64_t lineage_ordinal) const override;

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                               std::string_view lineage_head_digest) const override;
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                      std::string_view head_id_digest) const override;
    [[nodiscard]] std::optional<GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                              std::uint64_t generation_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, RelationSubject parent,
                                                             std::uint64_t child_run) const override;
    [[nodiscard]] bool has_child_row(std::uint64_t owner, RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override;
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>>
    children_of(std::uint64_t owner, RelationSubject parent) const override;

    [[nodiscard]] std::optional<StoredSegmentColumns> segment_columns(const SegmentKey& key) const override;
    [[nodiscard]] std::optional<std::uint64_t>        first_sequence(StreamKind kind, std::uint64_t subject) const override;
    [[nodiscard]] std::optional<std::uint64_t>        head_sequence(StreamKind kind, std::uint64_t subject) const override;
    [[nodiscard]] std::optional<StreamHead>           head(StreamKind kind, std::uint64_t subject) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource>
    open_write_source(std::span<const StreamId> streams) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource>
    open_point_read_source(const SegmentKey& target) const override;
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource>
    open_replay_source(StreamId stream) const override;
    [[nodiscard]] std::optional<SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                std::string_view digest) const override;
    [[nodiscard]] bool                         has_segment_blob_edge(std::uint64_t    owner_ordinal,
                                                                     StreamKind       src_stream_kind,
                                                                     std::uint64_t    src_subject_ordinal,
                                                                     std::uint64_t    src_sequence,
                                                                     std::string_view blob_digest) const override;

private:
    const MemoryV3Layout* layout_;
};

/// Ordering over integer-and-string keys used by staged and in-memory layout maps.
struct V3KeyLess {
    template <class K>
    bool operator()(const K& a, const K& b) const noexcept {
        return a < b;
    }
};

struct GcSegmentSnapshot {
    SegmentKey                   key;
    std::uint64_t                frame_start = 0;
    std::vector<TransactionPeer> peers;
};

struct GcReachabilityResult {
    std::set<SegmentKey> durable;
    std::set<SegmentKey> live_reach;
};

/// Computes `durable` and `Reach(live_roots) U (quarantined ∩ durable)` using whole-frame closure,
/// stored `edges`, and segment `peers`.
[[nodiscard]] NEOGRAPH_PROGRAM_API GcReachabilityResult compute_gc_reachability(
    std::span<const GcSegmentSnapshot>  segments,
    const std::set<SegmentEdge, V3KeyLess>& edges,
    std::span<const SegmentKey>         live_roots,
    const std::set<SegmentKey>&         quarantined);

/// Computes the unique largest victim subset V ⊆ (candidates ∩ live.durable) disjoint from `live.live_reach`,
/// closed under whole frames, and having zero incoming edges or peers from `(live.durable \ V)`.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<SegmentKey> compute_safe_gc_victims(
    std::span<const GcSegmentSnapshot>  segments,
    const std::set<SegmentEdge, V3KeyLess>& edges,
    const GcReachabilityResult&         live,
    const std::set<SegmentKey>&         candidates);

struct V3OwnerIdKey {
    std::uint64_t owner = 0;
    std::string   id;
    std::strong_ordering operator<=>(const V3OwnerIdKey&) const = default;
    bool                 operator==(const V3OwnerIdKey&) const  = default;
};

struct V3RunDigestKey {
    std::uint64_t owner = 0;
    std::uint64_t run   = 0;
    std::string   digest;
    std::strong_ordering operator<=>(const V3RunDigestKey&) const = default;
    bool                 operator==(const V3RunDigestKey&) const  = default;
};

struct V3GenerationKey {
    std::uint64_t owner      = 0;
    std::uint64_t lineage    = 0;
    std::uint64_t generation = 0;
    std::strong_ordering operator<=>(const V3GenerationKey&) const = default;
    bool                 operator==(const V3GenerationKey&) const  = default;
};

struct V3ChildKey {
    std::uint64_t owner    = 0;
    std::uint64_t parent   = 0;
    std::uint64_t child    = 0;
    std::uint64_t sequence = 0;
    std::strong_ordering operator<=>(const V3ChildKey&) const = default;
    bool                 operator==(const V3ChildKey&) const  = default;
};

struct V3RunRow {
    std::uint64_t                owner = 0;
    std::optional<std::uint64_t> lineage;
};

struct V3LineageRow {
    std::uint64_t owner = 0;
};

struct V3StagedAppend {
    SegmentKey                           key;
    std::shared_ptr<const SegmentRecord> record;
};

template <class Ref>
struct V3RefMove {
    std::uint64_t           subject = 0;
    std::optional<RefTuple> expected;
    Ref                     next;
};

struct V3ReadRef {
    StreamKind              kind    = StreamKind::Run;
    std::uint64_t           subject = 0;
    std::optional<RefTuple> expected;
};

/// Backend-neutral staged state checked by `validate_v3_stage` before committing.
struct V3StageState {
    std::uint64_t                                           base_owner   = 0;
    std::uint64_t                                           base_run     = 0;
    std::uint64_t                                           base_lineage = 0;
    std::map<std::string, std::uint64_t, V3KeyLess>         new_owners;
    std::map<V3OwnerIdKey, std::uint64_t, V3KeyLess>        new_run_keys;
    std::map<V3OwnerIdKey, std::uint64_t, V3KeyLess>        new_lineage_keys;
    std::map<std::uint64_t, V3RunRow, V3KeyLess>            new_runs;
    std::map<std::uint64_t, V3LineageRow, V3KeyLess>        new_lineages;
    std::map<std::uint64_t, std::uint64_t, V3KeyLess>       lineage_sets;
    std::map<StreamId, V3StagedAppend, V3KeyLess>           appends;
    std::map<V3RunDigestKey, std::uint64_t, V3KeyLess>      effects;
    std::map<V3RunDigestKey, std::uint64_t, V3KeyLess>      capsules;
    std::map<V3RunDigestKey, std::uint64_t, V3KeyLess>      synthesis;
    std::map<V3GenerationKey, GenerationLocator, V3KeyLess> generations;
    std::set<V3ChildKey, V3KeyLess>                         children;
    std::set<SegmentEdge, V3KeyLess>                        edges;
    std::map<SharedBlobKey, SharedBlobRow, V3KeyLess>       shared_blobs;
    std::set<SegmentBlobEdge, V3KeyLess>                    segment_blob_edges;
    std::optional<IndexKind>                                duplicate_key;
    std::vector<V3RefMove<RunRef>>                          run_moves;
    std::vector<V3RefMove<RelationRef>>                     relation_moves;
    std::vector<V3RefMove<LineageRef>>                      lineage_moves;
    std::vector<V3ReadRef>                                  read_refs;
};

/// True when `staged` moves `(kind, subject)`.
[[nodiscard]] NEOGRAPH_PROGRAM_API bool stage_moves_ref(const V3StageState& staged, StreamKind kind,
                                                        std::uint64_t subject) noexcept;

/// Checks stage-internal ref expectations against moves on the same `(kind, subject)` before any layout read.
[[nodiscard]] NEOGRAPH_PROGRAM_API StageVerdict validate_v3_stage_expectations(const V3StageState& staged);

/// Validates staged v3 changes against `source` using the shared layout invariants.
[[nodiscard]] NEOGRAPH_PROGRAM_API StageVerdict validate_v3_stage(const V3LayoutSource& source,
                                                                  const V3StageState&   staged);

}  // namespace neograph::program::detail::memory_v3

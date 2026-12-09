#pragma once

// The writer and the reader of the v3 in-memory store over the layout of memory_v3_layout.h (design 3.1, 3.3, 3.5, 4.1 to
// 4.4, 6.0 and 6.1), for the uncompressed codec. A writer turns one validated transaction (a publication with its plan,
// a takeover, a standalone relation write) into the segments, columns, peers, index rows and ref moves of one Stage; a
// reader turns a stored segment back into typed values and compares every column with the decoded body.
//
// The component includes no compression header, directly or through the headers it includes (memory_v3_layout.h,
// record_v3_stream.h, record_v3_tuple.h, record_v3_typed.h, record_v3_segment.h, record_v3_peers.h, record_v3_schema.h),
// so a build without the compression library builds it unchanged. A write codec that names a streamed construction is
// refused when the codec object is built.
//
// LOCKING. The component takes no lock of the store; its user holds the store's mutex.
//   * plan_*, write_* and apply_write_plan read the layout (heads, refs, streams) and build a Stage: under the mutex.
//   * read_* and replay_* read the layout (a snapshot of the streams, the refs, the ordinal tables and the index rows
//     for the column checks) and decode: they run under the mutex for the whole call. The decoding itself needs only
//     the snapshot.
//   * "Under the mutex" means the store's mutex, or a gate that keeps every write out for the whole call (the in-memory
//     store's write gate, which its shadow check holds while it reads); any number of reads may run together under a
//     gate, none runs with a write. Every call of this component, reads included, needs one of the two, because a
//     lookup of a kept scope compares the key with the layout's refs, which only that protects.
//   * The kept scopes (see below) are the one state the codec holds, and a read writes it: a read that builds a head's
//     frame from the stored segments puts it in the table, and every read raises the counters. The table has a lock of
//     its own, taken only for one lookup or one update and released before anything else is called, so that reads
//     running together under a gate do not race on it. A kept frame is immutable and shared: a frame a lookup answered
//     stays valid, and equal to what the stored segments give, after the table forgets it. A commit advances the table
//     from inside Stage::commit(), under the mutex, through a CommitAction that cannot fail the commit: if it cannot
//     update the table the old entry stays, whose key then names an older head than the layout's and is not used.
//
// KEPT SCOPES. For each stream the codec keeps the checked visible entries that the scope of the stream's next segment
// is made of: the stream's first segment and the segments of the open restart frame through the head, as one checked
// run per segment (record_v3::CheckedFrame). A write takes the scope of the stream's next segment from it, and a read of
// the stream's head takes the head's own scope from it (the runs before the head), when the key of the kept entry equals
// the stream's current head: the layout's serial, the stream, the ref's sequence and head id, and the head's stored
// profile id and index in its frame. Otherwise the scope is built from the stored segments (one check for each visible
// entry of the walk) and, for a write, kept by the commit that follows. A key that does not match can only cost that time: the kept
// frame is never used for a head it does not name. A committed write advances the entry with the visible entries the
// encoder produced for the segment, without decoding the bytes it wrote; when a committed publication leaves the run in a
// final continuation state (`transition::is_final`), the run stream's kept entry is removed after the commit instead of
// being advanced. An entry changes only when the stage that holds
// the write commits: a refused plan, a failed check(), a declined commit or a throw at a fault step leave it as it was.
// At most KeptScopeOptions::budget_bytes bytes of kept frames, with the head contents beside them (RunHeadContent), are
// held, the one used least recently going first; a frame that alone exceeds the budget is not kept, nor a content that
// does not fit beside its frame. Keeping on a read
// never fails the read: whatever goes wrong there, nothing is kept and the read's own result stands. An advance is held to
// the layout and the bytes of the stage that would commit it (KeptAdvance::made_for).
//
// WHAT A TRANSACTION IS PLANNED AGAINST. The expected tuple of each ref move comes from the typed state the transaction
// was validated against (the request's expected head and fence, the lineage head the new head names as its
// predecessor, the relation heads the plan was made from), never from the layout. The layout is read only for what the
// typed state does not hold (a lineage stream's own counter) and the plan refuses, with std::invalid_argument, a layout
// that disagrees with the typed state at plan time. Between planning and check() the stage's own compare-and-swap
// refuses a ref that moved.
// The refs that validation READ and the write does not move are held the same way: the validation's result carries them
// (the run's own relation head for a publication, the parent's run head for a relation write, the lineage a takeover
// was prepared with), the plan refuses a layout that is not at them (OwnRelationRefDisagrees, ParentRunRefDisagrees,
// RunLineageDisagrees), and lists them in WritePlan::read_refs, which apply_write_plan hands to the stage, whose check()
// refuses a ref that moved since, as it does for a moved ref. A transaction validated without those reads (a plan that
// carries none) is held to the refs it moves only.

#include "memory_v3_layout.h"
#include "record_v3_typed.h"
#include "transition_validator.h"

#include <neograph/api.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {
class ContextCache;
}  // namespace neograph::program::detail::record_v3

namespace neograph::program::detail::memory_v3 {

/// The key an index row is stored under for an id: the SHA-256 digest of the id's text, as raw bytes. The writer and the
/// reader use this one function for the effect-id, capsule and synthesis-head rows.
NEOGRAPH_PROGRAM_API std::string index_digest(std::string_view id);

// ---------------------------------------------------------------------------------------------------------------------
// Refusals. A refused transaction and a stored segment that contradicts itself are told apart from a decode refusal
// (a RecordV3Error) and from each other by the type, and each by its reason.
// ---------------------------------------------------------------------------------------------------------------------

/// Why a transaction cannot be written.
enum class RefusalReason : std::uint8_t {
    OwnerMismatch,                // the request's owner is not the run record's
    NoCanonicalPublication,       // the request holds no canonical publication
    PublicationJournalMismatch,   // the vouched publication text names another journal record than the typed publication
    GenerationWithoutLineage,     // a generation without a lineage head
    GenerationLineageMismatch,    // the generation names another lineage than the lineage head
    ForkAndReplay,                // a fork source and a replay source in one transaction
    SourceWithoutOwnLineage,      // a source lineage without the run's own lineage
    SourceIsOwnLineage,           // the source lineage is the run's own
    RelationRowWithoutHead,       // a relation row without its head
    RelationNamesOtherParent,     // a relation row and its head name another parent or owner
    ClosedHeadNotOwn,             // the closed relation head is not the run's own
    TwoRelationWritesToOneSet,    // the parent's write and the run's close name one set
    CapsuleRunMismatch,           // the capsule's source run is not the run
    RunSequenceMismatch,          // the run stream's next sequence is not the journal record's
    RunRefDisagrees,              // the layout's run ref is not the head the transaction was validated against
    LeaseDisagrees,               // the layout's lease is not the lease the transaction was validated against
    LineageExistenceDisagrees,    // the head's predecessor and the layout's lineage ref disagree about existence
    LineageRefDisagrees,          // the layout's lineage ref is not the head's predecessor
    RelationEpoch,                // a relation head's epoch is not its predecessor's + 1
    RelationSequence,             // the relation stream's next sequence is not the head's epoch
    RelationRefDisagrees,         // the layout's relation ref is not the head the write was planned from
    KeptLeaseDiffers,             // the next lease has the id of the expected lease and another content
    OwnRelationRefDisagrees,      // the layout's ref of the run's own relation set is not the head validation read
    RunLineageDisagrees,          // the layout's lineage of the run is not the one the takeover was validated against
    ParentRunRefDisagrees,        // the layout's ref of the parent run is not the head the relation write was planned from
};

/// A transaction the writer refuses: the layout or the request contradicts the typed state it was validated against, or
/// the transaction has a shape the layout cannot hold. The reasons up to CapsuleRunMismatch are decided from the request
/// alone, before the plan touches its stage; the others are decided after the plan named its subjects in the stage.
class NEOGRAPH_PROGRAM_API WriteRefused : public std::invalid_argument {
public:
    WriteRefused(RefusalReason reason, const std::string& message) : std::invalid_argument(message), reason_(reason) {}
    [[nodiscard]] RefusalReason reason() const noexcept { return reason_; }

private:
    RefusalReason reason_;
};

/// Which column or row of a stored segment contradicts its body.
enum class CorruptReason : std::uint8_t {
    SegmentNotHeld,           // the layout holds no such segment
    UnknownFormat,            // an entry names a format the schema does not declare
    DuplicateEntry,           // a segment holds two entries of a kind that holds one
    MissingEntry,             // a segment lacks an entry it must hold
    BeyondRef,                // the segment is above its stream's ref
    NoTableRow,               // the subject has no row in the ordinal tables
    JournalSequence,          // the journal record's sequence is not the segment's
    JournalHead,              // the run record's journal head is not the journal record
    OwnerMismatch,            // a record's owner is not the subject's owner
    SubjectMismatch,          // a record's run, lineage or parent is not the segment's subject
    RefHeadId,                // the ref's head id is not the head record's
    RefFence,                 // the ref's fence is not the journal record's
    LeaseColumns,             // the ref's lease columns and the segment's lease entry disagree
    CommandColumn,            // the ref's latest-command column and the segment's commands disagree
    EffectRow,                // an effect id's index row does not name the segment
    SynthesisRow,             // a synthesis head's index row does not name the segment
    CapsuleRow,               // the capsule index row does not name the segment
    RunLineageColumn,         // the run's lineage ordinal is not its lineage head's lineage
    GenerationRow,            // the generation index row does not name the segment
    GenerationPeer,           // the generation row names a lineage segment that is not a peer
    GenerationColumn,         // the generation ordinal column is not the generation's
    GenerationRecord,         // the generation names another lineage than the head, or the row's run segment lacks it
    RelationEpoch,            // the head's epoch is not the segment's sequence
    ChildColumn,              // the child run ordinal column and the row's child disagree
    ChildRow,                 // the child index has no row for this segment
    RowParent,                // the row names another parent than the head
    JournalChain,             // a journal record does not follow its predecessor
    FenceDecreased,           // a fence went down along the stream
    TakeoverLineage,          // the run's lineage head does not bind the takeover
    IndexRowRecord,           // an index row names a segment that does not hold the record it is keyed by
    PeerSubject,              // a lineage peer names a lineage that none of the publication's lineage heads belongs to
};

/// A stored segment that contradicts its columns or its index rows (the reader's "corrupt": std::invalid_argument, as the
/// stores throw for a stored record that contradicts itself).
class NEOGRAPH_PROGRAM_API StoredSegmentCorrupt : public std::invalid_argument {
public:
    StoredSegmentCorrupt(CorruptReason reason, const std::string& message) : std::invalid_argument(message), reason_(reason) {}
    [[nodiscard]] CorruptReason reason() const noexcept { return reason_; }

private:
    CorruptReason reason_;
};

// ---------------------------------------------------------------------------------------------------------------------
// The write plan: plain data that apply_write_plan turns into the calls of a Stage.
// ---------------------------------------------------------------------------------------------------------------------

/// The advance (or release when a run ends) of a stream's kept scope that a planned segment carries. It runs only for
/// the bytes it was made from.
class NEOGRAPH_PROGRAM_API KeptAdvance : public CommitAction {
public:
    /// Whether the action was made for the layout with `layout_serial` and for `segment`, the same header and body bytes.
    /// The one place where a kept-scope action is held to the layout and the bytes of the stage that would commit it.
    [[nodiscard]] virtual bool          made_for(const Segment& segment, std::uint64_t layout_serial) const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t layout_serial() const noexcept = 0;
};

struct PlannedSegment {
    SegmentKey                              key;
    Segment                                 segment;
    SegmentColumns                          columns;  // the peers in the order the stored column will sort them
    std::vector<record_v3::SegmentEntry>    entries;  // what the segment holds, for diagnostics and tests
    /// Advances or releases the kept scope of the segment's stream when the stage that appends the segment commits, if
    /// the segment is still the one it was made from and the stage is of the layout it was made against
    /// (apply_write_plan asks); null for a segment that keeps nothing.
    std::shared_ptr<const KeptAdvance>      kept;
    /// Promotes the streamed frame compressor into the writer's ContextCache after the commit is published; null when
    /// the segment was written uncompressed or belongs to a closing stream.
    std::shared_ptr<const CommitAction>     stream_promote;
    /// Deduplicated 32-byte shared-blob digests referenced by entries in this segment.
    std::vector<std::string>                blob_digests;
};
struct PlannedDigestRow {
    std::uint64_t owner = 0;
    std::uint64_t run = 0;
    std::string   digest;
    std::uint64_t run_segment_sequence = 0;
};
struct PlannedGenerationRow {
    std::uint64_t     owner = 0;
    std::uint64_t     lineage = 0;
    std::uint64_t     generation = 0;
    GenerationLocator locator;
};
struct PlannedChildRow {
    std::uint64_t   owner = 0;
    RelationSubject parent;
    std::uint64_t   child_run = 0;
    std::uint64_t   relation_segment_sequence = 0;
};
struct PlannedRunMove {
    std::uint64_t           run = 0;
    std::optional<RefTuple> expected;
    RunRef                  next;
};
struct PlannedRelationMove {
    RelationSubject         subject;
    std::optional<RefTuple> expected;
    RelationRef             next;
};
struct PlannedLineageMove {
    std::uint64_t           lineage = 0;
    std::optional<RefTuple> expected;
    LineageRef              next;
};

/// A ref the transaction was planned from and does not move: the stage holds it at `expected` (none: absent) when it is
/// checked, as it holds the refs the transaction moves.
struct PlannedReadRef {
    StreamKind              kind = StreamKind::Run;
    std::uint64_t           subject = 0;
    std::optional<RefTuple> expected;
};

struct WritePlan {
    std::vector<PlannedSegment>                        segments;
    std::vector<PlannedDigestRow>                      effect_rows;
    std::vector<PlannedDigestRow>                      capsule_rows;
    std::vector<PlannedDigestRow>                      synthesis_rows;
    std::vector<PlannedGenerationRow>                  generation_rows;
    std::vector<PlannedChildRow>                       child_rows;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> run_lineages;  // (run ordinal, lineage ordinal), set once
    std::vector<PlannedRunMove>                        run_moves;
    std::vector<PlannedRelationMove>                   relation_moves;
    std::vector<PlannedLineageMove>                    lineage_moves;
    std::vector<PlannedReadRef>                        read_refs;  // read by the validation, not moved by the write
    std::vector<SegmentEdge>                           edges;
    bool                                               vouched = false;  // every encoder call of the plan took VouchedText
    std::vector<record_v3::StagedSharedBlob>           staged_blobs;
    std::vector<SharedBlobRow>                         shared_blobs;
    std::vector<SegmentBlobEdge>                       segment_blob_edges;
};

/// A validated publication: the request the validator accepted, the plan it filled, and the relation heads that plan was
/// made from (the heads the validator read for the parent's set and for the run's own set; none when the set had no
/// head).
struct PublicationWrite {
    const transition::TransitionRequest&               request;
    const transition::TransitionPlan&                  plan;
    std::optional<ProgramChildRelationHead>            parent_relation_before;
    std::optional<ProgramChildRelationHead>            own_relation_before;
    bool                                               seed_run_from_v2            = false;
    bool                                               seed_own_lineage_from_v2    = false;
    bool                                               seed_source_lineage_from_v2 = false;
    bool                                               seed_parent_relation_from_v2 = false;
    bool                                               seed_own_relation_from_v2   = false;
    bool                                               own_relation_read_is_v2     = false;
    std::optional<ProgramResult>                       v2_head_terminal_result     = std::nullopt;
};

/// A validated takeover: the records prepare_takeover made. `expected_lease` is the lease the takeover ends, if any.
struct TakeoverWrite {
    std::string_view                         owner_scope;
    std::string_view                         expected_journal_head;
    std::uint64_t                            expected_fence = 0;
    const transition::TakeoverPublication&   takeover;
    const ProgramExecutionLease*             expected_lease          = nullptr;
    bool                                     seed_run_from_v2        = false;
    bool                                     seed_lineage_from_v2    = false;
    std::optional<ProgramResult>             v2_head_terminal_result = std::nullopt;
};

/// A validated standalone relation write (an insert or an update outside any publication): the row and head the plan
/// made, and the head it was made from. `parent_run` is the parent's run head the validation read (the plan's
/// parent_read), which the write does not move; none when validation read no parent run.
struct RelationWrite {
    std::string_view                         owner_scope;
    const ProgramChildRelation&              row;
    const ProgramChildRelationHead&          head;
    std::optional<ProgramChildRelationHead>  head_before;
    std::optional<transition::RunRefRead>    parent_run;
    bool                                     seed_relation_from_v2 = false;
    bool                                     parent_run_is_v2      = false;
};

// ---------------------------------------------------------------------------------------------------------------------
// The stored forms, decoded.
// ---------------------------------------------------------------------------------------------------------------------

struct TakeoverContent {
    ProgramRunRecord     run_record;
    ProgramJournalRecord journal_record;
};

/// One run segment. A publication segment has `publication`; a takeover segment has `takeover`.
struct RunSegmentContent {
    std::uint64_t                                     sequence = 0;
    std::optional<ProgramTransitionPublication>       publication;
    std::optional<std::string>                        publication_text;  // the rebuilt text of the publication entry
    std::optional<TakeoverContent>                    takeover;
    std::optional<ProgramExecutionLease>              lease;
    std::optional<GraphMigrationCapsule>              capsule;
    std::vector<record_v3::TransactionPeer>           peers;
    bool                                              is_reencoded_head = false;
    std::vector<ProgramEvent>                         archived_events;
    std::vector<ProgramEffectOutboxEntry>             archived_effects;
    std::vector<ProgramJavaScriptCommandJournalEntry> archived_commands;
    std::vector<ProgramContextPublication>            archived_context_publications;
    std::vector<ProgramChildSynthesisRecord>          archived_child_synthesis_records;
    std::vector<HookOutboxEntry>                      archived_hook_outbox_entries;
    std::vector<GraphMigrationCapsule>                archived_capsules;
    std::optional<MigrationPlan>                      archived_migration_plan;

    [[nodiscard]] NEOGRAPH_PROGRAM_API const ProgramJournalRecord& journal() const;
    [[nodiscard]] NEOGRAPH_PROGRAM_API const ProgramRunRecord&     run() const;
};

struct LineageSegmentContent {
    std::uint64_t                       sequence = 0;
    std::optional<ProgramRunLineage>    head;  // always set by a read
    std::optional<ProgramRunGeneration> generation;
};

struct RelationSegmentContent {
    std::uint64_t                           sequence = 0;
    std::optional<ProgramChildRelation>     row;
    std::optional<ProgramChildRelationHead> head;  // always set by a read
    std::vector<record_v3::TransactionPeer> peers;
    std::vector<ProgramChildRelation>       rows;  // populated for multi-child re-encoded relations
};

/// What the head reads of a run hand out (run, latest, run and command publication heads, the execution lease and the
/// run head a write is validated against), projected from the run's head segment after every check of its read passed.
/// It is kept beside the kept frame of the run stream (KeptStream) and answers the next head read while nothing it was
/// derived from can have changed (see KeptStream). Immutable once made; shared by every read that it answers.
struct RunHeadContent {
    ProgramRunRecord                                    run_record;
    ProgramJournalRecord                                journal_record;
    std::optional<ProgramExecutionLease>                lease;         // the lease the head segment holds
    std::optional<ProgramJavaScriptCommandJournalEntry> last_command;  // the head publication's last command
    bool                                                holds_publication = false;  // false for a takeover head
    std::optional<MigrationPlan>                        migration_plan;  // the head publication's; held for segment 1 or re-encoded head
    /// The measure the kept table's budget counts for this content: the lengths of the canonical texts it was made
    /// from, which a read rebuilds and a write holds: the head publication's text (it holds the run record, the journal
    /// record, the last command and the migration plan; for a head without a publication, the run record's and the
    /// journal record's texts) and the lease's. The publication's text also holds the publication's events and effects,
    /// which the content does not keep: the measure counts them too. It is set only for a content that is kept; 0
    /// otherwise.
    std::size_t                                         text_bytes = 0;
    bool                                                is_reencoded_head = false;
};

/// What a relation head read of a parent hands out (the runtime's loads, the validation of a child's spawn and end and
/// of a standalone relation write): the relation stream's head record, decoded from the head segment after every check
/// of its read passed, or the head a write encodes. It is kept beside the kept frame of the relation stream (KeptStream)
/// under the rule of a run's head content. Immutable once made; shared by every read that it answers.
struct RelationHeadContent {
    ProgramChildRelationHead head;
    /// The measure the kept table's budget counts for this content: the length of the head's canonical text, which a
    /// write encodes and a read rebuilds. It is set only for a content that is kept; 0 otherwise.
    std::size_t text_bytes = 0;
};

/// What a lineage head read hands out: the lineage stream's head record, decoded from the head segment after every check
/// of its read passed, or the head a write encodes. Kept in the codec's kept table beside the lineage stream's kept
/// frame under the rule of a relation stream's head content. Immutable once made; shared by every read that it answers.
struct LineageHeadContent {
    ProgramRunLineage head;
    /// The measure the kept table's budget counts for this content: the length of the head's canonical text, which a
    /// write encodes and a read rebuilds. It is set only for a content that is kept; 0 otherwise.
    std::size_t text_bytes = 0;
};

/// The byte budget of what a codec's kept table holds: the kept frames and, beside a run stream's frame, the head content
/// its head reads hand out (RunHeadContent: the run record, the journal record, the head's lease and last command), and
/// beside a relation stream's frame its head record (RelationHeadContent). The
/// owner of the codec names it (a store from its own declared configuration): the codec has no number of its own, and 0
/// keeps nothing.
///
/// `decode_memo_budget_bytes` is a separate bound: the byte budget of the codec's memo of typed command journal entries
/// (record_v3::CommandEntryMemo), which every read that decodes a publication through the codec shares, so that a
/// command journal entry is built once per content and the value shared by later decodes of the same content. 0 holds
/// no entry, and a decode then computes no key. The two bounds hold apart: a codec holds up to the sum of both.
struct KeptScopeOptions {
    std::size_t                budget_bytes                  = 0;
    std::size_t                decode_memo_budget_bytes      = 0;
    bool                       keep_head_content             = false;
    std::optional<std::size_t> shared_blob_cache_budget_bytes;
};

[[nodiscard]] NEOGRAPH_PROGRAM_API std::size_t checked_kept_scopes_budget_bytes(
    const record_v3::Configuration& configuration);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::size_t checked_shared_blob_cache_budget_bytes(
    const record_v3::Configuration& configuration);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::size_t checked_shared_blob_threshold_bytes(
    const record_v3::Configuration& configuration);

/// The options a store gives its codec from its declared configuration: the kept budget, and a memo budget of the same
/// declared setting (kept_scopes_budget_bytes), each bounding its own part.
[[nodiscard]] NEOGRAPH_PROGRAM_API KeptScopeOptions checked_kept_scope_options(
    const record_v3::Configuration& configuration);

/// What the codec has done with scopes, since it was made. `checks` counts the visible entries checked (parse, canonical
/// text and id). `kept` counts the lookups of a stream's head that the kept state answered. `cold` counts every walk of
/// stored segments a scope was built by: the lookups it did not answer, the targets of a read that are not a stream's
/// head, and the peers of a read included. `kept_streams` and `kept_bytes` are the entries and total bytes held now;
/// `evicted` counts entries removed for the budget since the codec was made, and `released` counts entries removed
/// because their run ended. `content_hits` counts the run head reads a kept head content answered (each also counts
/// as `kept`: the kept state answered the head's lookup); `content_decoded` counts the run head reads that could use
/// a kept content and found none, so they read the head segment; `relation_content_hits` and `relation_content_decoded`
/// count the same for the relation head reads of a parent (a hit also counts as `kept`); `content_streams` and
/// `content_bytes` are the entries that hold a content now, of either kind, and the bytes the budget counts for those
/// contents.
struct ScopeStats {
    std::uint64_t checks = 0;
    std::uint64_t kept = 0;
    std::uint64_t cold = 0;
    std::size_t   kept_streams = 0;
    std::size_t   kept_bytes = 0;
    std::uint64_t evicted = 0;
    std::uint64_t released = 0;
    std::uint64_t digest_checks = 0;
    std::uint64_t digest_kept = 0;
    std::uint64_t content_hits = 0;
    std::uint64_t content_decoded = 0;
    std::size_t   content_streams = 0;
    std::size_t   content_bytes = 0;
    std::uint64_t relation_content_hits = 0;
    std::uint64_t relation_content_decoded = 0;
};

/// One kept entry and everything it holds. Adding a member to `KeptStream` (or to `CheckedFrame`) without adding a line
/// below explaining how that member is known unchanged before reuse is a defect:
/// - `layout_serial`: matched in `KeptKey` against `layout.serial()`, tying the entry to one opened database instance.
/// - `stream` (`kind`, `subject`): matched in `KeptKey` against the lookup key resolved from the active snapshot.
/// - `head_sequence`, `head_id`: matched in `KeptKey` against the stream's ref row (`sequence`, `head_id`) read fresh on
///   every call inside the active snapshot.
/// - `profile_id`: matched in `KeptKey` against `header.profile_id`. The definition under that id is in the profile
///   table of the owner scope: on SQLite every call that keeps frames reads the data version before it decodes anything and reads the table
///   again when the version is not the one the table was read under (a write reads the table at its start), and a reread
///   that finds the definition under a held id changed drops every kept entry; a write that fails gives back its table
///   and leaves the next call to read it again.
/// - `index_in_frame`: matched in `KeptKey` against `header.index_in_frame` and checked by `frame_covers_head()`.
/// - `data_version`: compared against the layout's current `data_version()` (`std::nullopt` on layouts without external
///   writers, where only this store's committed writes mutate the layout; never treated as unchanged if unavailable on an
///   external-writer layout). When unequal, every dependency segment below is fetched and verified by digest. On a layout
///   with external writers and no data version (`has_data_version()` false: PostgreSQL) it is none, and every use fetches
///   and verifies every dependency segment below. On SQLite it
///   is `PRAGMA main.data_version` read in the call's own transaction: it changes on every commit of another connection,
///   a restore through the backup interface included, in both journal modes, and not on this connection's own commits,
///   which advance or release the entry themselves after COMMIT.
/// - `frame_digests`: ordered `(sequence, SHA-256(header || body))` pairs for every segment `frame` was derived from —
///   segment `1` when `frame_start != 1` plus `frame_start .. head_sequence`; whenever `data_version` changed, every listed
///   segment is fetched and compared one-for-one by sequence and digest before reuse.
/// - `frame` (`CheckedFrame::first` for segment `1`, `runs` for `frame_start .. head_sequence`, `frame_start`, `bytes`):
///   deterministically derived from those stored segments under `profiles()` and `rules()`; `frame_covers_head()` checks
///   `frame_start == head_sequence - index_in_frame`, non-null `first` when needed, and `runs.size()`.
/// - `head_content` (run streams only): derived from the head segment, its frame and segment 1, the peer segments its
///   column names and their scopes, the earlier segment that took the lease the ref names, the owner, run, lineage and
///   index rows the head's checks read, the profile table and the generated schema. It is used only while ALL of the
///   following hold, and is never re-validated by digests:
///   - `content_data_version` (its own; `touch` changes the entry's `data_version`, never this one) equals the data
///     version the call read in its own transaction: no other connection committed since it was verified. This store's
///     own commits never rewrite a stored row (segments, owner, run and index rows are inserted, `run.lineage_ordinal`
///     is set once) and move the run's ref whenever they append to the run;
///   - `content_ref`, the whole ref row it was verified or written under, equals field by field the ref the call
///     carries;
///   - the entry still names the head (`head_sequence`, `head_id` against the ref); `profile_id` and `index_in_frame`
///     come from the head's stored header, which a use of the content does not fetch: see the lookup.
///   A profile definition changed under a held id drops every entry, contents included.
/// - `content_ref`, `content_data_version`: matched as above; counted with the content.
/// - `relation_content` (relation streams only) and `relation_content_ref`: the head record of the relation stream,
///   derived from the head segment, its frame and segment 1, the peer segments its column names and their scopes, the
///   owner and parent run rows, the child run and index rows of a segment with a row, the profile table and the
///   generated schema. Used under the rule of `head_content`, with `relation_content_ref` (the whole relation ref row:
///   sequence, head id, from_v2) in place of `content_ref` and the same `content_data_version`: this store's own commits
///   move the relation ref whenever they append to the relation stream, and rewrite none of the rows it depends on.
/// An entry enters the table from a write only after its COMMIT, and from a read only after that read's checks passed.
/// For the public reads of the SQLite store (its mixed reader) that includes the call's last check (a context chain, a
/// hook history): the read stages its new entries and recency changes in one batch that commits after it, and a read that
/// throws keeps nothing. The validator's reads (`V3Reads`) commit after their own replay, before a check the caller makes
/// on what they returned (the hook history of `SqliteMixedReads::hook_heads`): the store makes them for a write only,
/// without keeping and inside that write's transaction, so they keep nothing; the store's transition-reads object for
/// tests, outside a transaction, can keep the frames of such a read.
struct KeptStream {
    std::uint64_t                                  layout_serial = 0;
    StreamId                                       stream;
    std::uint64_t                                  head_sequence = 0;
    std::string                                    head_id;
    std::uint64_t                                  profile_id = 0;
    std::uint64_t                                  index_in_frame = 0;
    std::optional<std::uint64_t>                   data_version;
    std::vector<record_v3::FrameSegmentDigest>     frame_digests;
    std::shared_ptr<const record_v3::CheckedFrame> frame;
    std::shared_ptr<const RunHeadContent>          head_content;
    std::optional<RunRef>                          content_ref;
    std::optional<std::uint64_t>                   content_data_version;
    std::shared_ptr<const RelationHeadContent>     relation_content;
    std::optional<RelationRef>                     relation_content_ref;

    /// Whether the entry holds a head content of any kind.
    [[nodiscard]] bool has_content() const noexcept {
        return head_content != nullptr || relation_content != nullptr;
    }

    /// What the entry holds: the entry itself, the room behind its head id and its digests (their capacity, since that is
    /// what is allocated), the kept frame (0 when unset) and the head content (`content_byte_size`). The nodes of the
    /// table's containers are not counted. The budget of the table counts this. The table makes an entry exact (`fit`)
    /// when it takes it; `touch` changes the data version only, and attaching a content recounts the entry.
    [[nodiscard]] std::size_t byte_size() const noexcept {
        std::size_t bytes = sizeof(KeptStream) + heap_bytes_of(head_id) +
                            frame_digests.capacity() * sizeof(record_v3::FrameSegmentDigest);
        for (const record_v3::FrameSegmentDigest& digest : frame_digests) bytes += heap_bytes_of(digest.digest);
        return bytes + (frame != nullptr ? frame->byte_size() : 0) + content_byte_size();
    }

    /// The part of `byte_size` the head content takes: the content object with its declared measure
    /// (RunHeadContent::text_bytes, RelationHeadContent::text_bytes) and the room behind the strings of its ref; 0
    /// without a content.
    [[nodiscard]] std::size_t content_byte_size() const noexcept {
        std::size_t bytes = 0;
        if (head_content != nullptr) {
            bytes += sizeof(RunHeadContent) + head_content->text_bytes;
            if (content_ref.has_value()) {
                bytes += heap_bytes_of(content_ref->head_id);
                if (content_ref->lease_id.has_value()) bytes += heap_bytes_of(*content_ref->lease_id);
            }
        }
        if (relation_content != nullptr) {
            bytes += sizeof(RelationHeadContent) + relation_content->text_bytes;
            if (relation_content_ref.has_value()) bytes += heap_bytes_of(relation_content_ref->head_id);
        }
        return bytes;
    }

    /// Gives up the room the entry does not use, so that its size is what it needs.
    void fit() {
        head_id.shrink_to_fit();
        frame_digests.shrink_to_fit();
        for (record_v3::FrameSegmentDigest& digest : frame_digests) digest.digest.shrink_to_fit();
        if (content_ref.has_value()) {
            content_ref->head_id.shrink_to_fit();
            if (content_ref->lease_id.has_value()) content_ref->lease_id->shrink_to_fit();
        }
        if (relation_content_ref.has_value()) relation_content_ref->head_id.shrink_to_fit();
    }

    /// The heap a string holds beyond the object itself: nothing while it fits the string's inline buffer.
    [[nodiscard]] static std::size_t heap_bytes_of(const std::string& text) noexcept {
        static const std::size_t inline_capacity = std::string().capacity();
        return text.capacity() > inline_capacity ? text.capacity() + 1 : 0;
    }
};

/// Thread-safe LRU cache of verified, decoded immutable shared blobs keyed by `(layout_serial, owner_ordinal, digest)`.
class NEOGRAPH_PROGRAM_API SharedBlobCache final {
public:
    explicit SharedBlobCache(std::size_t budget_bytes = 0);
    ~SharedBlobCache();
    SharedBlobCache(const SharedBlobCache&)            = delete;
    SharedBlobCache& operator=(const SharedBlobCache&) = delete;

    [[nodiscard]] std::size_t budget_bytes() const noexcept;
    [[nodiscard]] std::size_t current_bytes() const noexcept;
    [[nodiscard]] std::size_t entry_count() const noexcept;
    void                      clear() noexcept;

    [[nodiscard]] std::optional<record_v3::ResolvedSharedBlob> find(std::uint64_t    layout_serial,
                                                                    std::uint64_t    owner_ordinal,
                                                                    std::string_view digest_32);
    void upgrade_verified_slot(std::uint64_t layout_serial, std::uint64_t owner_ordinal, std::string_view digest_32);
    void put(std::uint64_t layout_serial, std::uint64_t owner_ordinal, std::string digest_32,
             record_v3::ResolvedSharedBlob value);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class NEOGRAPH_PROGRAM_API SharedV3CodecCache final {
public:
    explicit SharedV3CodecCache(KeptScopeOptions scopes = {});
    ~SharedV3CodecCache();
    SharedV3CodecCache(const SharedV3CodecCache&)            = delete;
    SharedV3CodecCache& operator=(const SharedV3CodecCache&) = delete;

    [[nodiscard]] std::size_t             kept_budget_bytes() const noexcept;
    [[nodiscard]] std::size_t             decode_memo_budget_bytes() const noexcept;
    [[nodiscard]] ScopeStats              scope_stats() const noexcept;
    [[nodiscard]] std::vector<KeptStream> kept_streams() const;
    void                                  drop_kept_scopes() const noexcept;

private:
    friend class MemoryV3Codec;
    friend struct CodecKeptAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class MemoryV3Codec;

/// Phase-1 pre-encoded publication state (own lineage + run stream) prepared without a stage or relation state,
/// validated against the layout at commit time via `MemoryV3Codec::pre_encoded_refs_match` and completed via
/// `MemoryV3Codec::finish_pre_encoded_publication`.
class NEOGRAPH_PROGRAM_API PreEncodedPublication final {
public:
    PreEncodedPublication() noexcept;
    ~PreEncodedPublication();
    PreEncodedPublication(PreEncodedPublication&&) noexcept;
    PreEncodedPublication& operator=(PreEncodedPublication&&) noexcept;
    PreEncodedPublication(const PreEncodedPublication&)            = delete;
    PreEncodedPublication& operator=(const PreEncodedPublication&) = delete;

    [[nodiscard]] explicit operator bool() const noexcept;

private:
    friend class MemoryV3Codec;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class NEOGRAPH_PROGRAM_API MemoryV3Codec {
public:
    /// Interns the one write profile of this codec from `configuration`: its write codec and its restart frame size (every
    /// profile declares one). The container version is the rules' declared `write_container_version`.
    /// std::invalid_argument (a RecordV3Error) when the configuration cannot be written: an undeclared
    /// codec, a restart frame size the rules refuse, and a write codec of a streamed construction, which this component
    /// does not write (CodecUnavailable); nothing falls back to another codec.
    explicit MemoryV3Codec(const record_v3::Configuration& configuration = record_v3::schema_data().configuration,
                           KeptScopeOptions                  scopes = {});
    MemoryV3Codec(const record_v3::Configuration&     configuration,
                  std::shared_ptr<SharedV3CodecCache> shared_cache);
    ~MemoryV3Codec();
    MemoryV3Codec(const MemoryV3Codec&) = delete;
    MemoryV3Codec& operator=(const MemoryV3Codec&) = delete;

    [[nodiscard]] const std::shared_ptr<SharedV3CodecCache>& shared_cache() const noexcept;

    [[nodiscard]] std::uint64_t                   write_profile_id() const noexcept;
    [[nodiscard]] const record_v3::CodecProfile&  write_profile() const;
    [[nodiscard]] const record_v3::CodecProfileTable& profiles() const noexcept;
    [[nodiscard]] const record_v3::ContainerRules&    rules() const noexcept;
    [[nodiscard]] record_v3::StreamReadEnv        read_env() const noexcept;

    // ---- writer ------------------------------------------------------------------------------------------------------
    // plan_* read `layout` and name the transaction's subjects (owner, run, lineages, relation sets) in `stage`; they
    // change the layout never, and the stage not at all until every refusal the request and the typed state decide alone
    // (the reasons up to CapsuleRunMismatch) is behind them. A plan refused afterwards, because the layout disagrees with
    // the typed state the transaction was validated against (the Run*, Lease*, Lineage* and Relation* reasons), has
    // named provisional rows in its stage: that stage must be discarded (write_* do). Each plan is of ONE transaction.
    // apply_write_plan stages it. It is not atomic: a throw in the middle leaves a stage that check() refuses, which is to
    // be discarded too. WriteRefused for a refusal.
    [[nodiscard]] WritePlan plan_publication(Stage& stage, const MemoryV3Layout& layout, const PublicationWrite& write) const;
    [[nodiscard]] PreEncodedPublication pre_encode_publication(const MemoryV3Layout&              layout,
                                                                 const transition::TransitionRequest& request) const;
    [[nodiscard]] bool pre_encoded_refs_match(const MemoryV3Layout&        layout,
                                              const PreEncodedPublication& pre) const noexcept;
    [[nodiscard]] WritePlan finish_pre_encoded_publication(Stage& stage, const MemoryV3Layout& layout,
                                                           PreEncodedPublication&& pre,
                                                           const PublicationWrite& write) const;
    [[nodiscard]] WritePlan plan_takeover(Stage& stage, const MemoryV3Layout& layout, const TakeoverWrite& write) const;
    [[nodiscard]] WritePlan plan_relation(Stage& stage, const MemoryV3Layout& layout, const RelationWrite& write) const;

    /// Stages the plan: ordinals' lineage sets, segments, index rows and ref moves. The plan was made on the same stage.
    static void apply_write_plan(Stage& stage, const WritePlan& plan);

    /// The stage of one transaction, for the caller to check() and commit(). It does not commit.
    [[nodiscard]] Stage write_publication(MemoryV3Layout& layout, const PublicationWrite& write) const;
    [[nodiscard]] Stage write_takeover(MemoryV3Layout& layout, const TakeoverWrite& write) const;
    [[nodiscard]] Stage write_relation(MemoryV3Layout& layout, const RelationWrite& write) const;

    // ---- reader ------------------------------------------------------------------------------------------------------
    // Each read is a point read of the segment with its listed peers, a full-segment rebuild, a typed decode, and the
    // comparison of every column and index row the segment has with the decoded body. std::invalid_argument for a segment
    // the layout does not hold and for a stored segment that contradicts its columns (a RecordV3Error for a decode
    // refusal). The caller holds the store's mutex.
    [[nodiscard]] RunSegmentContent      read_run_segment(const MemoryV3Layout& layout, std::uint64_t run,
                                                          std::uint64_t sequence) const;
    [[nodiscard]] LineageSegmentContent  read_lineage_segment(const MemoryV3Layout& layout, std::uint64_t lineage,
                                                              std::uint64_t sequence) const;
    [[nodiscard]] RelationSegmentContent read_relation_segment(const MemoryV3Layout& layout, RelationSubject parent,
                                                               std::uint64_t sequence) const;

    /// Reads entered through an index row: the segment the row names, read as above, and checked to hold the record the
    /// row is keyed by (StoredSegmentCorrupt IndexRowRecord otherwise). Nothing when the layout has no such row.
    [[nodiscard]] std::optional<RunSegmentContent> read_by_effect_id(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                     std::uint64_t run, std::string_view effect_id) const;
    [[nodiscard]] std::optional<RunSegmentContent> read_by_synthesis_head(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                          std::uint64_t run, std::string_view head_id) const;
    [[nodiscard]] std::optional<RunSegmentContent> read_by_capsule(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                   std::uint64_t run,
                                                                   std::string_view source_lineage_head_id) const;
    /// The run segment that holds the publication which carried the generation (design 3.2).
    [[nodiscard]] std::optional<RunSegmentContent> read_generation_initial(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                           std::uint64_t lineage,
                                                                           std::uint64_t generation) const;
    /// The latest relation segment that holds the child's row.
    [[nodiscard]] std::optional<RelationSegmentContent> read_by_child(const MemoryV3Layout& layout, std::uint64_t owner,
                                                                      RelationSubject parent,
                                                                      std::uint64_t   child_run) const;

    // ---- kept scopes ---------------------------------------------------------------------------------------------------
    [[nodiscard]] KeptScopeOptions kept_scope_options() const noexcept;
    [[nodiscard]] ScopeStats       scope_stats() const noexcept;
    /// Forgets every kept scope. The next write and head read of each stream builds its scope from the stored segments.
    void drop_kept_scopes() const noexcept;
    /// The kept entries, the one used last first.
    [[nodiscard]] std::vector<KeptStream> kept_streams() const;
    /// Installs `entry` as the kept entry of its stream (for tests: the key decides whether it is ever used).
    void keep_stream(KeptStream entry) const;
    /// The scope the next segment of the stream is written in, as the kept entry gives it (flattened); nothing when the
    /// entry holds no frame or its frame does not stand for the scope. A refusal of the walk (RecordV3Error, FrameBroken
    /// for a head without a successor) is thrown. For tests that hold it against the scope built from the stored segments.
    [[nodiscard]] std::optional<record_v3::StreamScope> kept_scope(const KeptStream& entry) const;

    /// Every segment of a stream in sequence order, each read as above.
    [[nodiscard]] std::vector<RunSegmentContent>      replay_run_stream(const MemoryV3Layout& layout,
                                                                        std::uint64_t run) const;
    [[nodiscard]] std::vector<LineageSegmentContent>  replay_lineage_stream(const MemoryV3Layout& layout,
                                                                            std::uint64_t lineage) const;
    [[nodiscard]] std::vector<RelationSegmentContent> replay_relation_stream(const MemoryV3Layout& layout,
                                                                             RelationSubject parent) const;

#if defined(NEOGRAPH_PROGRAM_TESTING)
    void                      set_vouched_planning_for_testing(bool enabled) noexcept;
    [[nodiscard]] bool        vouched_planning_for_testing() const noexcept;
    static void               set_default_vouched_planning_for_testing(bool enabled) noexcept;
    [[nodiscard]] static bool default_vouched_planning_for_testing() noexcept;
    /// Whether the reads through this codec decode the command journal entries through its memo. A codec takes the
    /// process default when it is made; the default is on.
    void                      set_decode_memo_for_testing(bool enabled) noexcept;
    static void               set_default_decode_memo_for_testing(bool enabled) noexcept;
    [[nodiscard]] static bool default_decode_memo_for_testing() noexcept;
    [[nodiscard]] record_v3::CommandEntryMemo::Stats decode_memo_stats_for_testing() const;
#endif

private:
    friend struct CodecKeptAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

struct PendingKeepBatch;

/// Attempt-local overlay over `CommitAction`s (`AdvanceKept` / `ReleaseKept`) staged by earlier members of one
/// PostgreSQL v3 batch, keeping shared `KeptTable` untouched until `COMMIT` while giving later members O(1) frame hits.
class NEOGRAPH_PROGRAM_API BatchKeptOverlay final {
public:
    enum class LookupState : std::uint8_t { Absent, Released, Present };
    struct LookupResult {
        LookupState       state = LookupState::Absent;
        const KeptStream* entry = nullptr;
    };
    struct VerifiedSegmentMeta {
        std::string                header;
        std::optional<std::string> peers;
        std::string                digest;
    };

    void                       fold_action(const CommitAction& action) noexcept;
    void                       fold_actions(const std::vector<std::shared_ptr<const CommitAction>>& actions) noexcept;
    [[nodiscard]] LookupResult find(std::uint64_t layout_serial, StreamId stream) const noexcept;
    [[nodiscard]] const VerifiedSegmentMeta* find_segment_meta(const record_v3::SegmentKey& key) const noexcept;
    void record_segment_meta(const record_v3::SegmentKey& key, std::string header, std::optional<std::string> peers,
                             std::string digest) const noexcept;
    [[nodiscard]] bool         empty() const noexcept { return entries_.empty(); }

private:
    std::map<std::pair<std::uint64_t, StreamId>, std::optional<KeptStream>> entries_;
    mutable std::map<record_v3::SegmentKey, VerifiedSegmentMeta>            segment_meta_;
};

/// Store-neutral codec environment for shared v3 planning, segment decoding, stream replay, and reads.
/// When `kept_owner` is non-null and `layout.serial() != 0`, kept scopes and scope counters on `kept_owner` are
/// consulted and updated; when `kept_owner` is null or `layout.serial() == 0` (file-backed stores), kept scopes stay
/// disabled.
struct V3CodecEnv {
    std::optional<std::uint64_t>        write_profile_id;
    const record_v3::CodecProfile&      write_profile;
    const record_v3::CodecProfileTable& profiles;
    const record_v3::ContainerRules&    rules;
    record_v3::StreamReadEnv            read_env;
    const MemoryV3Codec*                kept_owner = nullptr;
    bool                                vouched_planning_for_testing = true;
    bool                                keep_cold_reads = true;
    bool (*allow_keep)(const void*) noexcept = nullptr;
    const void*                         allow_keep_ctx = nullptr;
    PendingKeepBatch*                   pending_keeps  = nullptr;
    /// Whether the head reads of runs use and keep a RunHeadContent beside the kept frame (and the writer seeds one at
    /// its commit). Off unless the codec's owner turns it on: a layout whose reads exist to check the decoder against
    /// another copy of the data (the in-memory store's v3 layout) keeps none.
    bool                                keep_head_content = false;
    /// Optional compressor frame context cache for streamed zstd writes (null when uncompressed-only).
    record_v3::ContextCache*                              stream_cache = nullptr;
    /// Optional logical stream key builder passed to `stream_cache` (defaults to `<kind>:<subject>`).
    std::function<std::string(StreamKind, std::uint64_t)> stream_cache_key = {};
    /// Attempt-local overlay of uncommitted batch advances/releases (read-only across intra-batch lookups).
    const BatchKeptOverlay*                               batch_kept = nullptr;
    std::shared_ptr<SharedBlobCache>                      shared_blob_cache = {};
    std::shared_ptr<record_v3::SharedBlobWriteMemo>       shared_blob_write_memo = {};
    std::size_t                                           shared_blob_threshold_bytes = 0;
    bool                                                  enable_shared_blobs = false;
    bool                                                  verify_shared_blobs_uncached = false;

    [[nodiscard]] bool can_keep_cold_reads() const noexcept {
        return keep_cold_reads && (allow_keep == nullptr || allow_keep(allow_keep_ctx));
    }
};

/// Collects cold-read frame insertions and kept LRU promotions across one read and commits them only if the full read
/// succeeds and still permits keeping. Nested scopes attach to the outermost scope so multi-step reads commit together.
class NEOGRAPH_PROGRAM_API V3ReadKeepScope final {
public:
    explicit V3ReadKeepScope(const V3CodecEnv& env);
    ~V3ReadKeepScope() noexcept;
    V3ReadKeepScope(const V3ReadKeepScope&)            = delete;
    V3ReadKeepScope& operator=(const V3ReadKeepScope&) = delete;
    V3ReadKeepScope(V3ReadKeepScope&&)                 = delete;
    V3ReadKeepScope& operator=(V3ReadKeepScope&&)      = delete;

    [[nodiscard]] const V3CodecEnv& env() const noexcept { return env_; }
    [[nodiscard]] PendingKeepBatch* batch() const noexcept { return owned_.get(); }
    void                            commit() noexcept;
    void                            commit_excluding(std::span<const StreamId> excluded) noexcept;

private:
    V3CodecEnv                        env_;
    std::unique_ptr<PendingKeepBatch> owned_;
    bool                              committed_ = false;
};

[[nodiscard]] NEOGRAPH_PROGRAM_API V3CodecEnv make_v3_codec_env(const MemoryV3Codec& codec) noexcept;

/// The kept head content of run stream `run` when the call may use it: the env keeps head content, the layout has a
/// non-zero serial and external writers, the table has a budget, the data version the call reads is the content's, the
/// held entry names `ref`'s sequence and head id, and the content was verified or written under `ref` field by field.
/// Null otherwise (the caller reads the head segment). Counts a hit or a decode; a hit in a call that keeps stages a
/// recency touch of the entry.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const RunHeadContent> find_v3_run_head_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t run, const RunRef& ref);
/// Whether `record` is exactly what its stored bytes parse to: it carries no runtime-only state (a hydrated terminal
/// result, a snapshot overlay) and no terminal result, whose live cause its bytes do not hold. Only such a record is kept
/// as written, by the run record cache and as a head content a write keeps.
[[nodiscard]] NEOGRAPH_PROGRAM_API bool run_record_is_its_stored_bytes(const ProgramRunRecord& record);

/// The projection of `head`, the run segment at `ref.sequence` read in full under `ref`. When the call keeps (a keep
/// batch, keeping allowed, the env keeps head content), the projection is measured and staged beside the kept entry that
/// names the head, under `ref` and the call's data version; the batch commits it after the call's last check.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const RunHeadContent> project_and_keep_v3_run_head(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t run, const RunRef& ref,
    const RunSegmentContent& head);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const RunHeadContent> project_v3_run_head_unkept(
    const RunSegmentContent& head);
NEOGRAPH_PROGRAM_API void discard_pending_keeps_for_stream(const V3CodecEnv& env, StreamId stream) noexcept;

/// The kept head record of relation stream `parent` when the call may use it, under the conditions of
/// find_v3_run_head_content with `ref` (the whole relation ref) in place of the run's. Null otherwise (the caller reads
/// the head segment). Counts a relation hit or decode; a hit in a call that keeps stages a recency touch of the entry.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const RelationHeadContent> find_v3_relation_head_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, RelationSubject parent, const RelationRef& ref);
/// The content of `head`, the head record of the relation segment at `ref.sequence` read in full under `ref`, kept as
/// project_and_keep_v3_run_head keeps a run's: measured and staged beside the kept entry that names the head when the
/// call keeps, committed by the batch after the call's last check.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const RelationHeadContent> project_and_keep_v3_relation_head(
    const V3LayoutSource& layout, const V3CodecEnv& env, RelationSubject parent, const RelationRef& ref,
    const ProgramChildRelationHead& head);
/// The kept head record of lineage stream `lineage` when the call may use it, under the conditions of
/// find_v3_relation_head_content with `ref` (the whole lineage ref). Null otherwise (the caller reads the head
/// segment). A hit in a call that keeps stages a recency touch of the entry.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const LineageHeadContent> find_v3_lineage_head_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t lineage, const LineageRef& ref);
/// The content of `head`, the head record of the lineage segment at `ref.sequence` read in full under `ref`, kept as
/// project_and_keep_v3_relation_head keeps a relation head: measured and staged beside the kept entry when the call
/// keeps, committed by the batch after the call's last check.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const LineageHeadContent> project_and_keep_v3_lineage_head(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t lineage, const LineageRef& ref,
    const ProgramRunLineage& head);
/// The kept generation record `(lineage, generation)` at `segment_sequence` under `ref` when the call may use it,
/// verified under the layout's data version or full SHA-256 digest proof; null on miss or mismatch (the caller reads
/// the segment).
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const ProgramRunGeneration> find_v3_generation_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, std::uint64_t lineage, const LineageRef& ref,
    std::uint64_t generation, std::uint64_t segment_sequence);
/// The kept child relation row `(parent, child_run)` at `segment_sequence` under `ref` for in-memory layouts without
/// external writers (`!layout.has_external_writers()`, `keep_head_content` enabled, valid budget and local invalidation
/// version); null on miss, mismatch, or external-writer layouts.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<const ProgramChildRelation> find_v3_child_relation_content(
    const V3LayoutSource& layout, const V3CodecEnv& env, RelationSubject parent, const RelationRef& ref,
    std::uint64_t child_run, std::uint64_t segment_sequence);
/// Stages a decoded single-row child relation `row` at `segment_sequence` under `ref` into the active keep batch for
/// in-memory layouts without external writers (`!layout.has_external_writers()`).
NEOGRAPH_PROGRAM_API void keep_v3_child_relation_content(const V3LayoutSource& layout, const V3CodecEnv& env,
                                                         RelationSubject parent, const RelationRef& ref,
                                                         std::uint64_t child_run, std::uint64_t segment_sequence,
                                                         const ProgramChildRelation& row);
NEOGRAPH_PROGRAM_API void                   arm_v3_kept_map_bad_alloc(const V3CodecEnv& env) noexcept;

[[nodiscard]] NEOGRAPH_PROGRAM_API WritePlan plan_v3_publication(V3OrdinalStage&         stage,
                                                                 V3ScopedLayout          layout,
                                                                 const V3CodecEnv&       env,
                                                                 const PublicationWrite& write);
[[nodiscard]] NEOGRAPH_PROGRAM_API WritePlan plan_v3_takeover(V3OrdinalStage&       stage,
                                                              V3ScopedLayout        layout,
                                                              const V3CodecEnv&     env,
                                                              const TakeoverWrite&  write);
[[nodiscard]] NEOGRAPH_PROGRAM_API WritePlan plan_v3_relation(V3OrdinalStage&       stage,
                                                              V3ScopedLayout        layout,
                                                              const V3CodecEnv&     env,
                                                              const RelationWrite&  write);

NEOGRAPH_PROGRAM_API void apply_v3_write_plan(V3Stage& stage, const WritePlan& plan);

[[nodiscard]] NEOGRAPH_PROGRAM_API RunSegmentContent read_v3_run_segment(V3ScopedLayout layout,
                                                                         const V3CodecEnv&     env,
                                                                         std::uint64_t         run,
                                                                         std::uint64_t         sequence);
[[nodiscard]] NEOGRAPH_PROGRAM_API RunSegmentContent read_v3_run_segment_with_ref(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t run, std::uint64_t sequence,
    const std::optional<RunRef>& known_ref);
[[nodiscard]] NEOGRAPH_PROGRAM_API RunSegmentContent read_v3_run_segment_for_backfill(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t run, std::uint64_t sequence);
[[nodiscard]] NEOGRAPH_PROGRAM_API LineageSegmentContent read_v3_lineage_segment(V3ScopedLayout layout,
                                                                                 const V3CodecEnv&     env,
                                                                                 std::uint64_t         lineage,
                                                                                 std::uint64_t         sequence);
[[nodiscard]] NEOGRAPH_PROGRAM_API LineageSegmentContent read_v3_lineage_segment_with_ref(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t lineage, std::uint64_t sequence,
    const std::optional<LineageRef>& known_ref);
[[nodiscard]] NEOGRAPH_PROGRAM_API RelationSegmentContent read_v3_relation_segment(V3ScopedLayout layout,
                                                                                   const V3CodecEnv&     env,
                                                                                   RelationSubject       parent,
                                                                                   std::uint64_t         sequence);
[[nodiscard]] NEOGRAPH_PROGRAM_API RelationSegmentContent read_v3_relation_segment_with_ref(
    V3ScopedLayout layout, const V3CodecEnv& env, RelationSubject parent, std::uint64_t sequence,
    const std::optional<RelationRef>& known_ref);

[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<RunSegmentContent> read_v3_by_effect_id(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t owner, std::uint64_t run,
    std::string_view effect_id);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<RunSegmentContent> read_v3_by_synthesis_head(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t owner, std::uint64_t run,
    std::string_view head_id);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<RunSegmentContent> read_v3_by_capsule(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t owner, std::uint64_t run,
    std::string_view source_lineage_head_id);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<RunSegmentContent> read_v3_generation_initial(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t owner, std::uint64_t lineage,
    std::uint64_t generation);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::optional<RelationSegmentContent> read_v3_by_child(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t owner, RelationSubject parent,
    std::uint64_t child_run);

[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<RunSegmentContent> replay_v3_run_stream(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t run);
NEOGRAPH_PROGRAM_API void replay_v3_run_stream_each(
    V3ScopedLayout layout,
    const V3CodecEnv&                             env,
    std::uint64_t                                 run,
    const std::function<void(RunSegmentContent)>& visit);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<LineageSegmentContent> replay_v3_lineage_stream(
    V3ScopedLayout layout, const V3CodecEnv& env, std::uint64_t lineage);
NEOGRAPH_PROGRAM_API void replay_v3_lineage_stream_each(
    V3ScopedLayout layout,
    const V3CodecEnv&                                 env,
    std::uint64_t                                     lineage,
    const std::function<void(LineageSegmentContent)>& visit);
[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<RelationSegmentContent> replay_v3_relation_stream(
    V3ScopedLayout layout, const V3CodecEnv& env, RelationSubject parent);
NEOGRAPH_PROGRAM_API void replay_v3_relation_stream_each(
    V3ScopedLayout layout,
    const V3CodecEnv&                                  env,
    RelationSubject                                    parent,
    const std::function<void(RelationSegmentContent)>& visit);

/// Walks run segments backward from `from_sequence` down to 1, decoding each needed frame once and stopping as
/// soon as `visit` returns false. Missing target segments throw `StoredSegmentCorrupt(SegmentNotHeld)`.
NEOGRAPH_PROGRAM_API void walk_v3_run_segments_backward(
    V3ScopedLayout layout,
    const V3CodecEnv&                             env,
    std::uint64_t                                 run,
    std::uint64_t                                 from_sequence,
    const std::optional<RunRef>&                  known_ref,
    const std::function<bool(RunSegmentContent)>& visit);

/// Walks lineage segments backward from `from_sequence` down to 1, decoding each needed frame once and
/// stopping as soon as `visit` returns false.
NEOGRAPH_PROGRAM_API void walk_v3_lineage_segments_backward(
    V3ScopedLayout layout,
    const V3CodecEnv&                                 env,
    std::uint64_t                                     lineage,
    std::uint64_t                                     from_sequence,
    const std::optional<LineageRef>&                  known_ref,
    const std::function<bool(LineageSegmentContent)>& visit);

/// Reads the relation segments at `sequences` (decoding each needed frame once and validating columns/rows),
/// returning them in the order of `sequences`.
[[nodiscard]] NEOGRAPH_PROGRAM_API std::vector<RelationSegmentContent> read_v3_relation_segments(
    V3ScopedLayout layout,
    const V3CodecEnv&                env,
    RelationSubject                  parent,
    std::span<const std::uint64_t>   sequences,
    const std::optional<RelationRef>& known_ref = std::nullopt);

[[nodiscard]] NEOGRAPH_PROGRAM_API ProgramTransitionGcResult collect_v3_memory_garbage(
    const MemoryV3Codec&              codec,
    MemoryV3Layout&                   layout,
    std::uint64_t                     owner,
    const ProgramTransitionGcOptions& options = {},
    const MemoryV3GcHooks&            hooks   = {});

/// Verifies every live v3 segment across the run's Run, Relation, and Lineage streams by full decode with all
/// read/slot/blob caches bypassed and confirms that every decoded major-2 blob reference has both a cryptographically
/// verified shared_blob row and a live segment_blob_edge row.
NEOGRAPH_PROGRAM_API void verify_v3_run_shared_blobs(const V3CodecEnv&       env,
                                                      const V3LayoutSource&   layout,
                                                      std::string_view        owner_scope,
                                                      std::string_view        run_id,
                                                      const ProgramRunRecord* head_run_record = nullptr);

NEOGRAPH_PROGRAM_API void verify_v3_run_shared_blobs(const MemoryV3Codec&    codec,
                                                      const MemoryV3Layout&   layout,
                                                      std::string_view        owner_scope,
                                                      std::string_view        run_id,
                                                      const ProgramRunRecord* head_run_record = nullptr);

}  // namespace neograph::program::detail::memory_v3

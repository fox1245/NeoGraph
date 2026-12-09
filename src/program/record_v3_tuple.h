#pragma once
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "../core/json_tree.h"
#include <neograph/json.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {

class VouchedText;
struct SchemaFieldLookups;
struct ResolvedFields;
struct ResolvedRecord;
struct TreeWalkState;

/// The declared nesting bound of a tuple: struct and list levels plus json levels.
struct RecordLimits {
    std::size_t max_depth = 0;
};

/// An entry a reference may name, outside the segment being built: where it is, what it is, and its stored text. A
/// scope admits it only as the record its text holds: the canonical text of a record of its format code and version
/// whose self member holds its own id and whose content gives that id, or, for a format without an own id, an entry
/// with an empty own id.
struct VisibleEntry {
    std::uint64_t sequence = 0;               // the sequence of the segment that holds it
    std::uint32_t format_code = 0;
    std::uint32_t storage_schema_version = 0;
    std::string   own_id;                     // kOwnIdBytes raw bytes; empty for a format without an own id
    std::string   text;                       // the record's stored canonical text
    std::string   content_digest;             // verified sha256 identity of the record's content when computed
    std::size_t   json_depth = 0;             // the container depth of the text, set when the entry is checked
};

/// One segment of a transaction, and what its stream already holds that a reference may name (design §3.3).
struct StreamScope {
    StreamKind                kind = StreamKind::Run;
    std::uint64_t             sequence = 0;    // this segment's sequence in its stream; at least 1
    std::vector<VisibleEntry> first_segment;   // the stream's first segment, when this segment is not it
    std::vector<VisibleEntry> frame_prefix;    // the current restart frame's earlier segments
};

/// A counter of the visible-entry checks made (the parse, the canonical text and the id of one entry). Counting is off
/// where no counter is given.
using CheckCounter = std::atomic<std::uint64_t>;

class CheckedRun;
using CheckedRunPtr = std::shared_ptr<const CheckedRun>;
struct CheckedScope;

/// The visible entries of one segment, each checked once, held immutable and shared. Only the checking code makes one:
/// `check` (which refuses every entry that is not the record its text holds, as TransactionEncoder::add_segment does)
/// and the encoder (which has parsed and verified every record it holds). A caller cannot make one from unchecked
/// entries, so a scope built from runs never needs its entries checked again.
class SharedBlobResolver;

class NEOGRAPH_PROGRAM_API CheckedRun {
public:
    [[nodiscard]] const std::vector<VisibleEntry>& entries() const noexcept { return entries_; }
    /// The largest sequence of an entry; 0 for a run without entries.
    [[nodiscard]] std::uint64_t max_sequence() const noexcept { return max_sequence_; }
    /// The size in bytes of this run and what it holds, computed once when the run was made.
    [[nodiscard]] std::size_t byte_size() const noexcept { return byte_size_; }
    /// Checks every entry in order (the refusals of add_segment's visible entries, `data`'s tables) and holds them.
    /// `counter`, when given, is raised once per entry checked.
    [[nodiscard]] static CheckedRunPtr check(const SchemaData& data, std::vector<VisibleEntry> entries,
                                             CheckCounter* counter = nullptr);

private:
    friend class TransactionEncoder;
    friend NEOGRAPH_PROGRAM_API CheckedRunPtr check_segment_visible_run(
        const SchemaData& data, const CheckedScope& scope, const std::vector<SegmentEntry>& entries,
        RecordLimits limits, CheckCounter* counter, CheckCounter* decode_counter, std::uint64_t container_version,
        SharedBlobResolver* blob_resolver, bool bypass_blob_cache);
    CheckedRun(std::vector<VisibleEntry> entries, std::uint64_t max_sequence, std::size_t byte_size) noexcept
        : entries_(std::move(entries)), max_sequence_(max_sequence), byte_size_(byte_size) {}

    std::vector<VisibleEntry> entries_;
    std::uint64_t             max_sequence_;
    std::size_t               byte_size_ = 0;
};

/// A StreamScope whose visible entries are held as checked runs: the stream's first segment, and the earlier segments of
/// the restart frame. The runs are shared, so a scope is copied by copying pointers.
struct CheckedScope {
    StreamKind                 kind = StreamKind::Run;
    std::uint64_t              sequence = 0;    // this segment's sequence in its stream; at least 1
    std::vector<CheckedRunPtr> first_segment;   // the stream's first segment, when this segment is not it
    std::vector<CheckedRunPtr> frame_prefix;    // the current restart frame's earlier segments, in order
};

/// The entries of `scope` as the value type, in order (tests and callers that hold unchecked entries).
NEOGRAPH_PROGRAM_API StreamScope flatten(const CheckedScope& scope);

/// The checks add_segment(StreamScope) makes, then the entries held as one run per list: BadScope when the sequence is
/// 0 or an entry's sequence is not below it; then every visible entry as CheckedRun::check.
NEOGRAPH_PROGRAM_API CheckedScope check_scope_entries(const SchemaData& data, StreamScope scope,
                                                      CheckCounter* counter = nullptr);

/// The one rule that says which entries of a segment the later segments of its stream may name: an entry with an own id
/// that rebuilds without a peer. `text_without_peer` is asked only for an entry with an own id; it gives the entry's
/// stored canonical text, or nothing when the entry cannot be rebuilt without a peer (it holds a tagged reference, or
/// reaches an entry that does). The walk of stored segments and the encoder both decide through this.
NEOGRAPH_PROGRAM_API std::optional<VisibleEntry> make_visible_entry(std::uint64_t sequence, const SegmentEntry& entry,
                                                                    std::optional<std::string> text_without_peer);
template <typename TextWithoutPeer>
[[nodiscard]] std::optional<VisibleEntry> visible_entry_of(std::uint64_t sequence, const SegmentEntry& entry,
                                                           TextWithoutPeer&& text_without_peer) {
    if (!entry.own_id.has_value()) {
        return std::nullopt;
    }
    return make_visible_entry(sequence, entry, std::forward<TextWithoutPeer>(text_without_peer)());
}

[[nodiscard]] NEOGRAPH_PROGRAM_API CheckedRunPtr check_segment_visible_run(
    const SchemaData& data, const CheckedScope& scope, const std::vector<SegmentEntry>& entries,
    RecordLimits limits, CheckCounter* counter = nullptr, CheckCounter* decode_counter = nullptr,
    std::uint64_t container_version = 1, SharedBlobResolver* blob_resolver = nullptr,
    bool bypass_blob_cache = false);
/// Whether two visible entries are two contents for one record: the same format and own id from different segments, or
/// of one sequence with texts or content digests that differ. An entry that carries a text and no digest is compared by
/// the digest its text gives, so a text and a digest alone are compared on what both can give.
[[nodiscard]] NEOGRAPH_PROGRAM_API bool visible_entries_conflict(const SchemaData& data, const VisibleEntry& lhs,
                                                                 const VisibleEntry& rhs);
NEOGRAPH_PROGRAM_API void check_segment_scope_uniqueness(
    const SchemaData& data, const CheckedScope& scope, const std::vector<SegmentEntry>& entries);

struct EntryRef {
    std::size_t segment = 0;
    std::size_t index = 0;
};

/// Where a reference slot points: an entry of this transaction, or a visible entry held only as stored text.
struct ResolvedReference {
    bool        in_transaction = false;
    std::size_t segment = 0;
    std::size_t index = 0;
    std::string text;            // the visible entry's stored text when not in_transaction
    std::string content_digest;  // verified sha256 content digest when available
};

/// The segment of a transaction that holds the records of a stream, or nothing when the transaction has no one unique
/// segment of that stream. The store that builds the transaction decides it from the subjects it has in typed form;
/// the encoder never chooses a subject.
using SegmentRouter = std::function<std::optional<std::size_t>(StreamKind)>;

struct NEOGRAPH_PROGRAM_API StagedSharedBlob {
    std::string                        digest;  // kOwnIdBytes (32) raw SHA-256 bytes
    std::uint64_t                      codec         = 0;
    std::uint64_t                      raw_bytes_len = 0;
    std::uint64_t                      max_rel_depth = 0;
    std::shared_ptr<const std::string> body;
};

class NEOGRAPH_PROGRAM_API SharedBlobWriteMemo {
public:
    explicit SharedBlobWriteMemo(std::size_t budget_bytes = 0);
    ~SharedBlobWriteMemo();
    SharedBlobWriteMemo(const SharedBlobWriteMemo&)            = delete;
    SharedBlobWriteMemo& operator=(const SharedBlobWriteMemo&) = delete;

    struct Hit {
        std::string                        digest;
        std::uint64_t                      raw_bytes_len = 0;
        std::uint64_t                      max_rel_depth = 0;
        std::shared_ptr<const std::string> body;
    };

    [[nodiscard]] std::size_t budget_bytes() const noexcept;
    [[nodiscard]] std::optional<Hit> find(const neograph::detail::ImmutableNodeIdentity& id,
                                          std::size_t threshold_bytes) const;
    void keep(const neograph::detail::ImmutableNodeIdentity& id, std::size_t threshold_bytes, Hit hit);
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class NEOGRAPH_PROGRAM_API SharedBlobStager {
public:
    explicit SharedBlobStager(std::size_t threshold_bytes = 0, SharedBlobWriteMemo* memo = nullptr) noexcept
        : threshold_bytes_(threshold_bytes), memo_(memo) {}

    [[nodiscard]] std::size_t          threshold_bytes() const noexcept { return threshold_bytes_; }
    [[nodiscard]] SharedBlobWriteMemo* write_memo() const noexcept { return memo_; }

    void stage(std::string digest, std::uint64_t raw_bytes_len, std::uint64_t max_rel_depth,
               std::shared_ptr<const std::string> body);
    [[nodiscard]] std::vector<StagedSharedBlob> take_staged_blobs(
        const std::vector<std::vector<std::string>>& surviving_segment_digests);
    [[nodiscard]] std::vector<StagedSharedBlob> take_all_staged_blobs();

private:
    std::size_t                                   threshold_bytes_ = 0;
    SharedBlobWriteMemo*                          memo_            = nullptr;
    std::unordered_map<std::string, StagedSharedBlob> by_digest_;
};

struct NEOGRAPH_PROGRAM_API ResolvedSharedBlob {
    std::shared_ptr<const std::string> raw_cbor;
    std::uint64_t                      codec         = 0;
    std::uint64_t                      raw_bytes_len = 0;
    std::uint64_t                      max_rel_depth = 0;
    std::optional<neograph::json>      frozen_json;
    bool                               verified_slot = false;
};

class NEOGRAPH_PROGRAM_API SharedBlobResolver {
public:
    virtual ~SharedBlobResolver() = default;
    /// Resolves a 32-byte digest into a verified shared blob (or throws / returns nullopt when missing).
    [[nodiscard]] virtual std::optional<ResolvedSharedBlob> resolve(std::string_view digest_32, bool record_slot,
                                                                    bool bypass_cache) = 0;
};

struct JsonBlobDecodeContext {
    std::uint64_t             container_version = 1;
    SharedBlobResolver*       resolver          = nullptr;
    bool                      bypass_cache      = false;
    std::vector<std::string>* observed_digests  = nullptr;
};

/// Explicit-length 34-byte domain prefix ("neograph.record-v3.shared-blob/v1\0") for shared_blob SHA-256 digests.
inline constexpr std::string_view kSharedBlobDigestDomain{"neograph.record-v3.shared-blob/v1\0", 34};

/// Domain-separated SHA-256 digest of a raw canonical CBOR shared_blob body (kOwnIdBytes = 32 bytes).
NEOGRAPH_PROGRAM_API std::string compute_shared_blob_digest(std::string_view raw_cbor);

/// Verifies digest, byte length, codec == 0, flat container_version = 1 canonical CBOR, rel_depth parity, and
/// freezes the decoded immutable JSON value. Throws RecordV3Error on corruption/mismatch.
NEOGRAPH_PROGRAM_API ResolvedSharedBlob verify_and_decode_shared_blob(std::string_view digest_32,
                                                                        std::uint64_t    codec,
                                                                        std::uint64_t    raw_bytes_len,
                                                                        std::uint64_t    max_rel_depth,
                                                                        std::string_view body,
                                                                        std::size_t      max_depth,
                                                                        bool             record_slot);

/// Re-checks slot-canonical real number constraints on an already-frozen cached JSON value when upgrading a
/// cached entry loaded under record_slot == false to record_slot == true.
NEOGRAPH_PROGRAM_API void verify_frozen_json_slot_reals(const neograph::json& value);

NEOGRAPH_PROGRAM_API void encode_json_value(std::string& out, const neograph::json& value, std::size_t max_depth);
NEOGRAPH_PROGRAM_API void encode_json_value(std::string& out, const neograph::json& value, std::size_t max_depth,
                                            std::uint64_t container_version, SharedBlobStager* stager,
                                            std::vector<std::string>* segment_digests = nullptr);
NEOGRAPH_PROGRAM_API neograph::json decode_json_value(CborReader& reader, std::size_t max_depth);
NEOGRAPH_PROGRAM_API neograph::json decode_json_value(CborReader& reader, std::size_t max_depth,
                                                      const JsonBlobDecodeContext& ctx);
/// As decode_json_value, for the JSON slot of a record: a real that the canonical text of the record would spell as an
/// integer (an integral value that the text writes without an exponent, or negative zero) is refused with NotCanonical,
/// because the writer stores that integer. An integral value that the text writes with an exponent stays a real.
NEOGRAPH_PROGRAM_API neograph::json decode_json_slot_value(CborReader& reader, std::size_t max_depth);
NEOGRAPH_PROGRAM_API neograph::json decode_json_slot_value(CborReader& reader, std::size_t max_depth,
                                                           const JsonBlobDecodeContext& ctx);

/// The bytes a value's JSON document took from its allocator: the document and every chunk of its value pool and of its
/// string pool, at the size each was allocated with (yyjson.h:5599-5643; yyjson.c records the requested size), so the
/// free space of a chunk and nodes that building left unreferenced are counted too. 0 for a value without a document.
NEOGRAPH_PROGRAM_API std::size_t document_bytes(const neograph::json& value) noexcept;
/// The heap a string holds beyond the string object: its capacity and its terminator, nothing while it fits the
/// string's inline buffer.
NEOGRAPH_PROGRAM_API std::size_t string_heap_bytes(const std::string& text) noexcept;
/// The least heap a string of `length` bytes holds: string_heap_bytes of any such string is at least this, since its
/// capacity is at least its length.
NEOGRAPH_PROGRAM_API std::size_t string_heap_floor(std::size_t length) noexcept;

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Testing build: the work of building the objects of decoded JSON values on this thread since the last reset.
struct JsonObjectDecodeWork {
    std::uint64_t members_inserted  = 0;  // members added to an object
    std::uint64_t order_comparisons = 0;  // comparisons of a member's key with the key before it
};
NEOGRAPH_PROGRAM_API JsonObjectDecodeWork json_object_decode_work() noexcept;
NEOGRAPH_PROGRAM_API void                 reset_json_object_decode_work() noexcept;
#endif

class NEOGRAPH_PROGRAM_API TransactionEncoder {
public:
    /// Encodes by the tables of schema_data().
    explicit TransactionEncoder(RecordLimits limits);
    /// Encodes by the tables of `data`, which must outlive the encoder.
    TransactionEncoder(RecordLimits limits, const SchemaData& data);
    /// BadScope when scope.sequence is 0, or when a visible entry's sequence is not below scope.sequence (never forward).
    /// A visible entry that is not the record its text holds is refused: its text with the codes add_record's front
    /// door gives a text; BadScope when its format code or version is not the text's; BadOwnId when its own id is not
    /// kOwnIdBytes bytes for a format with an own id, or not empty for a format without one; the self member codes of
    /// add_record; IdMismatch when the text's self member is not its own id, or not the id the text's content gives.
    std::size_t add_segment(StreamScope scope);
    /// As add_segment(StreamScope) for a scope of checked runs: its entries are not checked again. BadScope when the
    /// sequence is 0, when a run holds an entry whose sequence is not below it, and for a null run.
    std::size_t add_segment(CheckedScope scope);
    /// Raises `counter` once for every visible entry add_segment(StreamScope) checks. Null turns counting off.
    void count_checks(CheckCounter* counter) noexcept { counter_ = counter; }
    /// Encodes one record, given as today's stored canonical text, as the next entry of `segment` (after any
    /// restated entries it needs). Returns where the record's own entry is. A record whose self member is not the id
    /// compute_own_id gives its text is refused with IdMismatch, after its fields are encoded; a restated record too.
    /// A reference to a record of another segment of the transaction names an entry of that segment (design §3.3):
    /// that segment becomes a peer of `segment`. A refused call leaves the encoder as it was.
    EntryRef add_record(std::size_t segment, std::string_view stored_text);
    /// Encodes one vouched record, trusting the caller's bytes to be canonical and its own id to match its content
    /// after checking text limits, strict JSON, and value limits once. A refused call leaves the encoder as it was.
    EntryRef add_record(std::size_t segment, const VouchedText& vouched);
    /// Encodes one already-parsed vouched sub-record referencing `doc_owner` without reparsing its text.
    EntryRef add_vouched_parsed_record(std::size_t segment, const neograph::json& doc_owner,
                                       neograph::detail::JsonNode parsed_node, std::string_view canonical_text);
    /// As add_record for the record of `stored_text` into `segment`, but first adds every record that the text embeds
    /// (at any depth, in field order, list order) to the segment `segment_of_kind` names for the owning stream of its
    /// format, unless an identical record (the same format code, own id and text) is already an entry of any segment of
    /// that stream, or visible to one (then it is reused). When `segment_of_kind` names none, a reference-only record is
    /// left to be restated where it is referenced, and any other record is refused with NoSegmentForStream. WrongStream
    /// when the record's own stream is not `segment`'s. A refused call leaves the encoder as it was.
    EntryRef add_record_tree(std::size_t segment, std::string_view stored_text, const SegmentRouter& segment_of_kind);
    /// As add_record_tree(segment, stored_text, segment_of_kind) for a vouched tree: parses the root text once without
    /// re-canonicalising or recomputing own ids, visits embedded records as members of that parsed document, and leaves
    /// the encoder unchanged on refusal.
    EntryRef add_record_tree(std::size_t segment, const VouchedText& vouched, const SegmentRouter& segment_of_kind);
    /// True when at least one vouched entry point succeeded on this encoder and no unvouched text entry point did.
    [[nodiscard]] bool all_vouched() const noexcept { return vouched_calls_ > 0 && text_calls_ == 0; }
    [[nodiscard]] std::size_t segment_count() const noexcept;
    /// The first call for a segment fills a member of the encoder that scope() hands a reference to: scope() is not safe
    /// to call from two threads on one encoder, as no other call of the encoder is.
    [[nodiscard]] const StreamScope& scope(std::size_t segment) const;
    /// The scope of `segment` as checked runs, as it was given or checked.
    [[nodiscard]] const CheckedScope& checked_scope(std::size_t segment) const;
    /// The entries of `segment` that later segments of its stream may name (make_visible_entry), as a checked run of
    /// the entries the encoder holds; it does not parse or check them again. BadScope when out of range.
    [[nodiscard]] CheckedRunPtr visible_run(std::size_t segment) const;
    /// The other segments of the transaction that tagged references of `segment`'s entries name, in the order of the
    /// first tag that named each, without repeats. Empty for a segment without a tag. BadScope when out of range.
    [[nodiscard]] const std::vector<std::size_t>& peers(std::size_t segment) const;
    /// The entries of every segment, in add_segment order.
    [[nodiscard]] std::vector<std::vector<SegmentEntry>> finish() const;
    /// Configures container version & optional flat sub-value shared-blob stager (default keeps v1 inline behavior).
    void set_shared_blob_stager(std::uint64_t container_version, SharedBlobStager* stager) noexcept {
        container_version_ = container_version;
        blob_stager_       = stager;
    }
    [[nodiscard]] std::uint64_t     container_version() const noexcept { return container_version_; }
    [[nodiscard]] SharedBlobStager* shared_blob_stager() const noexcept { return blob_stager_; }

    /// Moves the encoded CBOR tuple buffers out of the encoder while leaving
    /// entry identity, own_id, format_code, text, and reachability intact for
    /// a subsequent visible_run() or peers() read.
    [[nodiscard]] std::vector<std::vector<SegmentEntry>> take_entries();
    /// Returns deduplicated shared-blob 32-byte digests referenced by surviving entries of each segment.
    [[nodiscard]] std::vector<std::vector<std::string>> take_segment_blob_digests();

private:
    struct EncodedEntry {
        SegmentEntry        entry;
        std::string         text;
        bool                reaches_tag = false;  // holds a tagged reference, or names an entry of its segment that does
        mutable std::string content_digest;
        std::size_t         json_depth = 0;       // the container depth of the text
    };
    static constexpr std::size_t kEmptyEntryIdx      = static_cast<std::size_t>(-1);
    static constexpr std::size_t kHashIndexThreshold = 16;

    struct EntryIdSlot {
        std::uint64_t hash = 0;
        std::size_t   idx  = kEmptyEntryIdx;
    };
    struct VisibleIdSlot {
        std::uint64_t       hash       = 0;
        const VisibleEntry* ptr        = nullptr;
        bool                from_first = false;
    };
    struct SegmentState {
        CheckedScope                         scope;
        mutable std::optional<StreamScope>   flat;  // scope(), built when asked
        std::vector<EncodedEntry>            entries;
        std::vector<std::size_t>             peers;
        std::vector<std::string>             blob_digests;
        mutable std::vector<EntryIdSlot>     entries_index;
        mutable std::size_t                  entries_indexed_count = 0;
        mutable std::vector<VisibleIdSlot>   scope_index;
        mutable bool                         scope_indexed = false;
    };
    /// How many entries, peers, and blob digests each segment holds, and the call counters, to restore on a refused call.
    struct Mark {
        std::vector<std::size_t> entries;
        std::vector<std::size_t> peers;
        std::vector<std::size_t> blob_digests;
        std::size_t              vouched_calls = 0;
        std::size_t              text_calls    = 0;
    };

    /// What differs between unvouched text entries and vouched entries: canonical check, id recomputation, and
    /// per-value limit/strict-parse checks inside embedded records.
    struct EntryPolicy {
        bool check_canonical          = false;
        bool recompute_own_id         = false;
        bool validate_embedded_limits = false;
    };
    static constexpr EntryPolicy kTextPolicy{true, true, true};
    static constexpr EntryPolicy kVouchedPolicy{false, false, false};

    [[nodiscard]] Mark           mark() const;
    void                         rollback(const Mark& mark) noexcept;
    static void                  truncate(SegmentState& seg, std::size_t entries, std::size_t peers,
                                          std::size_t blob_digests) noexcept;
    [[nodiscard]] neograph::json parse_record_text(std::string_view stored_text, EntryPolicy policy) const;
    [[nodiscard]] ResolvedRecord resolve_record(neograph::detail::JsonNode raw, std::string_view stored_text) const;
    [[nodiscard]] ResolvedFields resolve_struct(neograph::detail::JsonNode raw, std::uint16_t struct_index) const;
    EntryRef add_record_impl(std::size_t segment, std::string_view stored_text, bool is_restated);
    EntryRef add_resolved_record(std::size_t segment, const neograph::json& doc_owner, const ResolvedRecord& rec,
                                 bool is_restated, EntryPolicy policy, neograph::json* mutable_for_hash);
    void add_embedded_subtree(std::string_view stored_text, const SegmentRouter& segment_of_kind);
    void place_embedded_record(const neograph::json& doc_owner, const ResolvedRecord& rec,
                               const SegmentRouter& segment_of_kind, EntryPolicy policy);
    void visit_embedded_in_fields(const neograph::json& doc_owner, const ResolvedFields& resolved,
                                  std::span<const FieldDecl> fields, const SegmentRouter& segment_of_kind,
                                  EntryPolicy policy);
    void visit_embedded_in_value(const neograph::json& doc_owner, neograph::detail::JsonNode value, const TypeNode& type,
                                 const SegmentRouter& segment_of_kind, EntryPolicy policy);
    /// True when a segment of `format`'s stream already holds the record, as an entry or as a visible entry; refuses with
    /// DuplicateEntry when one holds a record of the same format and own id with another content digest or text.
    [[nodiscard]] bool holds_identical(const FormatEntry& format, std::string_view own_id, std::string_view text) const;
    [[nodiscard]] std::string ensure_encoded_content_digest(const EncodedEntry& entry) const;
    [[nodiscard]] std::string ensure_visible_content_digest(const VisibleEntry& entry) const;
    [[nodiscard]] std::string content_digest_of_text(const FormatEntry& format, std::string_view text) const;
    void encode_fields(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                       const ResolvedFields& resolved, std::span<const FieldDecl> fields, std::size_t tuple_count,
                       bool is_table, std::size_t depth, EntryPolicy policy);
    void encode_value(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                      neograph::detail::JsonNode value, const TypeNode& type, std::string_view field_name,
                      std::size_t depth, EntryPolicy policy);
    void encode_reference(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                          neograph::detail::JsonNode target_val, std::optional<std::string_view> prechecked_canonical,
                          const TypeNode& type, std::size_t depth, EntryPolicy policy);
    [[nodiscard]] bool encode_existing_reference(std::string& out, std::size_t segment,
                                                 std::span<const std::uint32_t> allowed,
                                                 const FormatEntry& target_fmt, std::string_view target_own_id,
                                                 std::string_view target_canonical, std::size_t depth);
    [[nodiscard]] bool ensure_entries_index(const SegmentState& seg) const;
    void               rebuild_entries_index(const SegmentState& seg) const;
    void               index_new_entry(SegmentState& seg, std::size_t idx) const;
    [[nodiscard]] bool ensure_scope_index(const SegmentState& seg) const;

    /// Notes that the entry being encoded reaches a tagged reference.
    void note_reach(bool reaches) noexcept {
        if (reach_ != nullptr && reaches) {
            *reach_ = true;
        }
    }

    RecordLimits                              limits_;
    const SchemaData*                         data_;
    std::shared_ptr<const SchemaFieldLookups> custom_lookups_;
    const SchemaFieldLookups*                 lookups_       = nullptr;
    std::vector<SegmentState>                 segments_;
    CheckCounter*                             counter_       = nullptr;
    /// The flag of the entry being encoded; null outside add_resolved_record.
    bool*          reach_         = nullptr;
    TreeWalkState* tree_state_    = nullptr;
    std::size_t    vouched_calls_     = 0;
    std::size_t    text_calls_        = 0;
    bool           entries_taken_     = false;
    std::uint64_t  container_version_ = 1;
    SharedBlobStager* blob_stager_    = nullptr;
};

class NEOGRAPH_PROGRAM_API TransactionDecoder {
public:
    /// Decodes by the tables of schema_data().
    explicit TransactionDecoder(RecordLimits limits);
    /// Decodes by the tables of `data`, which must outlive the decoder.
    TransactionDecoder(RecordLimits limits, const SchemaData& data);
    /// The scope refusals of TransactionEncoder::add_segment, the visible entries included. `peers` are the segments of
    /// this decoder, by the order they are added in, that the segment's tagged references may name (the encoder's
    /// peers(segment) for the same order, or the segments a store loaded for the segment's peers column); a tag resolves
    /// only among their own entries, never in their frame prefix or first segment. BadScope when a peer is the segment
    /// itself or listed twice. A peer that is not added when a tag or a peer check needs it is BadScope too, so a peer may
    /// be added after the segment that lists it. A segment without a tag passes no peers, written `{}`.
    std::size_t add_segment(StreamScope scope, std::vector<SegmentEntry> entries, std::vector<std::size_t> peers,
                            std::uint64_t container_version = 1);
    /// As above for a scope of checked runs: its entries are not checked again (the sequence rules are).
    std::size_t add_segment(CheckedScope scope, std::vector<SegmentEntry> entries, std::vector<std::size_t> peers,
                            std::uint64_t container_version = 1);
    /// Configures optional shared-blob resolver and cache bypass mode (used by verification).
    void set_shared_blob_resolver(SharedBlobResolver* resolver, bool bypass_cache = false) noexcept {
        blob_resolver_     = resolver;
        blob_bypass_cache_ = bypass_cache;
    }
    /// Optional sink capturing every 32-byte shared-blob digest referenced during decode of `segment`.
    void set_observed_blob_digests(std::size_t segment, std::vector<std::string>* out);
    [[nodiscard]] JsonBlobDecodeContext blob_decode_context(std::size_t segment) const;
    /// Raises `counter` once for every visible entry add_segment(StreamScope, ...) checks. Null turns counting off.
    void count_checks(CheckCounter* counter) noexcept { counter_ = counter; }
    /// Total number of stored entry tuples decoded by this decoder.
    [[nodiscard]] std::uint64_t entry_decode_count() const noexcept { return entry_decodes_; }
    /// Raises `counter` once for every stored entry tuple decoded by this decoder. Null turns counting off.
    void count_decodes(CheckCounter* counter) noexcept { decode_counter_ = counter; }
    /// Total number of own-stream entry id comparisons made while resolving references in this decoder.
    [[nodiscard]] std::uint64_t own_id_comparison_count() const noexcept { return own_id_comparisons_; }
    /// Raises `counter` once for every own-stream entry id comparison made by this decoder. Null turns counting off.
    void count_own_id_comparisons(CheckCounter* counter) noexcept { own_id_comparison_counter_ = counter; }
    /// The most bytes the decoder holds for the values of the entries it rebuilt: the declared decoder_max_body_bytes of
    /// its tables' configuration (record_schema/configuration.json; 0 when the setting is not above 0).
    [[nodiscard]] std::size_t value_memo_bound() const noexcept { return value_memo_bound_; }
    /// The bytes the decoder holds for the values of the entries it rebuilt: for each held value, its JSON document and
    /// every chunk of the document's value and string pools, as allocated.
    [[nodiscard]] std::size_t value_memo_bytes() const noexcept { return value_memo_bytes_; }
    /// The rebuilt entries whose value the decoder did not hold because it would have passed the bound; their own-id
    /// check and the records that embed them parse their text.
    [[nodiscard]] std::uint64_t value_memo_fallbacks() const noexcept { return value_memo_fallbacks_; }
    /// Today's stored canonical text of one entry, with every reference expanded.
    [[nodiscard]] const std::string& rebuild_ref(std::size_t segment, std::size_t index);
    std::string rebuild(std::size_t segment, std::size_t index);
    /// rebuild, then verify_own_id on the result, returning a reference into decoder state.
    [[nodiscard]] const std::string& rebuild_and_verify_ref(std::size_t segment, std::size_t index);
    /// rebuild, then verify_own_id on the result. Returns the text.
    std::string rebuild_and_verify(std::size_t segment, std::size_t index);
    /// Verifies one entry's own id directly from its stored tuple and referenced child digests without rebuilding text.
    void verify_entry(std::size_t segment, std::size_t index);
    /// Rebuilds every entry of `segment` into decoder state and verifies that every listed peer was named by a tag.
    void rebuild_segment_verify_peers(std::size_t segment);
    /// A full-segment decode: rebuilds every entry of `segment` and returns the texts in entry order, then refuses with
    /// UnusedPeer when a listed peer was named by no tag of the segment's entries. A tag outside the listed peers is
    /// refused with MissingReference by rebuild and resolve_reference.
    std::vector<std::string> rebuild_segment(std::size_t segment);
    /// As rebuild, but nothing when a tagged reference is met while the entry is rebuilt (in the entry or in an entry it
    /// reaches), whether or not a listed peer could resolve it; the entry then stays unbuilt. An entry that is already
    /// built gives its text. The refusals of rebuild otherwise. The entries a scope makes visible are the ones this
    /// gives a text for, since a scope carries no peers.
    std::optional<std::string> rebuild_without_tags(std::size_t segment, std::size_t index);
    [[nodiscard]] const SegmentEntry& entry(std::size_t segment, std::size_t index) const;
    [[nodiscard]] RecordLimits limits() const noexcept { return limits_; }
    /// Resolves the reference item at the reader's position, with the same checks as rebuild expands it with. A tag
    /// resolves among the own entries of the listed peers whose format the peer's stream owns. The call changes nothing
    /// in the decoder: only a successful rebuild of an entry marks the peers its tags name.
    ResolvedReference resolve_reference(CborReader& reader, std::size_t segment, std::size_t index,
                                        const TypeNode& type);
    /// As resolve_reference, and also decodes and verifies the target entry of this transaction (the refusals of
    /// verify_entry) and gives the target's content digest in `content_digest`. The decoder counts the target's decode.
    ResolvedReference resolve_verified_reference(CborReader& reader, std::size_t segment, std::size_t index,
                                                 const TypeNode& type);

private:
    friend NEOGRAPH_PROGRAM_API CheckedRunPtr check_segment_visible_run(
        const SchemaData& data, const CheckedScope& scope, const std::vector<SegmentEntry>& entries,
        RecordLimits limits, CheckCounter* counter, CheckCounter* decode_counter, std::uint64_t container_version,
        SharedBlobResolver* blob_resolver, bool bypass_blob_cache);
    enum class RebuildState : std::uint8_t { Unbuilt, InProgress, Built };
    enum class DecodeMode : std::uint8_t { Expanded, ExpandedDirect, ShallowPreimage };
    enum class EntryVerifyState : std::uint8_t { Unchecked, Checking, Verified };
    enum class DirectState : std::uint8_t { Unbuilt, InProgress, Built, ReachesTag };
    enum class DigestRequest : std::uint8_t { None, VerifyOnly, Optional, RequiredForShallow };
    struct DirectExpansion {
        bool           oversized   = false;
        std::size_t    bytes       = 0;
        std::size_t    height      = 0;
        std::size_t    budget_used = 0;
        std::size_t    json_depth  = 1;
        neograph::json value;
    };
    struct DecodedValue;
    struct DecodedObject;
    struct DecodedEntry;
    struct OwnIdLookup;
    struct EntryState {
        explicit EntryState(SegmentEntry stored) noexcept : entry(std::move(stored)) {}

        SegmentEntry                                     entry;
        std::shared_ptr<const DecodedEntry>              decoded;
        RebuildState                                     rebuild_state         = RebuildState::Unbuilt;
        std::string                                      rebuilt;
        neograph::json                                   rebuilt_value;  // the value `rebuilt` is the canonical text of,
                                                                         // when held
        bool                                             value_held            = false;
        std::size_t                                      rebuilt_depth         = 0;
        std::vector<std::pair<std::size_t, std::size_t>> rebuilt_children;
        bool                                             rebuilt_verified      = false;
        EntryVerifyState                                 verify_state          = EntryVerifyState::Unchecked;
        std::size_t                                      verified_depth        = 0;
        std::string                                      content_digest;
        DirectState                                      direct_state          = DirectState::Unbuilt;
        std::string                                      direct_text;
        bool                                             direct_text_oversized = false;
        std::size_t                                      direct_depth          = 0;
        std::size_t                                      direct_json_bytes     = 0;
        std::size_t                                      direct_json_height    = 0;
        std::size_t                                      direct_container_depth = 0;  // the container depth of direct_text
    };
    struct SegmentState {
        CheckedScope                                 scope;
        std::vector<EntryState>                      entries;
        std::vector<std::size_t>                     peers;
        std::vector<bool>                            peer_named;  // per peer: a tag resolved into it
        std::unordered_map<std::string, std::string> scope_content_digests;
        std::shared_ptr<const OwnIdLookup>           own_id_lookup;
        std::uint64_t                                container_version     = 1;
        std::vector<std::string>*                    observed_blob_digests = nullptr;
    };

    const OwnIdLookup&  ensure_own_id_lookup(std::size_t segment);
    const DecodedEntry& ensure_decoded_entry(std::size_t segment, std::size_t index);
    DecodedObject       parse_entry_object(CborReader& reader, std::span<const FieldDecl> fields, bool is_table,
                                           std::size_t rel_depth, const JsonBlobDecodeContext& blob_ctx);
    DecodedValue        parse_entry_value(CborReader& reader, const TypeNode& type, std::string_view field_name,
                                          std::size_t rel_depth, const JsonBlobDecodeContext& blob_ctx);
    neograph::json      evaluate_decoded_object(const DecodedObject& parsed_obj, std::string_view tuple_bytes,
                                                const FormatEntry* table_format, std::uint64_t table_version,
                                                std::size_t segment, std::size_t index,
                                                const std::optional<std::string>& own_id_str, std::size_t depth,
                                                DecodeMode mode, std::size_t* max_reached_depth = nullptr,
                                                DirectExpansion* expanded = nullptr,
                                                const std::optional<std::string>& direct_own_id = std::nullopt,
                                                bool collect_direct = false);
    neograph::json      evaluate_decoded_value(const DecodedValue& parsed_val, std::string_view tuple_bytes,
                                               std::size_t segment, std::size_t index, std::size_t depth,
                                               DecodeMode mode, std::size_t* max_reached_depth = nullptr,
                                               DirectExpansion* expanded = nullptr, bool collect_direct = false);
    void                verify_rebuilt_subtree(std::size_t segment, std::size_t index);
    /// The entry's text, rebuilt or found built (its depth counted from `depth`); the reference stays valid for the
    /// decoder's life, beside the entry's rebuilt_value.
    const std::string&  rebuild_at(std::size_t segment, std::size_t index, std::size_t depth,
                                   std::size_t* max_reached_depth);
    neograph::json decode_entry_object_direct(std::size_t segment, std::size_t index, std::size_t depth,
                                              std::size_t* max_reached_depth = nullptr);
    neograph::json decode_reference(CborReader& reader, std::size_t segment, std::size_t index,
                                    const TypeNode& type, std::size_t depth,
                                    std::size_t* max_reached_depth = nullptr,
                                    DigestRequest digest_request = DigestRequest::None);
    static void    store_expanded_direct_text(EntryState& state, const DirectExpansion& expanded);
    std::string    verify_and_digest_entry(std::size_t segment, std::size_t index, bool need_content_digest,
                                           std::size_t depth = 0, std::size_t* max_reached_depth = nullptr,
                                           bool collect_direct = false);
    std::string    visible_content_digest(std::size_t segment, const VisibleEntry& entry);
    /// resolve_reference, and the position in the segment's peers of the peer a tag resolved into.
    ResolvedReference resolve_reference_at(CborReader& reader, std::size_t segment, std::size_t index,
                                           const TypeNode& type, std::optional<std::size_t>& peer_position,
                                           DigestRequest digest_request = DigestRequest::None,
                                           std::size_t depth = 0, std::size_t* max_reached_depth = nullptr,
                                           bool collect_direct = false);

    void note_entry_decode() noexcept {
        ++entry_decodes_;
        if (decode_counter_ != nullptr) {
            decode_counter_->fetch_add(1, std::memory_order_relaxed);
        }
    }
    bool same_own_id(std::string_view lhs, std::string_view rhs) noexcept {
        ++own_id_comparisons_;
        if (own_id_comparison_counter_ != nullptr) {
            own_id_comparison_counter_->fetch_add(1, std::memory_order_relaxed);
        }
        return lhs == rhs;
    }

    RecordLimits              limits_;
    const SchemaData*         data_;
    std::vector<SegmentState> segments_;
    /// The peer positions the tags of the entry being rebuilt have named so far; null outside a rebuild.
    std::vector<std::size_t>*                         named_            = nullptr;
    /// Own-transaction child entries decoded while rebuilding one entry; null outside a rebuild.
    std::vector<std::pair<std::size_t, std::size_t>>* rebuilt_children_ = nullptr;
    /// Set while rebuild_without_tags runs: the flag a tagged reference sets before it is refused.
    bool* tag_met_ = nullptr;
    CheckCounter*             counter_                   = nullptr;
    CheckCounter*             decode_counter_            = nullptr;
    CheckCounter*             own_id_comparison_counter_ = nullptr;
    std::uint64_t             entry_decodes_             = 0;
    std::uint64_t             own_id_comparisons_        = 0;
    std::size_t               value_memo_bound_          = 0;
    std::size_t               value_memo_bytes_          = 0;
    std::uint64_t             value_memo_fallbacks_      = 0;
    SharedBlobResolver*       blob_resolver_             = nullptr;
    bool                      blob_bypass_cache_         = false;
};

/// Today's id rule (design §2.1 (b-i)) on a rebuilt text: the declared projection, its canonical bytes, the hash.
NEOGRAPH_PROGRAM_API void verify_own_id(std::string_view stored_text, const SegmentEntry& entry);
/// As verify_own_id, by the tables of `data`.
NEOGRAPH_PROGRAM_API void verify_own_id(const SchemaData& data, std::string_view stored_text, const SegmentEntry& entry);
/// The id today's rule gives `stored_text`, by the declared projection of its format and version; "" for a format
/// without an own id. UnknownFormat / UnknownTable / BadRecordText as add_record steps 1-4.
NEOGRAPH_PROGRAM_API std::string compute_own_id(std::string_view stored_text);
/// As compute_own_id, by the tables of `data`: the record's format, version and self member are read under the
/// names that set's tables give those fields.
NEOGRAPH_PROGRAM_API std::string compute_own_id(const SchemaData& data, std::string_view stored_text);
NEOGRAPH_PROGRAM_API std::string own_id_bytes(std::string_view sha256_identity);  // BadDigest unless is_sha256_identity
NEOGRAPH_PROGRAM_API std::string own_id_text(std::string_view own_id);            // "sha256:" + lowercase hex; BadOwnId unless kOwnIdBytes
/// The rules with the limits the schema data declares for the restart frame size.
NEOGRAPH_PROGRAM_API ContainerRules container_rules(std::uint64_t max_body_bytes, std::size_t max_depth);
/// The rules with the largest restart frame size the caller's configuration declares (a codec built from a configuration
/// accepts no profile above its own limit).
NEOGRAPH_PROGRAM_API ContainerRules container_rules(std::uint64_t max_body_bytes, std::size_t max_depth,
                                                    std::uint64_t max_restart_frame_k);

}  // namespace neograph::program::detail::record_v3

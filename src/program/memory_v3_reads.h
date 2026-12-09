#pragma once

// The reads of the v3 in-memory store (design 3.3, 4.4, 6.0 rule 5 and 7): the validator's reads and the public reads
// of the memory store, served from the layout of memory_v3_layout.h through the stream reader of memory_v3_codec.h.
// Nothing here writes. Every value is decoded from stored segments by the codec's readers, which compare each column and
// index row of a segment with its decoded body.
//
// ONE CODEC PER LAYOUT. The profile table of a codec is part of how a stored frame is read (the restart frame size of a
// profile decides where a frame starts). A layout read through a second codec object with other settings would misread
// its frames, so the two are owned together: a MemoryV3Storage builds its codec once and never replaces it, and every
// read and every write goes through it. A caller that needs the codec for a write takes it from the storage.
//
// LOCKING. The component takes no lock of the store; its user holds the store's mutex.
//   * "The mutex" is also a gate that keeps every write out for the whole call (memory_v3_codec.h, LOCKING). A read writes
//     the codec's kept scopes and counters, which have a lock of their own; the storage adds no state of its own.
//   * Every read below runs under the mutex for the whole call: each one decodes through the codec's read_* functions,
//     which compare the columns of a segment with the layout's refs, ordinal tables and index rows while they decode.
//   * A MemoryV3Reads object memoizes the histories it replays. It is valid for one critical section (one validation and
//     the write after it) and must be dropped before the mutex is released: a later commit does not refresh it.
//   * Reading outside the mutex needs reader overloads of the codec that take a captured snapshot together with the
//     copied run ref, the ordinal rows and the index rows of the segment (see the report of this slice); the functions
//     here are shaped so that such a split replaces the layout argument and nothing else.

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "transition_history_fold.h"
#include "transition_validator.h"

#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program::detail::memory_v3 {

/// A read that is not implemented. Held only by the stubs of the tests-first commit.
class NEOGRAPH_PROGRAM_API ReadsNotImplemented : public std::logic_error {
public:
    ReadsNotImplemented() : std::logic_error("the v3 reads are not implemented") {}
};

/// Which chain of a run's stored history is broken.
enum class HistoryReason : std::uint8_t {
    EventSequence,    // a segment's events are not the ones that bring the run record's event count from the previous
                      // segment's count to its own
    EffectSequence,   // the same for the effect outbox entries and the effect count
    CommandSequence,  // a command-bearing segment's commands do not follow the previous command-bearing segment's
};

/// A run's stored history that contradicts itself across segments (a record written twice, a gap). The reader's
/// "corrupt" for the chains that no column covers: std::invalid_argument, as the stores throw for a stored record that
/// contradicts itself.
class NEOGRAPH_PROGRAM_API HistoryCorrupt : public std::invalid_argument {
public:
    HistoryCorrupt(HistoryReason reason, const std::string& message) : std::invalid_argument(message), reason_(reason) {}
    [[nodiscard]] HistoryReason reason() const noexcept { return reason_; }

private:
    HistoryReason reason_;
};

/// The codec and the layout of one store, tied by ownership (one codec per layout, for the layout's whole life).
class NEOGRAPH_PROGRAM_API MemoryV3Storage {
public:
    /// std::invalid_argument (a RecordV3Error) when the configuration cannot be written, as MemoryV3Codec; and
    /// std::invalid_argument when layout.chunk_segments is 0.
    /// `scopes` bounds the streams the codec keeps a scope for (see memory_v3_codec.h, KEPT SCOPES).
    MemoryV3Storage(const record_v3::Configuration& configuration, LayoutOptions layout_options,
                    KeptScopeOptions scopes = {});
    ~MemoryV3Storage();
    MemoryV3Storage(const MemoryV3Storage&) = delete;
    MemoryV3Storage& operator=(const MemoryV3Storage&) = delete;

    [[nodiscard]] const MemoryV3Codec& codec() const noexcept;
    [[nodiscard]] MemoryV3Layout&       layout() noexcept;
    [[nodiscard]] const MemoryV3Layout& layout() const noexcept;

private:
    std::unique_ptr<MemoryV3Codec>  codec_;
    std::unique_ptr<MemoryV3Layout> layout_;
};

/// The run head the validator compares a request with, owned (transition::CurrentHead only points at its members).
struct CurrentRun {
    ProgramRunRecord                     run_record;
    ProgramJournalRecord                 journal_record;
    std::optional<MigrationPlan>         migration_plan;
    /// The canonical bytes of the head's publication, only when the request's journal id is the run ref's head id (design
    /// 6.0 rule 5) and the head segment holds a publication; empty otherwise. A takeover's head segment holds none.
    std::string                          last_publication_bytes;
    std::optional<ProgramExecutionLease> lease;

    /// The view the validator takes; it points into this object, which must outlive the call.
    [[nodiscard]] transition::CurrentHead head() const {
        return transition::CurrentHead{run_record, journal_record, migration_plan, last_publication_bytes};
    }
};

/// Store-neutral public reads over a `V3LayoutSource`. Callers hold any required lock for the duration of a call.
class NEOGRAPH_PROGRAM_API V3Reader {
public:
    struct VerifiedHistory {
        std::vector<ProgramContextPublication> contexts;
        std::vector<HookOutboxEntry>           hooks;
        ProgramRunRecord                       run_record;
    };

    /// The context publications after an epoch, oldest first, and the newest publication not after it (the one the first
    /// of them follows; none when the stream holds no epoch at or below it).
    struct ContextTail {
        std::vector<ProgramContextPublication>   publications;
        std::optional<ProgramContextPublication> before;
    };

    template <typename T>
    struct CountedTailResult {
        std::vector<T>               entries;
        std::optional<std::uint64_t> earliest_before;
        bool                         reached_first_v3 = false;
    };

    struct CommandTailResult {
        std::vector<ProgramJavaScriptCommandJournalEntry> commands;
        std::optional<std::uint64_t>                      earliest_sequence;
        bool                                              reached_first_v3 = false;
    };

    V3Reader(V3CodecEnv env, const V3LayoutSource& layout) noexcept : env_(env), layout_(&layout) {}

    [[nodiscard]] std::optional<ProgramRunPublicationHead>     run_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunRecord>              run(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramJournalRecord>          latest(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::vector<ProgramEvent>                        events(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] CountedTailResult<ProgramEvent>                  events_with_boundary(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramEffectOutboxEntry>            effects(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] CountedTailResult<ProgramEffectOutboxEntry>      effects_with_boundary(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] CommandTailResult                                javascript_commands_with_boundary(std::string_view owner, std::string_view run_id, std::uint64_t after) const;

    [[nodiscard]] std::optional<ProgramRunRecord> splice_seeded_histories(
        std::string_view                                   owner,
        std::string_view                                   run_id,
        const ProgramJournalRecord&                        v2_head_journal,
        bool                                               check_hook_transitions,
        std::vector<ProgramContextPublication>&            contexts,
        std::vector<ProgramChildSynthesisRecord>&          syntheses,
        transition::HookHeadFold&                          hooks,
        std::vector<ProgramJavaScriptCommandJournalEntry>& commands,
        std::set<std::string, std::less<>>&                invalid_hook_invocations) const;

    [[nodiscard]] std::vector<ProgramContextPublication> context_publications(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    /// The publications after epoch `after`, found by a walk back from the head that stops at the newest epoch not after
    /// it: it fetches the frames the answer lies in. It verifies the segments it walks and, in the SQLite store's read, the
    /// link from the epoch it follows to the first epoch it returns. A break or a non-monotonic epoch below the epoch it
    /// stops at, and a head epoch that `after` already covers, are seen only by the stored-history verification
    /// (`verify_stored_history_sync`), which checks the whole chain.
    [[nodiscard]] ContextTail                              context_publications_tail(std::string_view owner, std::string_view run_id,
                                                                                     std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::vector<HookOutboxEntry>             hook_outbox_entries(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<VerifiedHistory>           histories_with_head(std::string_view owner,
                                                                               std::string_view run_id) const;
    [[nodiscard]] std::optional<MigrationPlan>             migration_plan(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramRunLineage>            lineage(std::string_view owner, std::string_view lineage_id) const;
    [[nodiscard]] std::optional<ProgramRunLineage>            run_lineage(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunLineage>            lineage_head(std::string_view owner, std::string_view lineage_id, std::string_view head_id) const;
    [[nodiscard]] std::optional<ProgramRunGeneration>         generation(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<GraphMigrationCapsule>        graph_migration_capsule(std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const;
    [[nodiscard]] std::optional<ProgramExecutionLease>        execution_lease(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramChildRelationHead> child_relation_head(std::string_view owner, std::string_view parent_run_id) const;
    [[nodiscard]] std::optional<ProgramChildRelation>     child_relation(std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const;
    [[nodiscard]] std::vector<ProgramChildRelation>       child_relations(std::string_view owner, std::string_view parent_run_id, bool open_only) const;

    [[nodiscard]] bool writer_is_stale(std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const;

    [[nodiscard]] std::optional<CurrentRun> current_run(std::string_view owner, std::string_view run_id,
                                                        std::string_view request_journal_id,
                                                        bool             with_migration_plan = true) const;

private:
    V3CodecEnv            env_;
    const V3LayoutSource* layout_;
};

/// The validator's reads over a `V3LayoutSource`, for one owner scope, memoizing replayed histories per run.
class NEOGRAPH_PROGRAM_API V3Reads final : public transition::TransitionReads {
public:
    V3Reads(V3CodecEnv env, const V3LayoutSource& layout, std::string_view owner_scope);
    ~V3Reads() override;
    V3Reads(const V3Reads&) = delete;
    V3Reads& operator=(const V3Reads&) = delete;

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view run_id, std::string_view lineage_head_id) override;
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override;
    transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view run_id) override;
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override;
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override;
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override;
    std::optional<std::string> run_lineage_id(std::string_view run_id) override;
    transition::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override;
    transition::TransitionReads::LatestContextPublication latest_context_publication(std::string_view run_id) override;
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override;
    transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override;
    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id, const ProgramRunRecord& run) override;
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override;
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override;
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// The public reads of the memory store (the `_sync` loads of InMemoryProgramTransitionStore), answered from the layout.
/// An empty owner or run id reads as absent, a run reads as absent until its run ref exists, and an owner, run, lineage
/// or parent the layout does not know reads as absent or empty, as in today's store.
class NEOGRAPH_PROGRAM_API MemoryV3Reader {
public:
    explicit MemoryV3Reader(const MemoryV3Storage& storage) noexcept : storage_(&storage) {}

    [[nodiscard]] std::optional<ProgramRunPublicationHead>     run_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunRecord>              run(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramJournalRecord>          latest(std::string_view owner, std::string_view run_id) const;

    /// The events, effects and commands after a sequence, in sequence order. Events and effects walk the run stream from
    /// its head back to the first segment whose run record already counts no more than `after`; commands walk from the
    /// segment the run ref names as the latest command. HistoryCorrupt for a chain that does not hold across the segments
    /// that were read.
    [[nodiscard]] std::vector<ProgramEvent>                        events(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramEffectOutboxEntry>            effects(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view owner, std::string_view run_id, std::uint64_t after) const;

    /// The histories that are folded over the whole run stream.
    [[nodiscard]] std::vector<ProgramContextPublication> context_publications(std::string_view owner, std::string_view run_id, std::uint64_t after) const;
    [[nodiscard]] std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::vector<HookOutboxEntry>             hook_outbox_entries(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<MigrationPlan>             migration_plan(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramRunLineage> lineage(std::string_view owner, std::string_view lineage_id) const;
    /// std::invalid_argument (a StoredSegmentCorrupt) for a run that names a lineage the layout has no ref for.
    [[nodiscard]] std::optional<ProgramRunLineage> run_lineage(std::string_view owner, std::string_view run_id) const;
    [[nodiscard]] std::optional<ProgramRunLineage> lineage_head(std::string_view owner, std::string_view lineage_id, std::string_view head_id) const;
    [[nodiscard]] std::optional<ProgramRunGeneration> generation(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const;
    [[nodiscard]] std::optional<ProgramExecutionLease> execution_lease(std::string_view owner, std::string_view run_id) const;

    [[nodiscard]] std::optional<ProgramChildRelationHead> child_relation_head(std::string_view owner, std::string_view parent_run_id) const;
    [[nodiscard]] std::optional<ProgramChildRelation>     child_relation(std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const;
    [[nodiscard]] std::vector<ProgramChildRelation>       child_relations(std::string_view owner, std::string_view parent_run_id, bool open_only) const;

    /// Whether a writer that names `expected_fence` is below the fence stored for the run: the fence of the run ref, read
    /// without decoding a segment. The store answers Stale for it before the validator, for a publication and for a takeover
    /// alike (transition::writer_fence_is_below_stored, which the current store calls too). False for a run without a ref,
    /// which has no fence to be below.
    [[nodiscard]] bool writer_is_stale(std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const;

    /// The run head for a validation: the run record, the journal record, the migration plan (read only when
    /// `with_migration_plan`; the validator compares it only for a publication that carries one), the execution lease, and
    /// the head's publication bytes when `request_journal_id` is the run ref's head id. Nothing for a run without a ref.
    [[nodiscard]] std::optional<V3Reader::VerifiedHistory> histories_with_head(std::string_view owner,
                                                                               std::string_view run_id) const;
    [[nodiscard]] std::optional<CurrentRun> current_run(std::string_view owner, std::string_view run_id,
                                                        std::string_view request_journal_id,
                                                        bool             with_migration_plan = true) const;

private:
    const MemoryV3Storage* storage_;
};

/// The validator's reads over the layout, for one owner scope. Valid for one critical section (see the header).
class NEOGRAPH_PROGRAM_API MemoryV3Reads final : public transition::TransitionReads {
public:
    MemoryV3Reads(const MemoryV3Storage& storage, std::string_view owner_scope);
    ~MemoryV3Reads() override;
    MemoryV3Reads(const MemoryV3Reads&) = delete;
    MemoryV3Reads& operator=(const MemoryV3Reads&) = delete;

    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view run_id, std::string_view lineage_head_id) override;
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override;
    transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view run_id) override;
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override;
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override;
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override;
    std::optional<std::string> run_lineage_id(std::string_view run_id) override;
    transition::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override;
    transition::TransitionReads::LatestContextPublication latest_context_publication(std::string_view run_id) override;
    /// A store that reads a history back from bytes checks that the context publications are an intact chain.
    bool context_history_is_intact(const std::vector<ProgramContextPublication>& history) override;
    transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override;
    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id, const ProgramRunRecord& run) override;
    std::optional<HookOutboxEntry> hook_head_for_invocation(
        std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) override;
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override;
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override;
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id, Lock lock) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace neograph::program::detail::memory_v3

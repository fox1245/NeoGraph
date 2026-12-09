#pragma once

// The reads of one write of the binary record layout, made in its own transaction by its first batch: for every stream
// the write names (its lock plan), its identity, its ref, whether the older layout holds it, and the segments of its
// head frame; for every lineage its generation rows; for every relation parent its children's index rows.
// A seeded layout answers every layout read of the write's validation and planning from them. A read the seed does not
// hold is a miss: it is counted and answered by its own statement, never from the seed.

#include "memory_v3_layout.h"
#include "postgres_v3_mixed_reads.h"
#include "postgres_v3_source.h"
#include "publication_plan.h"

#include <libpq-fe.h>
#include <neograph/api.h>

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <stdexcept>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::program::detail::postgres_v3 {

/// Thrown cleanly inside `read_first_batch` or `read_second_batch` (after rolling back the attempt's transaction)
/// when a concurrent transaction created a ref/identity row or assigned a run's lineage before this attempt locked it.
class NEOGRAPH_PROGRAM_API PostgresSeedRetryRequired final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

struct PostgresCommittedOrdinals {
    std::string                                                                     owner_scope;
    std::optional<std::uint64_t>                                                    owner;
    std::vector<std::pair<std::string, std::uint64_t>>                              runs;
    std::vector<std::pair<std::string, std::uint64_t>>                              lineages;
    std::vector<std::tuple<std::string, std::uint64_t, std::string>>                run_lineages;
    std::vector<std::tuple<std::string, std::string, std::uint64_t, std::uint64_t>> lineage_active_runs;
    std::vector<std::tuple<std::string, std::uint64_t, std::string, std::uint64_t>> lineage_generation_runs;
};

/// Committed surrogate ordinals cached per `PostgreSQLProgramTransitionStore` instance to avoid Round 0 ordinal lookups.
struct PostgresOrdinalCache {
    mutable std::shared_mutex                                                                           mutex;
    std::map<std::string, std::uint64_t, std::less<>>                                                   owners;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t, std::less<>>                         runs;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t, std::less<>>                         lineages;
    std::map<std::pair<std::uint64_t, std::string>, std::pair<std::uint64_t, std::string>, std::less<>> run_lineages;
    std::map<std::pair<std::uint64_t, std::string>, std::pair<std::string, std::uint64_t>, std::less<>>
        lineage_active_runs;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t, std::less<>>
        lineage_active_generations;
    std::map<std::tuple<std::uint64_t, std::string, std::uint64_t>, std::pair<std::string, std::uint64_t>, std::less<>>
        lineage_generation_runs;

    void invalidate_owner(std::string_view owner_scope) {
        std::unique_lock lock(mutex);
        const auto       owner_it = owners.find(owner_scope);
        if (owner_it == owners.end()) return;
        const std::uint64_t owner_ord = owner_it->second;
        owners.erase(owner_it);
        const auto erase_owner = [owner_ord](auto& entries) {
            for (auto it = entries.begin(); it != entries.end();) {
                if (it->first.first == owner_ord) it = entries.erase(it);
                else ++it;
            }
        };
        erase_owner(runs);
        erase_owner(lineages);
        erase_owner(run_lineages);
        erase_owner(lineage_active_runs);
        erase_owner(lineage_active_generations);
        for (auto it = lineage_generation_runs.begin(); it != lineage_generation_runs.end();) {
            if (std::get<0>(it->first) == owner_ord) it = lineage_generation_runs.erase(it);
            else ++it;
        }
    }

    void record_committed(const PostgresCommittedOrdinals&                                    ordinals,
                          const std::vector<std::pair<std::uint64_t, std::uint64_t>>& assigned_run_lineages) {
        if (!ordinals.owner) return;
        std::unique_lock                   lock(mutex);
        const std::uint64_t                owner_ord = *ordinals.owner;
        owners[ordinals.owner_scope]                 = owner_ord;
        std::map<std::uint64_t, std::string> run_id_by_ord;
        std::map<std::uint64_t, std::string> lin_id_by_ord;
        for (const auto& [id, ord] : ordinals.runs) {
            runs[{owner_ord, id}] = ord;
            run_id_by_ord.emplace(ord, id);
        }
        for (const auto& [id, ord] : ordinals.lineages) {
            lineages[{owner_ord, id}] = ord;
            lin_id_by_ord.emplace(ord, id);
        }
        for (const auto& [run_id, lin_ord, lin_id] : ordinals.run_lineages) {
            run_lineages[{owner_ord, run_id}] = {lin_ord, lin_id};
        }
        for (const auto& [lin_id, run_id, run_ord, active_gen] : ordinals.lineage_active_runs) {
            lineage_active_runs[{owner_ord, lin_id}]        = {run_id, run_ord};
            lineage_active_generations[{owner_ord, lin_id}] = active_gen;
        }
        for (const auto& [lin_id, gen_ord, run_id, run_ord] : ordinals.lineage_generation_runs) {
            lineage_generation_runs[{owner_ord, lin_id, gen_ord}] = {run_id, run_ord};
        }
        for (const auto& [run_ord, lin_ord] : assigned_run_lineages) {
            const auto r_it = run_id_by_ord.find(run_ord);
            const auto l_it = lin_id_by_ord.find(lin_ord);
            if (r_it != run_id_by_ord.end() && l_it != lin_id_by_ord.end()) {
                run_lineages[{owner_ord, r_it->second}] = {lin_ord, l_it->second};
            }
        }
    }

    void erase_lineage_active_run(std::uint64_t owner_ord, std::string_view lineage_id) {
        std::unique_lock lock(mutex);
        const std::pair  key{owner_ord, std::string(lineage_id)};
        lineage_active_runs.erase(key);
        lineage_active_generations.erase(key);
    }

    void erase_lineage_generation_run(std::uint64_t owner_ord, std::string_view lineage_id, std::uint64_t gen_ord) {
        std::unique_lock lock(mutex);
        if (const auto it = lineage_generation_runs.find(std::tuple{owner_ord, std::string(lineage_id), gen_ord});
            it != lineage_generation_runs.end()) {
            lineage_generation_runs.erase(it);
        }
    }

    void record_lineage_active_run_by_scope(std::string_view owner_scope, std::string_view lineage_id,
                                            std::string_view run_id, std::optional<std::uint64_t> gen_ord) {
        std::unique_lock lock(mutex);
        const auto       o_it = owners.find(owner_scope);
        if (o_it == owners.end()) return;
        const std::uint64_t owner_ord = o_it->second;
        const auto          r_it      = runs.find(std::pair{owner_ord, std::string(run_id)});
        if (r_it == runs.end()) return;
        const std::string lin_key(lineage_id);
        const std::string run_key(run_id);
        lineage_active_runs[{owner_ord, lin_key}] = {run_key, r_it->second};
        if (gen_ord) {
            lineage_active_generations[{owner_ord, lin_key}]      = *gen_ord;
            lineage_generation_runs[{owner_ord, lin_key, *gen_ord}] = {run_key, r_it->second};
        } else {
            lineage_active_generations.erase({owner_ord, lin_key});
        }
    }

    void erase_lineage_active_run_if_generation_differs(std::string_view owner_scope, std::string_view lineage_id,
                                                        std::uint64_t active_gen) {
        std::unique_lock lock(mutex);
        const auto       o_it = owners.find(owner_scope);
        if (o_it == owners.end()) return;
        const std::pair key{o_it->second, std::string(lineage_id)};
        if (const auto git = lineage_active_generations.find(key);
            git != lineage_active_generations.end() && git->second == active_gen &&
            lineage_active_runs.find(key) != lineage_active_runs.end()) {
            return;
        }
        lineage_active_runs.erase(key);
        lineage_active_generations.erase(key);
    }

    void erase_lineage_active_run_by_scope(std::string_view owner_scope, std::string_view lineage_id) {
        std::unique_lock lock(mutex);
        const auto       o_it = owners.find(owner_scope);
        if (o_it == owners.end()) return;
        const std::pair key{o_it->second, std::string(lineage_id)};
        lineage_active_runs.erase(key);
        lineage_active_generations.erase(key);
    }
};

/// What a write reads first, by id.
struct PostgresSeedRequest {
    std::vector<std::string>                         lineages;          // by lineage id
    std::vector<std::string>                         runs;              // by run id
    std::vector<std::string>                         run_lineages;      // runs whose named lineage is read
    std::vector<std::string>                         relation_parents;  // by parent run id, with their children
    /// Optional per-parent child_run_id filter. Empty vector skips kSeedChildrenSql; non-empty uses
    /// kSeedChildrenForChildrenSql with those child_run_ids.
    std::map<std::string, std::vector<std::string>>  relation_children_filter;
    /// Slice 11 per-stream lock plans (`Share` or `Update`); when populated, drive Rule-6 ordered locking.
    std::vector<transition::StreamLock>                lineage_locks;
    std::vector<transition::StreamLock>                run_locks;
    std::vector<transition::StreamLock>                relation_locks;
    /// Generation `(lineage_id, generation_ordinal)` whose owning run must be locked `Share` in Group 2 after Group 1.
    std::vector<std::pair<std::string, std::uint64_t>> generation_runs;
    bool                                               needs_active_generation_runs = false;
    bool                                               needs_source_logical_run     = false;
    PostgresOrdinalCache*                              ordinal_cache                = nullptr;
    /// The publication's effect ids, by run: the ones its run already holds.
    std::vector<std::pair<std::string, std::vector<std::string>>> effect_ids;
    /// The entities the write creates when they are absent (its run, its new lineage, a relation write's child): the
    /// second batch inserts the absent ones.
    std::vector<std::string> new_runs;
    std::vector<std::string> new_lineages;
};

/// What one read of the store reads in its one pipeline, by id (`PostgresSeededLayout::read_snapshot`).
struct PostgresReadRequest {
    struct Generation {
        std::string   lineage_id;
        std::uint64_t generation = 0;
    };
    struct RelationRow {
        std::string parent_run_id;
        std::string child_run_id;
    };
    std::vector<std::string> runs;            // a run's ref, its frame windows and the id of the lineage it names
    /// Of `runs`, the ones whose index rows the read asks for (the effect and synthesis rows of the segments in its
    /// windows), and the ones whose lineage's generation list it asks for: a read whose reader decodes segments of the
    /// run looks up the rows of the entries those segments hold (an effect or a synthesis record is checked against its
    /// index row, a segment that starts a generation against the generation's row).
    std::vector<std::string> run_index_rows;
    std::vector<std::string> run_lineage_generations;
    std::vector<std::string> run_lineages;    // the lineage a run names, with its frame (a run of `runs`)
    std::vector<std::string> lineages;        // by lineage id, with its frame and its generation rows
    std::vector<Generation>  generations;     // one generation of a lineage, with the frame of the segment it names
    std::vector<std::string> relation_heads;  // a relation set's ref and head frame, by parent run id
    std::vector<RelationRow> relation_rows;   // one child's row of a relation set, with the frame of its segment
    /// The read walks a stream's history (events, effects, contexts, hooks, older heads): segments no statement can
    /// name ahead, so it is sent in the open form from the start.
    bool walks_history = false;
    /// The older layout's read of this kind looks only into the head table whose row the presence column of the read's
    /// statement tests, or into a table whose rows need a row of that table (a foreign key): a stream that the read's
    /// snapshot shows in neither layout is answered absent from that snapshot, without the older layout's statement.
    bool absent_in_both_is_absent = false;
};

/// The statements a seed sends, by what each reads: a write's first batch and a read's pipeline.
enum class PostgresSeedStatement : std::uint8_t {
    LockSession, AfterSessionHold, Begin, LockTransaction, UnlockSession, Profiles, TransactionId, Injected,
    ResolveOwner, ResolveLineage, ResolveRun, ResolveRunLineage,
    LockLineageRef, LockRunRef, LockRelationRef,
    Run, RunIndexRows, RunLineage, RunLineageGenerations, Lineage, Generations, Generation, Relation, Children, EffectIds,
    RelationHead, RelationRow, Segments, Ref, ReencodedStream, SharedBlobs, Commit
};

/// The lookups a seed answers for the reader, by what they look up (counted in a build for tests, which read them to
/// tell which rows a read used).
enum class PostgresSeedLookup : std::uint8_t {
    Owner, RunOrdinal, RunOwner, RunLineage, RunRef, LineageOrdinal, LineageOwner, LineageRef, RelationRef, EffectRow,
    SynthesisRow, CapsuleRow, Generation, ChildRow, Children, SegmentColumns, Head, RunSegment, LineageSegment,
    RelationSegment, FirstSequence, Presence
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// What one pipeline of a seed sent (each statement's kind and text) and the lookups made of its rows after it.
struct PostgresSeedLog {
    std::vector<PostgresSeedStatement>               statements;
    std::vector<std::string_view>                    sql;
    std::map<PostgresSeedLookup, std::uint64_t>      lookups;
};
#endif

/// How a read is sent. Closed: BEGIN (read only, repeatable read), the read's statements and COMMIT in one pipeline,
/// and every lookup is answered from their rows; a lookup they do not hold is a miss (`PostgresReadMiss`), and the read
/// is sent again. Open: the same without COMMIT, and a lookup the rows do not hold is answered by its own statement in
/// that transaction, which the caller then ends.
enum class PostgresReadForm : std::uint8_t { Closed, Open };

/// What a closed read lacked, for the next read of the same request: segments (each read with the frame window that
/// ends at it, and with its stream's ref), refs by stream, runs and lineages by id; `open` when it lacked a lookup none
/// of these hold, so that the next read is sent in the open form.
struct PostgresReadWidening {
    std::optional<std::uint64_t>                                owner;  // the owner the segments and refs belong to
    std::set<record_v3::SegmentKey>                             segments;
    std::set<std::pair<record_v3::StreamKind, std::uint64_t>>   refs;
    std::set<memory_v3::StreamId>                               reencoded_streams;
    std::set<std::string>                                       run_ids;
    std::set<std::string>                                       lineage_ids;
    std::set<std::string>                                       shared_blobs;
    bool                                                        open = false;
};

/// Thrown by a lookup of a closed read that its rows do not hold (never by a write's seed).
class NEOGRAPH_PROGRAM_API PostgresReadMiss final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

/// Where a write takes the owner scope's lock. SharedXact: READ COMMITTED + shared owner advisory xact lock + Rule-6
/// per-stream row locks. ExclusiveXact: READ COMMITTED + exclusive owner advisory xact lock (when touching legacy v2
/// streams) + Rule-6 per-stream row locks. BeforeSnapshot: repeatable read + session lock dance before snapshot.
/// AfterSnapshot: repeatable read + transaction hold after first statement. None: no lock (tests).
enum class PostgresOwnerLock : std::uint8_t { SharedXact, ExclusiveXact, BeforeSnapshot, AfterSnapshot, None };

class NEOGRAPH_PROGRAM_API PostgresSeededLayout final : public memory_v3::V3LayoutSource {
public:
    /// `seeding` false reads nothing ahead: every read is a miss (for tests that compare both).
    PostgresSeededLayout(const PostgresLayoutSource& base, std::string owner_scope, bool seeding = true);
    ~PostgresSeededLayout() override;
    PostgresSeededLayout(const PostgresSeededLayout&)            = delete;
    PostgresSeededLayout& operator=(const PostgresSeededLayout&) = delete;

    /// Sends the write's first batch on `connection` (one pipeline when `use_pipeline`): the owner scope's lock as `lock`
    /// says, BEGIN at repeatable read, the profile table into `codec`, and the seed. The stage's transaction is the one
    /// this begins. On a failure the session hold is released (or the connection reset) before it throws.
    void read_first_batch(PGconn* connection, PostgresV3Codec& codec, const PostgresSeedRequest& request,
                          PostgresOwnerLock lock, bool use_pipeline,
                          std::span<const std::string> after_session_hold = {});

    /// Whether the older layout and the binary layout hold a stream, from the seed (a miss sends the statement).
    [[nodiscard]] StreamPresence presence(record_v3::StreamKind kind, std::string_view id) const;
    /// Validates every loaded stream presence in the read's snapshot without issuing extra queries.
    void validate_loaded_presences() const;

    /// The second batch, sent only when it has something to do: the identity rows of the entities the write creates
    /// that the first batch found absent (they are then held as entities with no streams), and the segments that the
    /// seeded segments name as peers, each with the segments its frame may hold (one statement).
    void read_second_batch(PGconn* connection, const PostgresV3Codec& codec, const PostgresSeedRequest& request,
                           bool use_pipeline);
    /// Hands `stage` every ordinal the seed holds, so that its planning sends no statement for them.
    void hand_ordinals_to(PostgresStage& stage) const;

    /// A read of the store (a seed in its read mode): sends the read's pipeline on `connection`, BEGIN read only at
    /// repeatable read, the profile table into `codec`, the request's statements and those `widen` asks for, and
    /// COMMIT when `form` is Closed (`PostgresReadForm`). A statement the server refuses rolls the transaction back (or
    /// ends the session) before it throws. `after_snapshot`: statements of a test, sent right after the one that takes
    /// the snapshot; `fail_pipeline_leave`: a test's fault, the pipeline does not leave pipeline mode once.
    void read_snapshot(PGconn* connection, PostgresV3Codec& codec, const PostgresReadRequest& request,
                       PostgresReadForm form, const PostgresReadWidening& widen, bool use_pipeline,
                       std::span<const std::string> after_snapshot = {}, bool* fail_pipeline_leave = nullptr);
    /// What the next read of the same request reads besides, after this closed read missed: what it lacked, each
    /// missed segment with its frame window and its stream's ref, and the peers of every segment it held, with theirs.
    [[nodiscard]] PostgresReadWidening widening(const PostgresV3Codec& codec) const;

    /// The write's transaction id, read in its first batch: after a lost COMMIT answer the server's status of it tells
    /// whether that transaction is still at work (never whether it committed: that is read from the stored heads).
    [[nodiscard]] const std::string& transaction_id() const noexcept;

    /// Returns whether the upfront lock plan covered `kind`/`id` at least as strongly as `lock`.
    [[nodiscard]] bool covers_lock(record_v3::StreamKind kind, std::string_view id,
                                   transition::TransitionReads::Lock lock) const noexcept;
    /// Snapshot of known ordinals (including rows inserted in `read_second_batch`) to cache after commit succeeds.
    [[nodiscard]] PostgresCommittedOrdinals committed_ordinals() const;
    [[nodiscard]] std::optional<std::uint64_t> owner_ordinal() const noexcept;

    [[nodiscard]] std::uint64_t misses() const noexcept;
    [[nodiscard]] std::string   last_miss() const;
    [[nodiscard]] std::uint64_t history_reads() const noexcept;

    // V3LayoutSource.
    [[nodiscard]] std::uint64_t                serial() const noexcept override;
    [[nodiscard]] bool                         has_external_writers() const noexcept override;
    [[nodiscard]] bool                         has_data_version() const noexcept override;
    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override;
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner, std::string_view lineage_id) const override;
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
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                      std::string_view head_id_digest) const override;
    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(std::uint64_t owner, std::uint64_t lineage,
                                                                         std::uint64_t generation_ordinal) const override;
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner, memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override;
    [[nodiscard]] bool has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override;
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

    struct Impl;

private:
#if defined(NEOGRAPH_PROGRAM_TESTING)
    friend struct PostgresSeededLayoutTestAccess;
#endif
    std::unique_ptr<Impl> impl_;
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Hands rows a test made to the parsers of a read's widened statements: the segments it fetched by key and a stream's
/// ref read by ordinal.
struct NEOGRAPH_PROGRAM_API PostgresSeededLayoutTestAccess {
    static void take_fetched_segments(PostgresSeededLayout& seed, PGconn* connection,
                                      std::span<const record_v3::SegmentKey> keys, PGresult* answer);
    static void take_ref(PostgresSeededLayout& seed, record_v3::StreamKind kind, std::uint64_t subject, PGresult* answer);
    /// Whether the seed records the statements of its pipelines (the lookups are always counted in a build for tests).
    static void record(PostgresSeededLayout& seed, bool recording);
    /// What the seed's last recorded pipeline sent and the lookups made of its rows since that pipeline.
    [[nodiscard]] static PostgresSeedLog log_of(const PostgresSeededLayout& seed);
};

/// The same read asking for everything a read can ask for about the runs it names (a test's reference).
[[nodiscard]] NEOGRAPH_PROGRAM_API PostgresReadRequest ask_for_everything(PostgresReadRequest request);
#endif

}  // namespace neograph::program::detail::postgres_v3

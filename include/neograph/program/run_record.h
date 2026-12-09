/**
 * @file program/run_record.h
 * @brief Canonical immutable snapshot of one owner-scoped Program run.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/program/fork.h>
#include <neograph/program/journal.h>
#include <neograph/program/pending.h>
#include <neograph/program/invocation.h>
#include <neograph/program/result.h>

#include <vector>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace neograph::program {

namespace detail {
class RunRecordAccess;
}  // namespace detail

struct ProgramPersistedInvocation {
    json        input = json::object();
    RunBudget   granted_budget;
    std::string trace_id;
    std::string parent_run_id;
    std::uint32_t child_depth = 0;

    NEOGRAPH_PROGRAM_API bool operator==(const ProgramPersistedInvocation&) const;
};

/**
 * The value with which a running attempt resumes its exact checkpoint: the
 * resume or reconciliation value for a define()-only Program, the pending
 * callCore's resume value for a main() Program. Recovery of the attempt resumes
 * the same checkpoint with the same value (#377).
 */
struct ProgramAttemptResume {
    std::string checkpoint_id;
    json        value;

    NEOGRAPH_PROGRAM_API bool operator==(const ProgramAttemptResume&) const;
};

enum class ProgramChildState : std::uint8_t {
    Publishing,
    Dispatched,
    Completed,
    Cancelled,
    Failed,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(ProgramChildState state) noexcept;
NEOGRAPH_PROGRAM_API ProgramChildState program_child_state_from_string(std::string_view value);

struct ProgramChildRecord {
    std::string                child_run_id;
    std::string                link_id;
    std::string                link_receipt;
    ProgramPersistedInvocation invocation;
    ProgramChildState          state = ProgramChildState::Publishing;
    /** Terminal outcome published with the parent join record, when available. */
    std::optional<ProgramResult> terminal_result;
    /// Nonzero only when the terminal result belongs to a replacement generation.
    std::uint64_t terminal_generation = 0;

    NEOGRAPH_PROGRAM_API bool operator==(const ProgramChildRecord&) const;
};

struct ProgramRunRecordData {
    std::string                           owner_scope;
    std::string                           run_id;
    std::string                           program_version_id;
    std::string                           bundle_id;
    std::string                           binding_fingerprint;
    RunInvocation                        invocation;
    /// Runtime-only topology metadata; request identity remains in invocation.
    std::uint32_t                         child_depth = 0;
    ProgramContinuation                   continuation;
    RunBudget                             remaining_budget;
    std::optional<CoreCheckpointIdentity> exact_checkpoint;
    std::optional<std::string>             exact_checkpoint_content_id;
    std::optional<ProgramPendingInput>     pending_input;
    std::optional<ProgramPendingEffect>    pending_effect;
    std::optional<ProgramResult>           terminal_result;
    std::optional<ForkCompatibilityReceipt> fork_receipt;
    std::string                           journal_head;
    std::optional<std::string>              fork_source_run_id;
    std::optional<std::string>              fork_source_program_version_id;
    std::optional<std::string>              fork_source_checkpoint_id;
    std::optional<std::string>              recorded_binding_set_fingerprint;
    std::uint64_t                         event_sequence  = 0;
    std::uint64_t                         effect_sequence = 0;
    std::int64_t                          created_at_ms    = 0;
    std::int64_t                          updated_at_ms    = 0;
    /// Stable agent identity across replacement generations; empty means run_id.
    std::string logical_run_id;
    /// Present only while a resumed attempt runs from exact_checkpoint.
    std::optional<ProgramAttemptResume> attempt_resume;
    /// What a paused plan-level Program recorded for the attempt that resumes
    /// it, by plan operation id (#384, #386): the result of each parallel
    /// branch that finished ("settled"), the question and checkpoint of each
    /// call that paused on a question other than the one the run pauses on
    /// ("paused"), and, for each operation the run was executing, how far it
    /// got ("entered": the next child of a sequence, the iteration of a loop,
    /// the attempt of a retry, the item of a map, the winner of a race, with
    /// the state that position had; the root's record also holds the plan's
    /// input). The paused record (Interrupted or AmbiguousEffect) carries
    /// them, and so does the Running record of every attempt that continues
    /// it: resume, reconcile, fork and graph migration, and the recovery of
    /// any of them. The attempt replays them: what finished is not run, or
    /// charged, again.
    std::optional<json> settled_branches;
};

/** Rule computing a snapshot's content-addressed identity. */
enum class IdentityRule : std::uint8_t {
    Text,
    Shallow,
};

/** Deep-owned, content-addressed run snapshot used for reconnect and CAS publication. */
class NEOGRAPH_PROGRAM_API ProgramRunRecord {
public:
    /// Version 5 adds attempt_resume, version 6 settled_branches, version 7
    /// continuation.fence for taken-over records under IdentityRule::Text (fence
    /// other than 1; versions 2 through 6 carry no fence and read as fence = 1),
    /// and version 8 shallow identity for any fence >= 1. Default creation keeps
    /// IdentityRule::Text across versions 3 through 7. No version writes the
    /// children of a run: they are relation rows (child_relation.h). A stored
    /// record of an earlier version that has `children` still parses, with the same id.
    static constexpr std::uint32_t MIN_STORAGE_SCHEMA_VERSION = 2;
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION     = 8;

    static ProgramRunRecord create(ProgramRunRecordData data,
                                   IdentityRule         rule = IdentityRule::Text);
    static ProgramRunRecord parse(std::string_view stored_bytes);

    const std::string& owner_scope() const noexcept;
    const std::string& run_id() const noexcept;
    const std::string&                      logical_run_id() const noexcept;
    const std::string& program_version_id() const noexcept;
    const std::string& bundle_id() const noexcept;
    const std::string& binding_fingerprint() const noexcept;
    const RunInvocation& invocation() const noexcept;
    std::uint32_t child_depth() const noexcept;
    ProgramContinuation continuation() const noexcept;
    RunBudget remaining_budget() const noexcept;
    std::optional<CoreCheckpointIdentity> exact_checkpoint() const;
    const std::optional<std::string>& exact_checkpoint_content_id() const noexcept;
    const std::optional<ProgramAttemptResume>& attempt_resume() const noexcept;
    std::optional<json> settled_branches() const;
    std::optional<ProgramPendingInput> pending_input() const;
    std::optional<ProgramPendingEffect> pending_effect() const;
    std::optional<ProgramResult> terminal_result() const;
    /**
     * The children of a record stored before the relation rows existed (storage schema 7 and earlier kept them in the
     * record). A record written by this version has none. A store reads them once, to materialize the relation rows of
     * the parent; nothing else may look at them.
     */
    const std::vector<ProgramChildRecord>& legacy_children_for_migration() const noexcept;
    /**
     * The child relations as `ProgramHandle::snapshot()` read them from the store, for a caller that wants to look at
     * them. Empty for every record that was not made by a snapshot. A runtime-only overlay: it is not part of the
     * canonical record, its identity or its bytes. Returned by value: `handle.snapshot().snapshot_children()` must
     * stay valid after the temporary record is gone.
     */
    std::vector<ProgramChildRecord> snapshot_children() const;
    /// A copy of this record that carries `children` as its snapshot overlay. `with_child_relations`
    /// (child_relation.h) fills it from the stored relation rows.
    ProgramRunRecord with_snapshot_children(std::vector<ProgramChildRecord> children) const;
    std::optional<ForkCompatibilityReceipt> fork_receipt() const;
    const std::string& journal_head() const noexcept;
    std::uint64_t event_sequence() const noexcept;
    std::uint64_t effect_sequence() const noexcept;
    std::int64_t created_at_ms() const noexcept;
    std::int64_t updated_at_ms() const noexcept;
    const std::string& id() const noexcept;

    std::optional<std::string> fork_source_run_id() const;
    std::optional<std::string> fork_source_program_version_id() const;
    std::optional<std::string> fork_source_checkpoint_id() const;
    std::optional<std::string> recorded_binding_set_fingerprint() const;
    std::string serialize_canonical() const;
    /**
     * Whether this object carries runtime-only state that its canonical bytes do not (a hydrated terminal result, a
     * snapshot overlay). A record without it is exactly what its bytes parse to.
     */
    bool has_runtime_overlay() const noexcept { return hydrated_terminal_.has_value() || snapshot_children_ != nullptr; }

private:
    struct Impl;
    explicit ProgramRunRecord(std::shared_ptr<const Impl> impl);
    static ProgramRunRecord seal_parsed(std::uint32_t                   storage_schema_version,
                                        ProgramRunRecordData            data,
                                        std::vector<ProgramChildRecord> legacy_children,
                                        std::optional<std::string_view> stored_id,
                                        std::string                     canonical_bytes);
    friend class detail::RunRecordAccess;
    /// Reads the stored run body of @p value.
    static ProgramRunRecord parse_json(const json& value);
    std::shared_ptr<const Impl> impl_;
    // Runtime-only typed custody overlay; canonical identity stays unchanged.
    std::optional<ProgramResult> hydrated_terminal_;
    ProgramRunRecord with_hydrated_terminal(ProgramResult result) const;
    // Runtime-only overlay of a snapshot; canonical identity stays unchanged.
    std::shared_ptr<const std::vector<ProgramChildRecord>> snapshot_children_;
    friend class detail::RunControl;
};

}  // namespace neograph::program

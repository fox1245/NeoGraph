#pragma once

// The shadow write of the in-memory transition store: what the store tells a check about a write, the error a v3 refusal
// becomes, and the test access to the layout the store keeps beside its own.
//
// A store built with InMemoryStoreShadowAccess::InternalOptions::write_binary_record_layout writes every transaction to two
// layouts in one commit: its typed maps, which are authoritative, and the v3 layout (memory_v3_layout.h). A store built
// without it writes its typed maps only: it plans, encodes and holds nothing of the v3 layout and takes no write gate, and
// a check, a plan hook or a layout access asked of it is refused (RecordLayoutNotWritten). A check installed on a store
// that writes the layout runs after every write the store handles, whatever its answer (Published, AlreadyPresent,
// Conflict, Stale, a refused relation write, or a throw), and compares what the two layouts read. The check is a runtime
// seam, like the store's fault seam: the store's code is the same with and without one.
//
// LOCKING. Every write path of a store that writes the layout takes a write gate before its mutex and holds it until the
// check has run, so no other write changes either layout while a check reads them. The check runs without the store's mutex: the store's public
// reads take it, and the v3 reads need no lock because no write can run (the gate). A v3 read does write: the codec's table
// of kept scopes and its counters, under the table's own lock (memory_v3_codec.h), never the layout. A check must not
// write to the store it checks, and must not throw: it also runs while a write's exception is being handled.

#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"

#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail {

/// Why the v3 layout could not take a transaction the typed layout was about to take.
enum class ShadowFailure : std::uint8_t {
    PlanRefused,    // the writer refused the transaction (memory_v3::WriteRefused); see refusal()
    EncodeRefused,  // the record codec refused a record of it (record_v3::RecordV3Error); see record_error()
    StageRejected,  // a staging call rejected its arguments (std::invalid_argument or std::logic_error)
    StageVerdict,   // the stage's check() refused it; see verdict()
    CommitDeclined, // the stage's commit() declined a stage that had passed check() with the layout unchanged
};

/// A transaction the typed layout was about to take but the v3 layout cannot. The typed layout is authoritative, and its
/// validator said Proceed: a disagreement is a defect to surface, never to skip. The store throws this before it changes
/// either layout, so both are as they were. It is a std::logic_error and not a std::runtime_error, so a caller that
/// handles an injected or an environmental failure does not mistake it for one.
class NEOGRAPH_PROGRAM_API ShadowDisagreement final : public std::logic_error {
public:
    ShadowDisagreement(ShadowFailure failure, const std::string& message) : std::logic_error(message), failure_(failure) {}

    [[nodiscard]] ShadowFailure failure() const noexcept { return failure_; }
    [[nodiscard]] const std::optional<memory_v3::RefusalReason>& refusal() const noexcept { return refusal_; }
    [[nodiscard]] const std::optional<record_v3::RecordV3ErrorCode>& record_error() const noexcept { return record_error_; }
    [[nodiscard]] const std::optional<memory_v3::VerdictKind>& verdict() const noexcept { return verdict_; }

    ShadowDisagreement& with_refusal(memory_v3::RefusalReason reason) {
        refusal_ = reason;
        return *this;
    }
    ShadowDisagreement& with_record_error(record_v3::RecordV3ErrorCode code) {
        record_error_ = code;
        return *this;
    }
    ShadowDisagreement& with_verdict(memory_v3::VerdictKind kind) {
        verdict_ = kind;
        return *this;
    }

private:
    ShadowFailure                                failure_;
    std::optional<memory_v3::RefusalReason>      refusal_;
    std::optional<record_v3::RecordV3ErrorCode>  record_error_;
    std::optional<memory_v3::VerdictKind>        verdict_;
};

/// A check, a plan hook or the v3 layout itself asked of a store that does not write the layout. A std::logic_error: the
/// caller asked a store for what it was not built to hold.
class NEOGRAPH_PROGRAM_API RecordLayoutNotWritten final : public std::logic_error {
public:
    explicit RecordLayoutNotWritten(const std::string& message) : std::logic_error(message) {}
};

/// What one write of the store did, as the subjects a check should read. Ids come from the typed values of the write.
struct ShadowWrite {
    enum class Kind : std::uint8_t { Publication, Takeover, RelationInsert, RelationUpdate };
    Kind        kind = Kind::Publication;
    std::string owner;
    /// Run ids the write names: the run, and every parent whose relation set it changed. Each is read as a run and as a
    /// relation parent.
    std::vector<std::string> runs;
    /// Lineage ids the write names, and the head ids of those lineages it wrote or replaced.
    std::vector<std::string>                         lineages;
    std::vector<std::pair<std::string, std::string>> lineage_heads;  // (lineage id, head id)
    /// Child run ids of the relation rows the write wrote.
    std::vector<std::string> children;
    std::vector<std::string> effect_ids;
    std::vector<std::pair<std::string, std::uint64_t>> generations;  // (lineage id, generation)
    std::vector<std::pair<std::string, std::string>>   capsules;     // (source run id, source lineage head id)
    /// The publication carries entries of a family whose history is a fold over the whole run stream: a check reads that
    /// family from the start for this write.
    /// What kind of publication it is, from its typed fields (a check that counts shapes reads these).
    bool has_run_lineage    = false;
    bool has_fork_source    = false;
    bool has_replay_source  = false;
    bool ends_the_run       = false;  // the publication's continuation state is final
    std::optional<std::string> expected_lease_id;  // the lease the publication names as held, if any
    std::optional<std::string> next_lease_id;      // the lease it names as held afterwards, if any
    bool carries_events    = false;
    bool carries_effects   = false;
    bool carries_commands  = false;
    bool carries_syntheses = false;
    bool carries_context   = false;
    bool carries_hooks     = false;

    /// How the write ended: its answer, or that it threw. Exactly one of the three is set.
    std::optional<ProgramTransitionPublishResult> publish_result;
    std::optional<ProgramChildRelationStatus>     relation_status;
    bool                                          threw = false;
};

/// The check: the store, the layout it keeps beside its own, and the write. It runs under the write gate (see above).
using ShadowObserver =
    std::function<void(const InMemoryProgramTransitionStore&, const memory_v3::MemoryV3Storage&, const ShadowWrite&)>;

/// Changes the write plan between planning and staging. A test seam for a mis-staged write.
using ShadowPlanHook = std::function<void(memory_v3::WritePlan&)>;
/// Adjusts the configuration copy a newly constructed store reads.
using ShadowConfigurationHook = std::function<void(record_v3::Configuration&)>;

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// The v3 layout work a store did since it was built, counted where the work is done. A store that does not write the
/// layout does none.
struct LayoutWorkCounts {
    std::uint64_t publication_plans = 0;  // publications planned for the layout
    std::uint64_t takeover_plans    = 0;  // takeovers planned for it
    std::uint64_t relation_plans    = 0;  // relation writes (insert or update) planned for it
    std::uint64_t staged_bytes      = 0;  // segment header and body bytes of those plans
    std::uint64_t gate_holds        = 0;  // writes that took the write gate
};

/// Counts of prior lineage entries copied by committed lineage updates in a store.
struct LineageCopyCounts {
    std::uint64_t copied_heads                       = 0;
    std::uint64_t copied_head_handles                = 0;
    std::uint64_t copied_generations                 = 0;
    std::uint64_t copied_generation_handles          = 0;
    std::uint64_t copied_initial_publications        = 0;
    std::uint64_t copied_initial_publication_handles = 0;
};

/// Read-only snapshot of one lineage held across subsequent writes in the store.
class NEOGRAPH_PROGRAM_API LineageSnapshot {
  public:
    LineageSnapshot() = default;
    [[nodiscard]] explicit operator bool() const noexcept { return static_cast<bool>(state_); }
    [[nodiscard]] std::optional<ProgramRunLineage>            head() const;
    [[nodiscard]] std::optional<ProgramRunLineage>            find_head(std::string_view head_id) const;
    [[nodiscard]] std::optional<ProgramRunGeneration>         generation(std::uint64_t ordinal) const;
    [[nodiscard]] std::optional<ProgramTransitionPublication> initial_publication(std::uint64_t ordinal) const;

  private:
    struct State;
    std::shared_ptr<const State> state_;
    friend struct InMemoryStoreShadowAccess;
};
#endif

/// The test access to the layout and the check of a store (a friend of InMemoryProgramTransitionStore). Each operation that
/// names the check, the plan hook or the layout refuses a store that does not write the layout (RecordLayoutNotWritten).
struct NEOGRAPH_PROGRAM_API InMemoryStoreShadowAccess {
    /// Internal construction options preserving format-2 and shadow-layout A/B controls for tests and benchmarks.
    struct InternalOptions {
        std::optional<bool>         write_binary_record_layout;
        std::optional<std::int64_t> write_format;
        std::size_t                 own_head_hint_capacity = 1024;
        std::optional<std::size_t>  kept_scopes_budget_bytes;
    };

    /// Constructs an in-memory store with internal format/shadow options (excluded from public C++ Options ABI).
    [[nodiscard]] static InMemoryProgramTransitionStore make_store(InternalOptions options);
    /// Constructs a shared in-memory store with internal format/shadow options.
    [[nodiscard]] static std::shared_ptr<InMemoryProgramTransitionStore> make_shared_store(InternalOptions options);

    /// Installs `observer` on `store`, replacing the one it has (an empty function removes it). Takes the write gate.
    static void install(InMemoryProgramTransitionStore& store, ShadowObserver observer);
    /// Installs `hook` on `store` (an empty function removes it). Takes the write gate.
    static void set_plan_hook(InMemoryProgramTransitionStore& store, ShadowPlanHook hook);
    /// The layout the store keeps beside its own. The caller must not run it while a write is in flight.
    static const memory_v3::MemoryV3Storage& storage(const InMemoryProgramTransitionStore& store);
    /// The same, writable: for a test that makes the layout disagree with the typed state. Same caution.
    static memory_v3::MemoryV3Storage& mutable_storage(InMemoryProgramTransitionStore& store);
    /// The options the store's v3 layout was built with.
    [[nodiscard]] static memory_v3::LayoutOptions layout_options(const InMemoryProgramTransitionStore& store);
    /// Whether `store` writes the v3 layout (decided when it was built).
    [[nodiscard]] static bool writes_layout(const InMemoryProgramTransitionStore& store) noexcept;
    /// Declared write format of `store` (2 or 3).
    [[nodiscard]] static std::int64_t write_format(const InMemoryProgramTransitionStore& store) noexcept;
    /// Drops all in-memory read caches (`kept_scopes` and `own_head_hint`) under the store mutex so subsequent reads
    /// decode cold from stored v3 segments.
    static void drop_caches(InMemoryProgramTransitionStore& store) noexcept;
    /// How many history chunks a run currently holds in the typed store (0 when unchunked or absent).
    [[nodiscard]] static std::size_t history_chunk_count(const InMemoryProgramTransitionStore& store,
                                                           std::string_view                    owner_scope,
                                                           std::string_view                    run_id);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// The v3 layout work `store` did since it was built (all zero for a store that does not write the layout).
    [[nodiscard]] static LayoutWorkCounts layout_work(const InMemoryProgramTransitionStore& store);
    /// Sets, for the stores built from now on without explicit shadow InternalOptions, whether they write the layout
    /// (the process default is not to). Declared by a test run that asks for the check (memory_store_shadow_env.cpp); it
    /// exists only in a build with the Program test access, and no product code calls it.
    static void write_layout_by_default(bool write);
    [[nodiscard]] static bool layout_written_by_default();
    /// Returns prior-entry copy counts accumulated by committed lineage updates in `store`.
    [[nodiscard]] static LineageCopyCounts lineage_copy_counts(const InMemoryProgramTransitionStore& store);
    /// Resets prior-entry copy counts accumulated in `store`.
    static void reset_lineage_copy_counts(InMemoryProgramTransitionStore& store);
    /// Returns how many head chunks `lineage_id` currently holds in the typed store (0 when unchunked or absent).
    [[nodiscard]] static std::size_t lineage_head_chunk_count(const InMemoryProgramTransitionStore& store,
                                                                std::string_view                    owner_scope,
                                                                std::string_view                    lineage_id);
    /// Captures a read-only snapshot of `lineage_id` that stays isolated from subsequent writes.
    [[nodiscard]] static LineageSnapshot lineage_snapshot(const InMemoryProgramTransitionStore& store,
                                                          std::string_view                    owner_scope,
                                                          std::string_view                    lineage_id);
#endif
    /// Installs a one-shot hook that adjusts the next constructed store's declared configuration copy.
    static void set_next_configuration_hook(ShadowConfigurationHook hook);
    static void clear_next_configuration_hook() noexcept;

    /// The check that every store constructed from now on starts with when it writes the layout, process wide. A store that
    /// does not write the layout takes none. Stores that exist keep their own.
    static void install_default(ShadowObserver observer);
    static void clear_default();
    [[nodiscard]] static bool default_installed();
};

}  // namespace neograph::program::detail

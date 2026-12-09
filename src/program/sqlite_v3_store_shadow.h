#pragma once

#include "memory_v3_codec.h"
#include "record_v3_schema.h"
#include "sqlite_statement_cache.h"
#include "transition_validator.h"

#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace neograph::program {
class SQLiteProgramTransitionStore;
}  // namespace neograph::program

namespace neograph::program::detail::sqlite_v3 {
class SqliteStage;
struct SqliteV3GcHooks;
}  // namespace neograph::program::detail::sqlite_v3

namespace neograph::program::detail {

class PublicationQueue;

/// Internal test-only seam granting access to SQLite open hooks and database state without adding
/// test members to public headers.
struct NEOGRAPH_PROGRAM_API SqliteStoreShadowAccess {
    enum class LockedRefKind : std::uint8_t {
        Lineage,
        Run,
        RelationParent,
        RelationRow,
    };

    struct LockedRefObservation {
        LockedRefKind                kind = LockedRefKind::Run;
        std::string                  owner_scope;
        std::string                  key;
        std::string                  secondary_key;
        std::optional<std::uint64_t> sequence;
        std::optional<std::uint64_t> fence;
        std::string                  head_id;
        bool                         in_transaction = false;

        friend bool operator==(const LockedRefObservation&, const LockedRefObservation&) = default;
    };

    struct CachedRunRecordObservation {
        std::string owner_scope;
        std::string run_id;
        std::string stored_bytes;
        std::string record_id;

        friend bool operator==(const CachedRunRecordObservation&, const CachedRunRecordObservation&) = default;
    };

    struct CodecProfileStateObservation {
        std::vector<record_v3::CodecProfile> profiles;
        std::optional<std::uint64_t>         write_profile_id;

        friend bool operator==(const CodecProfileStateObservation&, const CodecProfileStateObservation&) = default;
    };

    struct SegmentFetchStats {
        std::uint64_t segments       = 0;
        std::uint64_t frame_segments = 0;

        friend bool operator==(const SegmentFetchStats&, const SegmentFetchStats&) = default;
    };

    using OpenPragmaHook = std::function<void(sqlite3*)>;
    using LockOrderHook  = std::function<void(const LockedRefObservation&)>;
    using WriteDbHook    = std::function<void(sqlite3*)>;
    using WritePlanHook  = std::function<void(memory_v3::WritePlan&)>;
    using BarrierHook    = std::function<void()>;
    using OpenConfigHook = std::function<void(record_v3::Configuration&)>;
    using StageHook      = std::function<void(sqlite_v3::SqliteStage&)>;

    static void set_next_open_pragma_hook(std::string_view database_path, OpenPragmaHook hook);
    static void clear_open_hooks(std::string_view database_path) noexcept;
    static void register_writer_generation(sqlite3* db);
    static sqlite3* database_handle(const SQLiteProgramTransitionStore& store) noexcept;
    static sqlite3* reader_database_handle(const SQLiteProgramTransitionStore& store) noexcept;
    static std::unique_ptr<transition::TransitionReads> make_transition_reads(
        const SQLiteProgramTransitionStore& store,
        std::string_view                    owner_scope);

    static void arm_v3_fault(SQLiteProgramTransitionStore& store, ProgramTransitionFaultPoint point);
    static void clear_v3_faults(SQLiteProgramTransitionStore& store) noexcept;
    static bool has_armed_v3_fault(const SQLiteProgramTransitionStore& store) noexcept;

    /// `hook` runs on the calling thread while `store` holds its lock and the call's transaction: a call from it into
    /// `store` is refused with `SqliteV3ErrorReason::ReentrantStoreCall`; it may write through another store object.
    static void set_lock_order_observer(SQLiteProgramTransitionStore& store, LockOrderHook hook);
    static void clear_lock_order_observer(SQLiteProgramTransitionStore& store) noexcept;

    static void set_next_before_read_set_check_hook(SQLiteProgramTransitionStore& store, WriteDbHook hook);
    static void set_next_before_cas_hook(SQLiteProgramTransitionStore& store, WriteDbHook hook);
    static void set_next_write_plan_hook(SQLiteProgramTransitionStore& store, WritePlanHook hook);
    static void set_next_after_plan_barrier_hook(SQLiteProgramTransitionStore& store, BarrierHook hook);
    static void set_next_open_configuration_hook(std::string_view database_path, OpenConfigHook hook);
    static void set_next_stage_hook(SQLiteProgramTransitionStore& store, StageHook hook);
    static std::optional<bool> last_stage_committed(const SQLiteProgramTransitionStore& store);
    static void reconfigure_write_codec(SQLiteProgramTransitionStore&   store,
                                        const record_v3::Configuration& configuration,
                                        bool                            register_write_profile = true);
    static void force_next_cas_zero_rows(SQLiteProgramTransitionStore& store, bool force = true) noexcept;
    static void arm_next_kept_map_bad_alloc(SQLiteProgramTransitionStore& store) noexcept;
    static void set_data_version_unavailable(SQLiteProgramTransitionStore& store, bool unavailable = true) noexcept;

    /// Statements the store's one statement cache prepared since the last reset of its counter, and what it holds.
    static sqlite_v3::StatementCacheStats statement_cache_stats(const SQLiteProgramTransitionStore& store) noexcept;
    static void reset_statement_prepare_count(const SQLiteProgramTransitionStore& store) noexcept;
    /// Off: every statement of the store is prepared for its use and finalized with it, as with no cache.
    static void set_statement_cache_enabled(SQLiteProgramTransitionStore& store, bool enabled);

    static std::uint64_t statement_count(const SQLiteProgramTransitionStore& store) noexcept;
    /// Whether the store has a commit queue (its option given, at write format 3, in a build with threads).
    static bool has_publication_queue(const SQLiteProgramTransitionStore& store) noexcept;
    /// Whether CheckedTransitions may coalesce async publications for this store when no explicit commit queue is set.
    static bool supports_runtime_batching(const SQLiteProgramTransitionStore& store) noexcept;
    /// The store's commit queue; std::logic_error when it has none.
    static PublicationQueue& publication_queue(SQLiteProgramTransitionStore& store);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// How often a call of the store waited for its lock because another call held it, and for how long in all. This and
    /// the next three declarations exist in the testing build only: an ordinary build counts none of it.
    struct LockContention {
        std::uint64_t waits     = 0;
        std::uint64_t waited_ns = 0;
    };
    static LockContention store_lock_contention(const SQLiteProgramTransitionStore& store) noexcept;
    /// Called on a thread that found the store's lock held, just before it waits for it (empty: none). Set it while no
    /// call of the store runs.
    static void set_store_lock_wait_hook(SQLiteProgramTransitionStore& store, std::function<void()> hook);
    /// The preparations of publications made (the checks before any state is read and the vouched text): by the store,
    /// and by its commit queue on the callers' threads.
    static std::uint64_t publication_preparations(const SQLiteProgramTransitionStore& store) noexcept;
    /// One evaluation of a publication against the stored state at write format 3 (a single publication, a batch
    /// member, or the evaluation again after a compare-and-set that matched no row), and the reads of the run's stored
    /// histories it made: the checks that ran for it.
    struct PublicationEvaluation {
        std::string   owner_scope;
        std::string   run_id;
        std::uint64_t context_histories      = 0;
        std::uint64_t hook_heads             = 0;
        std::uint64_t latest_commands_read   = 0;
        std::uint64_t latest_commands_seeded = 0;
        bool operator==(const PublicationEvaluation&) const = default;
    };
    /// The evaluations since the store opened or since the last reset, in the order they were made.
    static std::vector<PublicationEvaluation> publication_evaluations(const SQLiteProgramTransitionStore& store);
    static void reset_publication_evaluations(const SQLiteProgramTransitionStore& store);
    /// The members of the store's batches that read their run's own-head hint, since the store opened: how many found
    /// one in the store's hints at their turn, how many found one where the batch's earlier members, made one by one,
    /// would have left it, and how many found the first but not the second.
    struct BatchHintCounts {
        std::uint64_t members                   = 0;
        std::uint64_t with_a_stored_hint        = 0;
        std::uint64_t with_a_hint_one_by_one    = 0;
        std::uint64_t stored_hint_not_one_by_one = 0;
    };
    static BatchHintCounts batch_hint_counts(const SQLiteProgramTransitionStore& store) noexcept;
#endif
    static void reset_statement_count(const SQLiteProgramTransitionStore& store) noexcept;
    static memory_v3::ScopeStats scope_stats(const SQLiteProgramTransitionStore& store) noexcept;
    static std::vector<memory_v3::KeptStream> kept_streams(const SQLiteProgramTransitionStore& store);
    static SegmentFetchStats segment_fetch_stats(const SQLiteProgramTransitionStore& store) noexcept;
    static void reset_segment_fetch_stats(const SQLiteProgramTransitionStore& store) noexcept;
    static std::vector<CachedRunRecordObservation> cached_run_records(const SQLiteProgramTransitionStore& store);
    /// Run record cache entries the store's writes copied to leave the cache as it was when they do not commit (the
    /// entries their write scopes held), since the store opened.
    static std::uint64_t run_record_cache_entries_copied_by_writes(const SQLiteProgramTransitionStore& store) noexcept;
    static CodecProfileStateObservation codec_profile_state(const SQLiteProgramTransitionStore& store);

    static ProgramTransitionGcResult collect_garbage_with_hooks(
        SQLiteProgramTransitionStore&     store,
        std::string_view                  owner_scope,
        const ProgramTransitionGcOptions& options,
        const sqlite_v3::SqliteV3GcHooks& hooks);

    static std::string sha256_bytes(std::string_view value);
};

}  // namespace neograph::program::detail

/**
 * @file program/checked_transitions.h
 * @brief The one path by which the Program runtime and the harness journal publish to a transition store.
 *
 * A store's publishing operations answer with a ProgramTransitionPublishResult, and an answer of Unknown must reach the
 * same recovery as a store that throws ProgramTransitionOutcomeUnknown. The handles here own the store privately,
 * forward each publishing operation, and throw Unknown at the call itself, inside whatever handler encloses it. They
 * expose no other way to publish:
 *
 * - CheckedTransitions gives the reads of the store through a pointer to const, so a call of a publishing operation
 *   (they are not const) through the handle does not compile. The publishing operations are its own members.
 * - CheckedBlockingTransitions wraps a BlockingProgramTransitionStore, whose operations are all const, so it
 *   forwards the reads that its user needs by name and the publishing operations through the same rule.
 *
 * The relation writers (insert_child_relation, update_child_relation) report a refusal in their return value and have
 * no outcome that is unknown by value, so the handle forwards them unchanged.
 */
#pragma once

#include <neograph/program/diagnostic.h>
#include <neograph/program/transition_store.h>

#include "../core/canonical_json.h"

#include <asio/awaitable.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph::program {

/// A publication whose commit outcome is unknown, reported the way a store reports it.
[[noreturn]] inline void throw_publish_result_unknown() {
    throw ProgramTransitionOutcomeUnknown("Program transition publication outcome is unknown");
}

/**
 * The result of a store's publishing call, unchanged, except that Unknown is thrown as ProgramTransitionOutcomeUnknown.
 * Applied at the call, inside whatever handler encloses it, a returned Unknown reaches the same recovery as a store
 * that throws the outcome.
 */
inline ProgramTransitionPublishResult throw_if_unknown(ProgramTransitionPublishResult result) {
    switch (result) {
        case ProgramTransitionPublishResult::Published:
        case ProgramTransitionPublishResult::AlreadyPresent:
        case ProgramTransitionPublishResult::Conflict:
        case ProgramTransitionPublishResult::Stale:
        case ProgramTransitionPublishResult::Collected:
        case ProgramTransitionPublishResult::RetryableConflict:
            return result;
        case ProgramTransitionPublishResult::Unknown:
            break;
    }
    // Unknown, and a value the enum does not name: the store did not say that the publication committed or not.
    throw_publish_result_unknown();
}

/// The code a transition refused for exceeding a stored document's limits carries to the caller. The witness names the
/// limit (depth or bytes); nothing matches the message text.
inline constexpr std::string_view TRANSITION_TOO_LARGE_CODE = "P_TRANSITION_TOO_LARGE";

/// Turns the typed limit a store raised while building a publication's text into the runtime diagnostic a caller reads.
/// A publication over a limit is a deterministic property of the write, so the diagnostic is a ConfigurationFailure
/// (never retried): a later publication that cannot be built ends the run with this code instead of a conflict loop.
inline ProgramDiagnosticError transition_too_large_error(neograph::detail::JsonLimit limit) {
    const bool depth = limit == neograph::detail::JsonLimit::Depth;
    Diagnostic diagnostic;
    diagnostic.phase    = CompilePhase::Seal;
    diagnostic.code     = std::string(TRANSITION_TOO_LARGE_CODE);
    diagnostic.severity = DiagnosticSeverity::Error;
    diagnostic.primary  = {"runtime", "", std::nullopt};
    diagnostic.message  = depth ? "Program transition exceeds the maximum nesting depth"
                                : "Program transition exceeds the maximum size";
    diagnostic.witness  = json{{"limit", depth ? "depth" : "bytes"}};
    return ProgramDiagnosticError(std::move(diagnostic));
}
[[noreturn]] inline void throw_transition_too_large(neograph::detail::JsonLimit limit) {
    throw transition_too_large_error(limit);
}
/// Whether `error` is the diagnostic of a transition refused for a stored document's limits.
inline bool is_transition_too_large(const ProgramDiagnosticError& error) noexcept {
    return error.diagnostic().code == TRANSITION_TOO_LARGE_CODE;
}

}  // namespace neograph::program

namespace neograph::program::detail {

class RuntimePublicationCoalescer;
struct PreparedPublicationCall;

using RuntimeBatchEligibilityFn = bool (*)(const ProgramTransitionStore&) noexcept;
using PostgresBatchDispatchFn   = std::optional<std::vector<ProgramPublicationMemberResult>> (*)(
    SyncProgramTransitionStore&, std::vector<ProgramPublicationCall>&);
using PostgresPreparedBatchDispatchFn = std::optional<std::vector<ProgramPublicationMemberResult>> (*)(
    SyncProgramTransitionStore&, std::vector<PreparedPublicationCall>&);
using PostgresPreparedSingleDispatchFn = std::optional<ProgramPublicationMemberResult> (*)(
    SyncProgramTransitionStore&, PreparedPublicationCall&);

NEOGRAPH_PROGRAM_API void register_sqlite_runtime_batch_check(RuntimeBatchEligibilityFn fn) noexcept;
NEOGRAPH_PROGRAM_API void register_postgres_runtime_batch_check(RuntimeBatchEligibilityFn fn) noexcept;
NEOGRAPH_PROGRAM_API void register_postgres_batch_dispatch(PostgresBatchDispatchFn fn) noexcept;
NEOGRAPH_PROGRAM_API void register_postgres_prepared_batch_dispatch(PostgresPreparedBatchDispatchFn fn) noexcept;
NEOGRAPH_PROGRAM_API void register_postgres_prepared_single_dispatch(PostgresPreparedSingleDispatchFn fn) noexcept;
NEOGRAPH_PROGRAM_API std::optional<std::vector<ProgramPublicationMemberResult>>
try_dispatch_postgres_batch(SyncProgramTransitionStore& store, std::vector<ProgramPublicationCall>& calls);
NEOGRAPH_PROGRAM_API std::optional<std::vector<ProgramPublicationMemberResult>>
try_dispatch_postgres_prepared_batch(SyncProgramTransitionStore&            store,
                                     std::vector<PreparedPublicationCall>& calls);
NEOGRAPH_PROGRAM_API std::optional<ProgramPublicationMemberResult>
try_dispatch_postgres_prepared_single(SyncProgramTransitionStore& store, PreparedPublicationCall& call);

[[nodiscard]] NEOGRAPH_PROGRAM_API std::shared_ptr<RuntimePublicationCoalescer>
make_runtime_publication_coalescer(const std::shared_ptr<ProgramTransitionStore>& store);
NEOGRAPH_PROGRAM_API void coalescer_add_active_writer(
    const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept;
NEOGRAPH_PROGRAM_API void coalescer_remove_active_writer(
    const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept;
NEOGRAPH_PROGRAM_API bool coalescer_pause_active_writer(
    const std::shared_ptr<RuntimePublicationCoalescer>& coalescer) noexcept;
[[nodiscard]] NEOGRAPH_PROGRAM_API asio::awaitable<ProgramTransitionPublishResult>
coalesced_compare_publish(const std::shared_ptr<RuntimePublicationCoalescer>& coalescer,
                          std::shared_ptr<ProgramTransitionStore>            store,
                          ProgramPublicationCall                             call);

/// Move-only RAII scope registering one active runtime writer with a coalescer.
class CoalescerWriterGuard {
public:
    CoalescerWriterGuard() noexcept = default;
    explicit CoalescerWriterGuard(std::shared_ptr<RuntimePublicationCoalescer> coalescer) noexcept
        : coalescer_(std::move(coalescer)) {
        if (coalescer_) coalescer_add_active_writer(coalescer_);
    }
    CoalescerWriterGuard(const CoalescerWriterGuard&)            = delete;
    CoalescerWriterGuard& operator=(const CoalescerWriterGuard&) = delete;
    CoalescerWriterGuard(CoalescerWriterGuard&& other) noexcept : coalescer_(std::move(other.coalescer_)) {}
    CoalescerWriterGuard& operator=(CoalescerWriterGuard&& other) noexcept {
        if (this != &other) {
            release();
            coalescer_ = std::move(other.coalescer_);
        }
        return *this;
    }
    ~CoalescerWriterGuard() { release(); }

    explicit operator bool() const noexcept { return static_cast<bool>(coalescer_); }

    void release() noexcept {
        if (coalescer_) {
            auto c = std::move(coalescer_);
            coalescer_remove_active_writer(c);
        }
    }

private:
    std::shared_ptr<RuntimePublicationCoalescer> coalescer_;
};

/// Move-only RAII scope temporarily parking a parent's active-writer slot while blocked on children.
class CoalescerPauseGuard {
public:
    CoalescerPauseGuard() noexcept = default;
    explicit CoalescerPauseGuard(std::shared_ptr<RuntimePublicationCoalescer> coalescer) noexcept {
        if (coalescer && coalescer_pause_active_writer(coalescer)) {
            coalescer_ = std::move(coalescer);
            paused_    = true;
        }
    }
    CoalescerPauseGuard(const CoalescerPauseGuard&)            = delete;
    CoalescerPauseGuard& operator=(const CoalescerPauseGuard&) = delete;
    CoalescerPauseGuard(CoalescerPauseGuard&& other) noexcept
        : coalescer_(std::move(other.coalescer_)), paused_(std::exchange(other.paused_, false)) {}
    CoalescerPauseGuard& operator=(CoalescerPauseGuard&& other) noexcept {
        if (this != &other) {
            release();
            coalescer_ = std::move(other.coalescer_);
            paused_    = std::exchange(other.paused_, false);
        }
        return *this;
    }
    ~CoalescerPauseGuard() { release(); }

    void release() noexcept {
        if (paused_ && coalescer_) {
            paused_ = false;
            auto c  = std::move(coalescer_);
            coalescer_add_active_writer(c);
        }
    }

private:
    std::shared_ptr<RuntimePublicationCoalescer> coalescer_;
    bool                                         paused_ = false;
};

class CheckedTransitions {
public:
    CheckedTransitions() = default;
    /// Takes the store the host configured, from anything that converts to std::shared_ptr<ProgramTransitionStore> as
    /// a parameter of that type would take it (a pointer to a derived store class, or a test handle).
    template <typename Source>
        requires(!std::is_same_v<std::remove_cvref_t<Source>, CheckedTransitions> &&
                 std::is_convertible_v<Source, std::shared_ptr<ProgramTransitionStore>>)
    CheckedTransitions(Source&& source)
        : store_(adopt(std::forward<Source>(source))),
          coalescer_(make_runtime_publication_coalescer(store_)) {}

    /// The reads of the store. The store is const here: its publishing operations cannot be called through these.
    const ProgramTransitionStore& operator*() const noexcept { return *store_; }
    const ProgramTransitionStore* operator->() const noexcept { return store_.get(); }
    const ProgramTransitionStore* get() const noexcept { return store_.get(); }
    explicit operator bool() const noexcept { return static_cast<bool>(store_); }

    [[nodiscard]] CoalescerWriterGuard acquire_writer_slot() const noexcept {
        return CoalescerWriterGuard(coalescer_);
    }
    [[nodiscard]] CoalescerPauseGuard pause_writer_slot() const noexcept {
        return CoalescerPauseGuard(coalescer_);
    }

    [[nodiscard]] asio::awaitable<ProgramTransitionPublishResult> publish(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication) const {
        try {
            if (coalescer_ && !InlineStoreCalls::active()) {
                ProgramPublicationCall call{std::string(owner_scope),   std::string(expected_journal_head),
                                            expected_fence,             std::move(publication),
                                            std::nullopt,               std::nullopt};
                co_return throw_if_unknown(co_await coalesced_compare_publish(coalescer_, store_, std::move(call)));
            }
            co_return throw_if_unknown(co_await store_->compare_publish(
                owner_scope, expected_journal_head, expected_fence, std::move(publication)));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    [[nodiscard]] asio::awaitable<ProgramTransitionPublishResult> publish_execution(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) const {
        try {
            if (coalescer_ && !InlineStoreCalls::active()) {
                ProgramPublicationCall call{std::string(owner_scope),   std::string(expected_journal_head),
                                            expected_fence,             std::move(publication),
                                            std::move(expected_lease),  std::move(next_lease)};
                co_return throw_if_unknown(co_await coalesced_compare_publish(coalescer_, store_, std::move(call)));
            }
            co_return throw_if_unknown(co_await store_->compare_publish_execution(
                owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease),
                std::move(next_lease)));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    [[nodiscard]] asio::awaitable<ProgramTransitionPublishResult> publish_graph_safe_point(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication,
        const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule&         capsule,
        const ProgramExecutionLease&         execution_lease) const {
        try {
            co_return throw_if_unknown(co_await store_->compare_publish_graph_safe_point(
                owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule,
                execution_lease));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    [[nodiscard]] asio::awaitable<ProgramTransitionPublishResult> publish_takeover(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence) const {
        co_return throw_if_unknown(co_await store_->compare_publish_takeover(
            owner_scope, run_id, expected_journal_head, expected_fence));
    }
    [[nodiscard]] asio::awaitable<ProgramTransitionPublishResult> publish_takeover_execution(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramExecutionLease expected_lease) const {
        co_return throw_if_unknown(co_await store_->compare_publish_takeover_execution(
            owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease)));
    }

    /// Forwarded unchanged, as the store's own awaitable: the outcome reports a refusal by value and has no unknown
    /// state to turn into an exception.
    [[nodiscard]] asio::awaitable<ProgramChildRelationOutcome> insert_child_relation(
        std::string_view   owner_scope,
        std::string_view   parent_run_id,
        std::uint64_t      expected_parent_fence,
        ProgramChildRecord child) const {
        return store_->insert_child_relation(owner_scope, parent_run_id, expected_parent_fence, std::move(child));
    }
    [[nodiscard]] asio::awaitable<ProgramChildRelationOutcome> update_child_relation(
        std::string_view             owner_scope,
        std::string_view             parent_run_id,
        std::uint64_t                expected_parent_fence,
        std::optional<std::uint64_t> expected_row_version,
        ProgramChildRecord           next) const {
        return store_->update_child_relation(
            owner_scope, parent_run_id, expected_parent_fence, expected_row_version, std::move(next));
    }

private:
    static std::shared_ptr<ProgramTransitionStore> adopt(std::shared_ptr<ProgramTransitionStore> store) noexcept {
        return store;
    }
    std::shared_ptr<ProgramTransitionStore>     store_;
    std::shared_ptr<RuntimePublicationCoalescer> coalescer_;
};

class CheckedBlockingTransitions {
public:
    explicit CheckedBlockingTransitions(std::shared_ptr<ProgramTransitionStore> store)
        : store_(std::move(store)) {}

    std::optional<ProgramRunRecord> load(std::string_view owner_scope, std::string_view run_id) const {
        return store_.load(owner_scope, run_id);
    }
    std::optional<ProgramJournalRecord> latest(std::string_view owner_scope, std::string_view run_id) const {
        return store_.latest(owner_scope, run_id);
    }
    std::optional<ProgramRunLineage> load_run_lineage(std::string_view owner_scope, std::string_view run_id) const {
        return store_.load_run_lineage(owner_scope, run_id);
    }
    std::optional<ProgramRunGeneration> load_generation(std::string_view owner_scope,
                                                        std::string_view lineage_id,
                                                        std::uint64_t    generation) const {
        return store_.load_generation(owner_scope, lineage_id, generation);
    }

    ProgramTransitionPublishResult publish(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication) const {
        try {
            return throw_if_unknown(store_.compare_publish(
                owner_scope, expected_journal_head, expected_fence, std::move(publication)));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    ProgramTransitionPublishResult publish_execution(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication,
        std::optional<ProgramExecutionLease> expected_lease,
        std::optional<ProgramExecutionLease> next_lease) const {
        try {
            return throw_if_unknown(store_.compare_publish_execution(
                owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease),
                std::move(next_lease)));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    ProgramTransitionPublishResult publish_graph_safe_point(
        std::string_view owner_scope,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramTransitionPublication publication,
        const ProgramGraphSafePointEvidence& evidence,
        const GraphMigrationCapsule&         capsule,
        const ProgramExecutionLease&         execution_lease) const {
        try {
            return throw_if_unknown(store_.compare_publish_graph_safe_point(
                owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule,
                execution_lease));
        } catch (const neograph::detail::JsonLimitExceeded& limit) {
            throw_transition_too_large(limit.limit());
        }
    }
    ProgramTransitionPublishResult publish_takeover(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence) const {
        return throw_if_unknown(store_.compare_publish_takeover(
            owner_scope, run_id, expected_journal_head, expected_fence));
    }
    ProgramTransitionPublishResult publish_takeover_execution(
        std::string_view owner_scope,
        std::string_view run_id,
        std::string_view expected_journal_head,
        std::uint64_t    expected_fence,
        ProgramExecutionLease expected_lease) const {
        return throw_if_unknown(store_.compare_publish_takeover_execution(
            owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease)));
    }

private:
    BlockingProgramTransitionStore store_;
};

}  // namespace neograph::program::detail

// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product-style code holds a RunControl and publishes through the transition store the control holds. NEOGRAPH_CASE
// picks the publishing operation. With NEOGRAPH_DIRECT_CALL the source calls the operation on the store itself,
// which must not compile; without it, the source makes the same call through the checked publisher, which must.
// The two builds differ in that one call.
#include "run_control.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>

namespace neograph_negative_compile {

using neograph::program::GraphMigrationCapsule;
using neograph::program::ProgramExecutionLease;
using neograph::program::ProgramGraphSafePointEvidence;
using neograph::program::ProgramTransitionPublication;
using neograph::program::ProgramTransitionPublishResult;
using neograph::program::detail::RunControl;

#if NEOGRAPH_CASE == 1
asio::awaitable<ProgramTransitionPublishResult> publish_case(RunControl& control,
                                                             std::string_view owner_scope,
                                                             std::string_view expected_journal_head,
                                                             std::uint64_t expected_fence,
                                                             ProgramTransitionPublication publication) {
#ifdef NEOGRAPH_DIRECT_CALL
    co_return co_await control.transitions->compare_publish(
        owner_scope, expected_journal_head, expected_fence, std::move(publication));
#else
    co_return co_await control.transitions.publish(
        owner_scope, expected_journal_head, expected_fence, std::move(publication));
#endif
}
#elif NEOGRAPH_CASE == 2
asio::awaitable<ProgramTransitionPublishResult> publish_case(RunControl& control,
                                                             std::string_view owner_scope,
                                                             std::string_view expected_journal_head,
                                                             std::uint64_t expected_fence,
                                                             ProgramTransitionPublication publication,
                                                             std::optional<ProgramExecutionLease> expected_lease,
                                                             std::optional<ProgramExecutionLease> next_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    co_return co_await control.transitions->compare_publish_execution(
        owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease),
        std::move(next_lease));
#else
    co_return co_await control.transitions.publish_execution(
        owner_scope, expected_journal_head, expected_fence, std::move(publication), std::move(expected_lease),
        std::move(next_lease));
#endif
}
#elif NEOGRAPH_CASE == 3
asio::awaitable<ProgramTransitionPublishResult> publish_case(RunControl& control,
                                                             std::string_view owner_scope,
                                                             std::string_view expected_journal_head,
                                                             std::uint64_t expected_fence,
                                                             ProgramTransitionPublication publication,
                                                             const ProgramGraphSafePointEvidence& evidence,
                                                             const GraphMigrationCapsule& capsule,
                                                             const ProgramExecutionLease& execution_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    co_return co_await control.transitions->compare_publish_graph_safe_point(
        owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule,
        execution_lease);
#else
    co_return co_await control.transitions.publish_graph_safe_point(
        owner_scope, expected_journal_head, expected_fence, std::move(publication), evidence, capsule,
        execution_lease);
#endif
}
#elif NEOGRAPH_CASE == 4
asio::awaitable<ProgramTransitionPublishResult> publish_case(RunControl& control,
                                                             std::string_view owner_scope,
                                                             std::string_view run_id,
                                                             std::string_view expected_journal_head,
                                                             std::uint64_t expected_fence) {
#ifdef NEOGRAPH_DIRECT_CALL
    co_return co_await control.transitions->compare_publish_takeover(
        owner_scope, run_id, expected_journal_head, expected_fence);
#else
    co_return co_await control.transitions.publish_takeover(
        owner_scope, run_id, expected_journal_head, expected_fence);
#endif
}
#elif NEOGRAPH_CASE == 5
asio::awaitable<ProgramTransitionPublishResult> publish_case(RunControl& control,
                                                             std::string_view owner_scope,
                                                             std::string_view run_id,
                                                             std::string_view expected_journal_head,
                                                             std::uint64_t expected_fence,
                                                             ProgramExecutionLease expected_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    co_return co_await control.transitions->compare_publish_takeover_execution(
        owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
#else
    co_return co_await control.transitions.publish_takeover_execution(
        owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
#endif
}
#else
#error "NEOGRAPH_CASE must be 1 to 5"
#endif

}  // namespace neograph_negative_compile

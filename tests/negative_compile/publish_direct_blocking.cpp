// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product-style code holds the blocking checked handle that the harness journal holds. NEOGRAPH_CASE picks the
// publishing operation. With NEOGRAPH_DIRECT_CALL the source calls the operation under the store's own name on the
// handle, which must not compile; without it, the source makes the same call through the checked publisher, which
// must. The two builds differ in that one call.
#include "checked_transitions.h"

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
using neograph::program::detail::CheckedBlockingTransitions;

#if NEOGRAPH_CASE == 1
ProgramTransitionPublishResult publish_case(const CheckedBlockingTransitions& transitions,
                                            std::string_view owner_scope,
                                            std::string_view expected_journal_head,
                                            std::uint64_t expected_fence,
                                            ProgramTransitionPublication publication) {
#ifdef NEOGRAPH_DIRECT_CALL
    return transitions.compare_publish(owner_scope, expected_journal_head, expected_fence, std::move(publication));
#else
    return transitions.publish(owner_scope, expected_journal_head, expected_fence, std::move(publication));
#endif
}
#elif NEOGRAPH_CASE == 2
ProgramTransitionPublishResult publish_case(const CheckedBlockingTransitions& transitions,
                                            std::string_view owner_scope,
                                            std::string_view expected_journal_head,
                                            std::uint64_t expected_fence,
                                            ProgramTransitionPublication publication,
                                            std::optional<ProgramExecutionLease> expected_lease,
                                            std::optional<ProgramExecutionLease> next_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    return transitions.compare_publish_execution(owner_scope, expected_journal_head, expected_fence,
                                                 std::move(publication), std::move(expected_lease),
                                                 std::move(next_lease));
#else
    return transitions.publish_execution(owner_scope, expected_journal_head, expected_fence, std::move(publication),
                                         std::move(expected_lease), std::move(next_lease));
#endif
}
#elif NEOGRAPH_CASE == 3
ProgramTransitionPublishResult publish_case(const CheckedBlockingTransitions& transitions,
                                            std::string_view owner_scope,
                                            std::string_view expected_journal_head,
                                            std::uint64_t expected_fence,
                                            ProgramTransitionPublication publication,
                                            const ProgramGraphSafePointEvidence& evidence,
                                            const GraphMigrationCapsule& capsule,
                                            const ProgramExecutionLease& execution_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    return transitions.compare_publish_graph_safe_point(owner_scope, expected_journal_head, expected_fence,
                                                        std::move(publication), evidence, capsule, execution_lease);
#else
    return transitions.publish_graph_safe_point(owner_scope, expected_journal_head, expected_fence,
                                                std::move(publication), evidence, capsule, execution_lease);
#endif
}
#elif NEOGRAPH_CASE == 4
ProgramTransitionPublishResult publish_case(const CheckedBlockingTransitions& transitions,
                                            std::string_view owner_scope,
                                            std::string_view run_id,
                                            std::string_view expected_journal_head,
                                            std::uint64_t expected_fence) {
#ifdef NEOGRAPH_DIRECT_CALL
    return transitions.compare_publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence);
#else
    return transitions.publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence);
#endif
}
#elif NEOGRAPH_CASE == 5
ProgramTransitionPublishResult publish_case(const CheckedBlockingTransitions& transitions,
                                            std::string_view owner_scope,
                                            std::string_view run_id,
                                            std::string_view expected_journal_head,
                                            std::uint64_t expected_fence,
                                            ProgramExecutionLease expected_lease) {
#ifdef NEOGRAPH_DIRECT_CALL
    return transitions.compare_publish_takeover_execution(owner_scope, run_id, expected_journal_head, expected_fence,
                                                          std::move(expected_lease));
#else
    return transitions.publish_takeover_execution(owner_scope, run_id, expected_journal_head, expected_fence,
                                                  std::move(expected_lease));
#endif
}
#else
#error "NEOGRAPH_CASE must be 1 to 5"
#endif

}  // namespace neograph_negative_compile

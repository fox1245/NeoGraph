// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Direct v3 read, replay, and plan free functions accept only a `V3ScopedLayout` obtained from a live
// `V3LayoutReadScope`, rejecting bare `V3LayoutSource` references and temporary read scopes at compile time.
#include "memory_v3_codec.h"

namespace neograph_negative_compile {

using neograph::program::detail::memory_v3::PublicationWrite;
using neograph::program::detail::memory_v3::V3CodecEnv;
using neograph::program::detail::memory_v3::V3LayoutReadScope;
using neograph::program::detail::memory_v3::V3LayoutSource;
using neograph::program::detail::memory_v3::V3OrdinalStage;

#ifdef NEOGRAPH_NEGATIVE
#if NEOGRAPH_CASE == 1
auto unscoped_read_segment(const V3LayoutSource& source, const V3CodecEnv& env) {
    return neograph::program::detail::memory_v3::read_v3_run_segment(source, env, 1, 1);
}
#elif NEOGRAPH_CASE == 2
auto unscoped_replay_stream(const V3LayoutSource& source, const V3CodecEnv& env) {
    return neograph::program::detail::memory_v3::replay_v3_run_stream(source, env, 1);
}
#elif NEOGRAPH_CASE == 3
auto unscoped_plan_publication(V3OrdinalStage& stage, const V3LayoutSource& source, const V3CodecEnv& env,
                               const PublicationWrite& write) {
    return neograph::program::detail::memory_v3::plan_v3_publication(stage, source, env, write);
}
#elif NEOGRAPH_CASE == 4
auto temporary_scope_layout(const V3LayoutSource& source) {
    return V3LayoutReadScope(source).layout();
}
#else
#error "NEOGRAPH_CASE must be 1, 2, 3 or 4"
#endif
#else
#if NEOGRAPH_CASE == 1
auto scoped_read_segment(const V3LayoutSource& source, const V3CodecEnv& env) {
    V3LayoutReadScope scope(source);
    return neograph::program::detail::memory_v3::read_v3_run_segment(scope.layout(), env, 1, 1);
}
#elif NEOGRAPH_CASE == 2
auto scoped_replay_stream(const V3LayoutSource& source, const V3CodecEnv& env) {
    V3LayoutReadScope scope(source);
    return neograph::program::detail::memory_v3::replay_v3_run_stream(scope.layout(), env, 1);
}
#elif NEOGRAPH_CASE == 3
auto scoped_plan_publication(V3OrdinalStage& stage, const V3LayoutSource& source, const V3CodecEnv& env,
                             const PublicationWrite& write) {
    V3LayoutReadScope scope(source);
    return neograph::program::detail::memory_v3::plan_v3_publication(stage, scope.layout(), env, write);
}
#elif NEOGRAPH_CASE == 4
const V3LayoutSource* named_scope_layout(const V3LayoutSource& source) {
    V3LayoutReadScope scope(source);
    return &scope.layout().source();
}
#else
#error "NEOGRAPH_CASE must be 1, 2, 3 or 4"
#endif
#endif

}  // namespace neograph_negative_compile

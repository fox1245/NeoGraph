// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// A checked run of visible entries is made by the code that checks them, so a scope built from runs never needs its
// entries checked again. NEOGRAPH_CASE picks the way of making one from entries nobody checked. With NEOGRAPH_NEGATIVE
// the source does it, which must not compile; without it, the source makes the run by checking the entries, which must.
// The two builds differ in that one line.
#include "record_v3_tuple.h"

#include <memory>
#include <vector>

namespace neograph_negative_compile {

using namespace neograph::program::detail::record_v3;

#ifdef NEOGRAPH_NEGATIVE
#if NEOGRAPH_CASE == 1
// The constructor is not public.
CheckedRunPtr forged_by_constructor(std::vector<VisibleEntry> entries) {
    return std::make_shared<const CheckedRun>(std::move(entries), 0);
}
#elif NEOGRAPH_CASE == 2
// A run on the stack, from entries nobody checked.
std::size_t forged_on_the_stack(std::vector<VisibleEntry> entries) {
    CheckedRun run(std::move(entries), 0);
    return run.entries().size();
}
#elif NEOGRAPH_CASE == 3
// Unchecked entries placed into a scope of checked runs.
CheckedScope forged_into_a_scope(const VisibleEntry& entry) {
    CheckedScope scope;
    scope.frame_prefix.push_back(entry);
    return scope;
}
#else
#error "NEOGRAPH_CASE must be 1, 2 or 3"
#endif
#else
#if NEOGRAPH_CASE == 1
CheckedRunPtr made_by_checking(std::vector<VisibleEntry> entries) {
    return CheckedRun::check(schema_data(), std::move(entries));
}
#elif NEOGRAPH_CASE == 2
std::size_t made_by_checking(std::vector<VisibleEntry> entries) {
    return CheckedRun::check(schema_data(), std::move(entries))->entries().size();
}
#elif NEOGRAPH_CASE == 3
CheckedScope made_by_checking(std::vector<VisibleEntry> entries) {
    CheckedScope scope;
    scope.frame_prefix.push_back(CheckedRun::check(schema_data(), std::move(entries)));
    return scope;
}
#else
#error "NEOGRAPH_CASE must be 1, 2 or 3"
#endif
#endif

}  // namespace neograph_negative_compile

// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product-style code compares two publish results after including the internal header. NEOGRAPH_CASE picks the
// operator. With NEOGRAPH_NEGATIVE the source compares the two values with that operator, which must not compile;
// without it, the source compares the underlying integers, which must. The two builds differ in that one line.
#include "transition_publish_result.h"

#include <cstdint>

namespace neograph_negative_compile {

using neograph::program::ProgramTransitionPublishResult;

bool compare_case(ProgramTransitionPublishResult lhs, ProgramTransitionPublishResult rhs) {
#ifdef NEOGRAPH_NEGATIVE
#if NEOGRAPH_CASE == 1
    return lhs == rhs;
#elif NEOGRAPH_CASE == 2
    return lhs != rhs;
#else
#error "NEOGRAPH_CASE must be 1 or 2"
#endif
#else
#if NEOGRAPH_CASE == 1
    return static_cast<std::uint8_t>(lhs) == static_cast<std::uint8_t>(rhs);
#elif NEOGRAPH_CASE == 2
    return static_cast<std::uint8_t>(lhs) != static_cast<std::uint8_t>(rhs);
#else
#error "NEOGRAPH_CASE must be 1 or 2"
#endif
#endif
}

}  // namespace neograph_negative_compile

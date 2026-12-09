// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product builds compile without NEOGRAPH_PROGRAM_TESTING and expose no write-plan observer on memory_v3.
// With NEOGRAPH_NEGATIVE the translation unit names set_v3_write_plan_observer_for_testing, which must not
// compile; without it, the translation unit names plan_v3_publication, which must.
#ifdef NEOGRAPH_PROGRAM_TESTING
#error "Product-mode negative-compile check must build without NEOGRAPH_PROGRAM_TESTING"
#endif

#include "memory_v3_codec.h"

namespace neograph_negative_compile {

auto observe_surface() {
#ifdef NEOGRAPH_NEGATIVE
    return &neograph::program::detail::memory_v3::set_v3_write_plan_observer_for_testing;
#else
    return &neograph::program::detail::memory_v3::plan_v3_publication;
#endif
}

}  // namespace neograph_negative_compile

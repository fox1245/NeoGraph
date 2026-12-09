// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product builds compile without NEOGRAPH_PROGRAM_TESTING: the PostgreSQL store's test hooks then have no member that
// sends statements in a write's first batch. With NEOGRAPH_NEGATIVE the translation unit names that member, which must
// not compile; without it, the translation unit names a hook every build has, which must.
#ifdef NEOGRAPH_PROGRAM_TESTING
#error "Product-mode negative-compile check must build without NEOGRAPH_PROGRAM_TESTING"
#endif

#include <neograph/program/postgres_transition_store.h>

namespace neograph_negative_compile {

void touch_seam(neograph::program::detail::PublicationTestHooks& hooks) {
#ifdef NEOGRAPH_NEGATIVE
    hooks.first_batch_after_session_hold.clear();
#else
    hooks.skip_owner_lock = false;
#endif
}

}  // namespace neograph_negative_compile

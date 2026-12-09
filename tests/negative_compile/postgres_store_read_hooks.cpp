// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product builds compile without NEOGRAPH_PROGRAM_TESTING: the PostgreSQL store's test access then has no member that
// makes the store's reads send statements inside a read's snapshot or run code before a read is sent again. With
// NEOGRAPH_NEGATIVE the translation unit names that member, which must not compile; without it, the translation unit
// names the counters every build has (the ones a measurement reads), which must.
#ifdef NEOGRAPH_PROGRAM_TESTING
#error "Product-mode negative-compile check must build without NEOGRAPH_PROGRAM_TESTING"
#endif

#include "postgres_v3_source.h"

namespace neograph_negative_compile {

auto read_surface() {
#ifdef NEOGRAPH_NEGATIVE
    return &neograph::program::detail::PostgresStoreTestAccess::set_v3_read_hooks;
#else
    return std::make_pair(&neograph::program::detail::PostgresStoreTestAccess::store_counters,
                          &neograph::program::detail::PostgresStoreTestAccess::v3_read_retries);
#endif
}

}  // namespace neograph_negative_compile

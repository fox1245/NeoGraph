// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product builds compile without NEOGRAPH_PROGRAM_TESTING: the codec's memo of typed command journal entries has no
// switch, no counter and no statistics there. With NEOGRAPH_NEGATIVE the translation unit names one of them (case 1: the
// codec's default switch, case 2: the count of typed builds, case 3: the memo's statistics, case 4: the count of entries
// released under a memo's lock), which must not compile; without it, it names a member that a product build has, which
// must.
#ifdef NEOGRAPH_PROGRAM_TESTING
#error "Product-mode negative-compile check must build without NEOGRAPH_PROGRAM_TESTING"
#endif

#include "memory_v3_codec.h"
#include "record_v3_typed.h"

namespace neograph_negative_compile {

namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;

auto decode_memo_surface() {
#if NEOGRAPH_CASE == 1
#ifdef NEOGRAPH_NEGATIVE
    return &mv3::MemoryV3Codec::set_default_decode_memo_for_testing;
#else
    return &mv3::MemoryV3Codec::kept_scope_options;
#endif
#elif NEOGRAPH_CASE == 2
#ifdef NEOGRAPH_NEGATIVE
    return &rv3::typed_command_entry_builds_for_testing;
#else
    return static_cast<neograph::program::ProgramJavaScriptCommandJournalEntry (*)(
        rv3::TransactionDecoder&, std::size_t, std::size_t, rv3::CommandEntryMemo*)>(
        &rv3::decode_typed_command_journal_entry);
#endif
#elif NEOGRAPH_CASE == 3
#ifdef NEOGRAPH_NEGATIVE
    return &rv3::CommandEntryMemo::stats_for_testing;
#else
    return &rv3::CommandEntryMemo::budget_bytes;
#endif
#else
#ifdef NEOGRAPH_NEGATIVE
    return &rv3::memo_entries_released_under_lock_for_testing;
#else
    return &rv3::document_bytes;
#endif
#endif
}

}  // namespace neograph_negative_compile

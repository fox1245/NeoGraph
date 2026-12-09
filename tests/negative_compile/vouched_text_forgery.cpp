// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// A vouched canonical text is minted only from a typed record or publication that already computed or verified its own
// identity. NEOGRAPH_CASE picks the attempt to construct one from an arbitrary std::string. With NEOGRAPH_NEGATIVE the
// source does it, which must not compile; without it, the source calls a typed mint function, which must.
#include "vouched_text.h"

#include <memory>
#include <string>
#include <utility>

namespace neograph_negative_compile {

using namespace neograph::program;
using namespace neograph::program::detail::record_v3;

#ifdef NEOGRAPH_NEGATIVE
#if NEOGRAPH_CASE == 1
VouchedText forged_from_moved_string(std::string raw) {
    return VouchedText(std::move(raw));
}
#elif NEOGRAPH_CASE == 2
VouchedText forged_from_string_ref(const std::string& raw) {
    return VouchedText{raw};
}
#elif NEOGRAPH_CASE == 3
std::shared_ptr<const VouchedText> forged_in_make_shared(std::string raw) {
    return std::make_shared<const VouchedText>(std::move(raw));
}
#else
#error "NEOGRAPH_CASE must be 1, 2 or 3"
#endif
#else
#if NEOGRAPH_CASE == 1
VouchedText minted_publication(const ProgramTransitionPublication& publication) {
    return vouch_publication(publication);
}
#elif NEOGRAPH_CASE == 2
VouchedText minted_run_record(const ProgramRunRecord& record) {
    return vouch_run_record(record);
}
#elif NEOGRAPH_CASE == 3
std::shared_ptr<const VouchedText> minted_journal_record(const ProgramJournalRecord& record) {
    return std::make_shared<const VouchedText>(vouch_journal_record(record));
}
#else
#error "NEOGRAPH_CASE must be 1, 2 or 3"
#endif
#endif

}  // namespace neograph_negative_compile

// The declared state of the codecs' memo of typed command journal entries for a whole test binary.
//
// A source file of the test targets whose suites also run with the memo off (neograph_enable_decode_memo_switch in
// tests/CMakeLists.txt). In an ordinary run it does nothing: every codec a test makes uses its memo, as the product's
// do. A run that sets the variable below to "off" gets a gtest environment that, before the first test, makes every
// codec made afterwards read without its memo, and puts the default back after the last test. The canary below fails in
// a binary where the state is not the declared one.
//
//   NEOGRAPH_TEST_DECODE_MEMO   unset or "on": the memo is used. "off": it is not. Any other value fails the set-up.

#include "memory_v3_codec.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <string>

#define NEOGRAPH_DECODE_MEMO_STRINGIZE_INNER(x) #x
#define NEOGRAPH_DECODE_MEMO_STRINGIZE(x) NEOGRAPH_DECODE_MEMO_STRINGIZE_INNER(x)

namespace {

using neograph::program::detail::memory_v3::MemoryV3Codec;

constexpr const char* kStateVariable = "NEOGRAPH_TEST_DECODE_MEMO";

// The state this run declares: false when the variable says "off".
bool declared_on() {
    const char* state = std::getenv(kStateVariable);
    return state == nullptr || std::string(state) != "off";
}

class DecodeMemoEnvironment final : public ::testing::Environment {
public:
    void SetUp() override {
        const char* state = std::getenv(kStateVariable);
        if (state == nullptr) return;
        const std::string value(state);
        if (value != "on" && value != "off") {
            FAIL() << kStateVariable << " is \"" << value << "\"; the values are \"on\" and \"off\", or unset";
            return;
        }
        saved_ = MemoryV3Codec::default_decode_memo_for_testing();
        MemoryV3Codec::set_default_decode_memo_for_testing(value == "on");
        declared_ = true;
    }
    void TearDown() override {
        if (declared_) MemoryV3Codec::set_default_decode_memo_for_testing(saved_);
    }

private:
    bool saved_    = true;
    bool declared_ = false;
};

[[maybe_unused]] ::testing::Environment* const kDecodeMemoEnvironment =
    ::testing::AddGlobalTestEnvironment(new DecodeMemoEnvironment);

}  // namespace

#if defined(NEOGRAPH_DECODE_MEMO_CANARY_SUITE)
#define NEOGRAPH_DECODE_MEMO_CANARY_TEST(suite) TEST(suite, TheCodecsOfThisRunUseTheDeclaredMemoState)
NEOGRAPH_DECODE_MEMO_CANARY_TEST(NEOGRAPH_DECODE_MEMO_CANARY_SUITE) {
    EXPECT_EQ(MemoryV3Codec::default_decode_memo_for_testing(), declared_on())
        << NEOGRAPH_DECODE_MEMO_STRINGIZE(NEOGRAPH_DECODE_MEMO_CANARY_SUITE);
}
#endif

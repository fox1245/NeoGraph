// The declared check mode of the in-memory transition store for a whole test binary.
//
// A source file of each test target that builds a store (see neograph_enable_memory_shadow_check in tests/CMakeLists.txt).
// In an ordinary run it does nothing: every InMemoryProgramTransitionStore a test builds without the option is the store
// the product ships, which writes its typed maps only. A run that declares the check (the variable below) gets a gtest
// environment that, before the first test, makes the stores built without the option write the v3 layout beside their
// typed one (InMemoryStoreShadowAccess::write_layout_by_default) and installs the default check on them, so every such
// store compares the two layouts after each of its writes (memory_store_shadow.h); after the last test both are undone.
// The canaries below fail in a binary where the mode is not the declared one.

// TWO ENVIRONMENT VARIABLES, both read once, in SetUp below:
//   NEOGRAPH_SHADOW_CHECK_DEPTH        unset: an ordinary run, no check and no layout on stores built without the option.
//                                      "light" or "full": the declared check. light is the check described in
//                                      memory_store_shadow.h (the subjects a write names, through the head and the newest
//                                      entries); full is the comparison of the scripted differential (every read, every
//                                      history from its start). Any other value fails the set-up of the run.
//   NEOGRAPH_SHADOW_CHECK_COUNTS_FILE  a path, read when the check is declared. The test program appends to it, when it
//                                      ends, one line per counter, "<test binary> <counter> <value>", counted from the
//                                      typed fields of the writes the check saw (ShadowCounters). Nothing is written when
//                                      it is unset.

#include "memory_store_shadow.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#define NEOGRAPH_SHADOW_STRINGIZE_INNER(x) #x
#define NEOGRAPH_SHADOW_STRINGIZE(x) NEOGRAPH_SHADOW_STRINGIZE_INNER(x)

namespace {

using neograph::program::InMemoryProgramTransitionStore;
using neograph::program::ProgramTransitionPublishResult;
using neograph::program::detail::InMemoryStoreShadowAccess;
using neograph::program::detail::RecordLayoutNotWritten;

constexpr const char* kDepthVariable  = "NEOGRAPH_SHADOW_CHECK_DEPTH";
constexpr const char* kCountsVariable = "NEOGRAPH_SHADOW_CHECK_COUNTS_FILE";

// Whether this run declares the check: the variable is set.
bool check_declared() { return std::getenv(kDepthVariable) != nullptr; }

class MemoryStoreShadowEnvironment final : public ::testing::Environment {
public:
    void SetUp() override {
        const char* depth = std::getenv(kDepthVariable);
        if (depth == nullptr) return;
        const std::string mode(depth);
        if (mode != "light" && mode != "full") {
            FAIL() << kDepthVariable << " is \"" << mode << "\"; the values are \"light\" and \"full\", or unset";
            return;
        }
        const char* counts = std::getenv(kCountsVariable);
        if (counts != nullptr) counts_path_ = counts;
        InMemoryStoreShadowAccess::write_layout_by_default(true);
        InMemoryStoreShadowAccess::install_default(neograph::program::test_support::default_shadow_observer(mode == "full"));
        declared_ = true;
    }
    void TearDown() override {
        if (!declared_) return;
        InMemoryStoreShadowAccess::clear_default();
        InMemoryStoreShadowAccess::write_layout_by_default(false);
        if (counts_path_.empty()) return;
        const char* path = counts_path_.c_str();
        // One write of the whole text, so that the lines of the programs ctest runs side by side do not interleave.
        std::string text;
        const auto  line = [&](const std::string& counter, std::size_t value) {
            text += std::string(NEOGRAPH_SHADOW_STRINGIZE(NEOGRAPH_SHADOW_CANARY_SUITE)) + " " + counter + " " + std::to_string(value) + "\n";
        };
        line("checks", neograph::program::test_support::shadow_stats().checks.load());
        line("differences", neograph::program::test_support::shadow_stats().differences.load());
        for (const auto& [counter, value] : neograph::program::test_support::shadow_counters().snapshot()) line(counter, value);
        if (std::FILE* file = std::fopen(path, "a")) {
            std::fwrite(text.data(), 1, text.size(), file);
            std::fclose(file);
        }
    }

private:
    bool        declared_ = false;
    std::string counts_path_;  // read once, in SetUp
};

[[maybe_unused]] ::testing::Environment* const kMemoryStoreShadowEnvironment =
    ::testing::AddGlobalTestEnvironment(new MemoryStoreShadowEnvironment);

}  // namespace

// The canary of the mode: a store built without the option writes the format-2 shadow layout and runs the default
// check when the run declares the check; in an ordinary run it defaults to authoritative format 3 with no shadow gate
// or observer, while explicit write_format = 2 holds no layout and refuses a layout access.
TEST(NEOGRAPH_SHADOW_CANARY_SUITE, AStoreBuiltWithoutTheOptionWritesTheLayoutExactlyWhenTheRunDeclaresTheCheck) {
    const bool declared = check_declared();
    EXPECT_EQ(InMemoryStoreShadowAccess::default_installed(), declared);
    EXPECT_EQ(InMemoryStoreShadowAccess::layout_written_by_default(), declared);
    InMemoryProgramTransitionStore store;
    EXPECT_TRUE(InMemoryStoreShadowAccess::writes_layout(store));
    const std::size_t before = neograph::program::test_support::shadow_stats().checks.load();
    EXPECT_EQ(store.compare_publish_takeover_sync("", "", "", 0), ProgramTransitionPublishResult::Conflict);
    const auto work = InMemoryStoreShadowAccess::layout_work(store);
    if (declared) {
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(store), 2);
        EXPECT_GT(neograph::program::test_support::shadow_stats().checks.load(), before);
        EXPECT_EQ(work.gate_holds, 1U);
    } else {
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(store), 3);
        EXPECT_EQ(neograph::program::test_support::shadow_stats().checks.load(), before);
        EXPECT_EQ(work.gate_holds, 0U);
        EXPECT_NO_THROW((void)InMemoryStoreShadowAccess::storage(store));

        InMemoryStoreShadowAccess::InternalOptions wf2_opts;
        wf2_opts.write_format = 2;
        auto wf2 = InMemoryStoreShadowAccess::make_store(wf2_opts);
        EXPECT_EQ(InMemoryStoreShadowAccess::write_format(wf2), 2);
        EXPECT_FALSE(InMemoryStoreShadowAccess::writes_layout(wf2));
        EXPECT_EQ(wf2.compare_publish_takeover_sync("", "", "", 0), ProgramTransitionPublishResult::Conflict);
        const auto wf2_work = InMemoryStoreShadowAccess::layout_work(wf2);
        EXPECT_EQ(wf2_work.gate_holds, 0U);
        EXPECT_EQ(wf2_work.publication_plans + wf2_work.takeover_plans + wf2_work.relation_plans + wf2_work.staged_bytes,
                  0U);
        EXPECT_THROW((void)InMemoryStoreShadowAccess::storage(wf2), RecordLayoutNotWritten);
    }
}

// A store that asks for the layout runs a check installed on it, whatever the run declares.
TEST(NEOGRAPH_SHADOW_CANARY_SUITE, AStoreThatAsksForTheLayoutRunsTheCheckInstalledOnIt) {
    auto store = InMemoryStoreShadowAccess::make_store(InMemoryStoreShadowAccess::InternalOptions{true});
    std::size_t checks = 0;
    InMemoryStoreShadowAccess::install(
        store, [&checks](const InMemoryProgramTransitionStore&, const neograph::program::detail::memory_v3::MemoryV3Storage&,
                         const neograph::program::detail::ShadowWrite&) noexcept { ++checks; });
    EXPECT_EQ(store.compare_publish_takeover_sync("", "", "", 0), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(checks, 1U);
}

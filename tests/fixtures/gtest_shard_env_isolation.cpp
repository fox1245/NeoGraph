// Linked into a test program that CTest splits into shards with GTEST_TOTAL_SHARDS and
// GTEST_SHARD_INDEX (NEOGRAPH_CTEST_BINARY_MODE). GoogleTest chooses this shard's tests before it
// sets up the first global environment, so the variables are removed there. A test that starts
// this program again with its own --gtest_filter (a crash or restart test) then runs that test,
// instead of the part of it that falls in the parent's shard, which can be nothing.
#include <gtest/gtest.h>

#include <cstdlib>

namespace {

class ShardEnvironmentIsolation : public ::testing::Environment {
public:
    void SetUp() override {
#if defined(_WIN32)
        _putenv_s("GTEST_TOTAL_SHARDS", "");
        _putenv_s("GTEST_SHARD_INDEX", "");
#else
        ::unsetenv("GTEST_TOTAL_SHARDS");
        ::unsetenv("GTEST_SHARD_INDEX");
#endif
    }
};

[[maybe_unused]] ::testing::Environment* const kShardEnvironmentIsolation =
    ::testing::AddGlobalTestEnvironment(new ShardEnvironmentIsolation);

}  // namespace

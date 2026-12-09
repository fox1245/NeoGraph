// Controls of tests/allocation_family.cpp, the translation unit that replaces the whole family of global allocation
// and release functions for the test program it is linked into.
//
// Only a test program that asks for it links that translation unit (the CMake function
// neograph_use_allocation_family in tests/CMakeLists.txt); a replaced allocation function in every test program would
// change what the sanitizer runs of the other programs see.
#pragma once

#include <cstdint>

namespace neograph::test::allocation {

/// Sets where the calling thread's allocations are counted and returns the target it had. nullptr stops counting.
std::uint64_t* exchange_count_target(std::uint64_t* target) noexcept;

/// Sets how many of the calling thread's next allocations fail and returns the number that was left.
std::uint64_t exchange_forced_failures(std::uint64_t remaining) noexcept;

/// The number of the calling thread's next allocations that are still going to fail.
std::uint64_t forced_failures_pending() noexcept;

/// Counts the allocations the calling thread makes while it is alive. Every allocation function of the family counts
/// one allocation; a forced failure (see FailNextAllocations) is not an allocation and is not counted. Nested objects
/// count into the innermost; the outer one resumes when the inner one ends.
class CountAllocations {
public:
    CountAllocations() noexcept : previous_(exchange_count_target(&count_)) {}
    ~CountAllocations() { exchange_count_target(previous_); }
    CountAllocations(const CountAllocations&)            = delete;
    CountAllocations& operator=(const CountAllocations&) = delete;
    std::uint64_t count() const noexcept { return count_; }

private:
    std::uint64_t  count_ = 0;
    std::uint64_t* previous_;
};

/// Makes the next `count` allocations of the calling thread fail while it is alive: a throwing form throws
/// std::bad_alloc, a no-throw form returns nullptr. When it ends, the number that was pending before it comes back.
class FailNextAllocations {
public:
    explicit FailNextAllocations(std::uint64_t count) noexcept : previous_(exchange_forced_failures(count)) {}
    ~FailNextAllocations() { exchange_forced_failures(previous_); }
    FailNextAllocations(const FailNextAllocations&)            = delete;
    FailNextAllocations& operator=(const FailNextAllocations&) = delete;
    /// How many of the forced failures have not happened yet.
    std::uint64_t remaining() const noexcept { return forced_failures_pending(); }

private:
    std::uint64_t previous_;
};

}  // namespace neograph::test::allocation

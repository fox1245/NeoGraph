// Compile-only source of the NegativeCompile checks (tests/CMakeLists.txt); it is never linked or run.
//
// Product-style code switches over every value of the publish result and has no default arm. With NEOGRAPH_NEGATIVE
// the switch misses one value, which must not compile under the project's enumeration-switch error; without it, the
// switch names every value, which must. The two builds differ in that one arm.
#include <neograph/program/transition_store.h>

namespace neograph_negative_compile {

using neograph::program::ProgramTransitionPublishResult;

int switch_case(ProgramTransitionPublishResult result) {
    switch (result) {
        case ProgramTransitionPublishResult::Published:
            return 0;
        case ProgramTransitionPublishResult::AlreadyPresent:
            return 1;
        case ProgramTransitionPublishResult::Conflict:
            return 2;
        case ProgramTransitionPublishResult::Stale:
            return 3;
        case ProgramTransitionPublishResult::Unknown:
            return 4;
        case ProgramTransitionPublishResult::Collected:
            return 5;
#ifndef NEOGRAPH_NEGATIVE
        case ProgramTransitionPublishResult::RetryableConflict:
            return 6;
#endif
    }
    return -1;
}

}  // namespace neograph_negative_compile

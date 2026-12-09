/**
 * @file program/transition_publish_result.h
 * @brief Rejects equality comparison of ProgramTransitionPublishResult in the sources that include it, and brings in
 *        the checked store publisher.
 *
 * The Program runtime and the harness journal include this header, so a comparison of two publish results with ==
 * or != does not compile there: a result is handled by a switch over every value. Test sources, which compare
 * results, include checked_transitions.h (or run_control.h) and not this header.
 */
#pragma once

#include "checked_transitions.h"

#include <neograph/program/transition_store.h>

namespace neograph::program {

bool operator==(ProgramTransitionPublishResult, ProgramTransitionPublishResult) = delete;
bool operator!=(ProgramTransitionPublishResult, ProgramTransitionPublishResult) = delete;

}  // namespace neograph::program

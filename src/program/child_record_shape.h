#pragma once

#include <neograph/program/run_record.h>

namespace neograph::program::detail {

// Refuses a child record that breaks the shape every stored child must satisfy by itself.
void validate_program_child_shape(const ProgramChildRecord& child);

}  // namespace neograph::program::detail

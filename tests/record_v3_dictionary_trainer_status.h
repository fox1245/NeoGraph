#pragma once

// Exit statuses of the dictionary trainer tool. Zero means the dictionary was written to the output file; every other
// value names one kind of failure.
namespace neograph::tests::record_v3_trainer_status {

inline constexpr int success           = 0;
inline constexpr int bad_argument      = 1;
inline constexpr int samples_directory = 2;
inline constexpr int training_refused  = 3;
inline constexpr int output_failure    = 4;
inline constexpr int internal_error    = 5;

}  // namespace neograph::tests::record_v3_trainer_status

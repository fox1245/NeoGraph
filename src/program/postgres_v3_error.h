#pragma once

#include "memory_v3_layout.h"

#include <neograph/api.h>

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace neograph::program::detail::postgres_v3 {

enum class PostgresV3ErrorReason : std::uint8_t {
    InvalidWriteFormat = 1,
    UnknownFormatVersion,
    UnknownMetadataVersion,
    CorruptStoreHeader,
    CodecProfileMismatch,
    DualStreamLayout,
    V3StreamUnderWriteFormat2,
    StageRefused,
    IntegerOutOfRange,
    BindLengthExceeded,
    UncapturedSnapshotStream,
    TransactionAlreadyActive,
    TransactionNotActive,
    OrdinalAssignedByDatabase,
    MissingPrivilege,
    CommitOutcomeUnknown,
    UnsupportedTestHook,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(PostgresV3ErrorReason reason) noexcept;

/// A structured refusal raised by the PostgreSQL v3 store path.
class NEOGRAPH_PROGRAM_API PostgresV3Error : public std::invalid_argument {
public:
    PostgresV3Error(PostgresV3ErrorReason reason, const std::string& message)
        : std::invalid_argument(message), reason_(reason) {}

    [[nodiscard]] PostgresV3ErrorReason reason() const noexcept { return reason_; }

private:
    PostgresV3ErrorReason reason_;
};

/// A statement of the PostgreSQL v3 path that the server answered with an error, with the SQLSTATE it gave (empty when
/// the answer carried none).
class NEOGRAPH_PROGRAM_API PostgresV3StatementError : public std::runtime_error {
public:
    PostgresV3StatementError(const std::string& message, std::string sqlstate)
        : std::runtime_error(message), sqlstate_(std::move(sqlstate)) {}

    [[nodiscard]] const std::string& sqlstate() const noexcept { return sqlstate_; }

private:
    std::string sqlstate_;
};

/// A structured refusal carrying the layout stage verdict when a PostgreSQL v3 staged write fails stage checks.
class NEOGRAPH_PROGRAM_API PostgresStageRefused final : public PostgresV3Error {
public:
    explicit PostgresStageRefused(memory_v3::StageVerdict verdict)
        : PostgresV3Error(PostgresV3ErrorReason::StageRefused,
                          "PostgreSQL v3 stage check refused write: " + verdict.detail),
          verdict_(std::move(verdict)) {}

    [[nodiscard]] const memory_v3::StageVerdict& verdict() const noexcept { return verdict_; }

private:
    memory_v3::StageVerdict verdict_;
};

}  // namespace neograph::program::detail::postgres_v3

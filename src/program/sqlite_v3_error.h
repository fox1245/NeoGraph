#pragma once

#include "memory_v3_layout.h"
#include "sqlite_v3_api.h"

#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace neograph::program::detail::sqlite_v3 {

enum class SqliteV3ErrorReason : std::uint8_t {
    InvalidWriteFormat = 1,
    ForeignKeysOff,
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
    DataVersionUnavailable,
    ReentrantStoreCall,
};

NEOGRAPH_SQLITE_V3_API std::string_view to_string(SqliteV3ErrorReason reason) noexcept;

/// A structured refusal raised by the SQLite v3 store path.
class NEOGRAPH_SQLITE_V3_API SqliteV3Error : public std::invalid_argument {
public:
    SqliteV3Error(SqliteV3ErrorReason reason, const std::string& message)
        : std::invalid_argument(message), reason_(reason) {}

    [[nodiscard]] SqliteV3ErrorReason reason() const noexcept { return reason_; }

private:
    SqliteV3ErrorReason reason_;
};

/// A structured refusal carrying the layout stage verdict when a SQLite v3 staged write fails stage checks.
class NEOGRAPH_SQLITE_V3_API SqliteStageRefused final : public SqliteV3Error {
public:
    explicit SqliteStageRefused(memory_v3::StageVerdict verdict)
        : SqliteV3Error(SqliteV3ErrorReason::StageRefused,
                        "SQLite v3 stage check refused write: " + verdict.detail),
          verdict_(std::move(verdict)) {}

    [[nodiscard]] const memory_v3::StageVerdict& verdict() const noexcept { return verdict_; }

private:
    memory_v3::StageVerdict verdict_;
};

}  // namespace neograph::program::detail::sqlite_v3

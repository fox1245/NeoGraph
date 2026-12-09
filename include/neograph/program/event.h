/**
 * @file program/event.h
 * @brief Ordered event envelope for one Program run attempt.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/types.h>
#include <neograph/program/result.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

namespace neograph::program {

enum class ProgramEventKind : std::uint8_t {
    Started,
    Core,
    Emit,
    CheckpointPublished,
    Terminal,
    OperationStarted,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(ProgramEventKind kind) noexcept;
NEOGRAPH_PROGRAM_API ProgramEventKind program_event_kind_from_string(std::string_view value);

struct ProgramStartedEvent {
    RunBudget budget;
    bool operator==(const ProgramStartedEvent&) const = default;
};

struct ProgramEmitEvent {
    std::string operation_id;
    json        value;
    bool operator==(const ProgramEmitEvent&) const = default;
};

struct ProgramCheckpointEvent {
    CoreCheckpointIdentity checkpoint;
    bool operator==(const ProgramCheckpointEvent&) const = default;
};

struct ProgramTerminalEvent {
    ProgramTerminalStatus status;
    bool operator==(const ProgramTerminalEvent&) const = default;
};

/** Compiled-runtime operation coordinate, never a user ng.emit permission. */
struct ProgramOperationEvent {
    std::string operation_kind;
    std::string input_digest;
    bool operator==(const ProgramOperationEvent&) const = default;
};

using ProgramEventPayload = std::variant<ProgramStartedEvent,
                                         graph::TypedGraphEvent,
                                         ProgramEmitEvent,
                                         ProgramCheckpointEvent,
                                         ProgramTerminalEvent,
                                         ProgramOperationEvent>;

struct NEOGRAPH_PROGRAM_API ProgramEvent {
    static constexpr std::uint32_t STORAGE_SCHEMA_VERSION = 2;

    std::string         id;
    std::uint64_t       sequence;
    std::int64_t        timestamp_ms;
    std::string         run_id;
    std::string         program_version_id;
    std::string         bundle_id;
    std::string         operation_id;
    std::string         core_generation_id;
    std::string         core_run_id;
    std::string         trace_id;
    std::uint64_t       attempt;
    ProgramEventKind    kind;
    ProgramEventPayload payload;
    static ProgramEvent create(ProgramEvent value);
    static ProgramEvent parse(std::string_view stored_bytes);
    std::string         serialize_canonical() const;
};

/**
 * @brief Durable outbox observer for one Program run attempt.
 *
 * `on_event` receives events only after the transition publication that persisted them has
 * committed, serialized per control in strictly increasing `sequence` order, at most once per
 * sequence number, matching the stored `ProgramEvent`. Every durable terminal transition
 * committed by that attempt (including a reduced terminal record after `P_TRANSITION_TOO_LARGE`)
 * delivers its newly durable events through `Terminal` unless an earlier `on_event` call threw.
 * Direct Core `GraphEngine` streaming is unaffected.
 */
class NEOGRAPH_PROGRAM_API ProgramEventSink {
public:
    virtual ~ProgramEventSink()                      = default;
    virtual void on_event(const ProgramEvent& event) = 0;
};

}  // namespace neograph::program

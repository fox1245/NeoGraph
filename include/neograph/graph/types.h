/**
 * @file types.h
 * @brief Graph engine type definitions: channels, edges, nodes, events, and control flow.
 *
 * Contains all the foundational types used by the graph execution engine,
 * including reducers, channels, edges, Send/Command control flow,
 * retry policies, stream modes, and graph events.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/provider.h>
#include <neograph/tool.h>
#include <neograph/tool_set.h>
#include <neograph/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

// Windows SDK (pulled in transitively via asio on Win32) defines a
// bunch of ALL-CAPS macros — notably ERROR (wingdi.h) and DEBUG —
// that silently clobber enumerator names. `enum class Type { ERROR }`
// below becomes `enum class Type { 0 }` and every downstream parse
// collapses. Scrub the ones we actually use before declaring the
// enums. No-op outside of Windows.
#ifdef _WIN32
#  ifdef ERROR
#    undef ERROR
#  endif
#  ifdef DEBUG
#    undef DEBUG
#  endif
#  ifdef IN
#    undef IN
#  endif
#  ifdef OUT
#    undef OUT
#  endif
#endif

namespace neograph::graph {

// Forward declaration
class GraphState;

/**
 * @brief Strategy for merging values when writing to a channel.
 */
enum class ReducerType {
    OVERWRITE,  ///< Replace the current value entirely.
    APPEND,     ///< Append to the current value (arrays are concatenated).
    CUSTOM      ///< Use a custom reducer function.
};

/**
 * @brief Retention policy applied after a channel reducer produces a value.
 *
 * Retention is independent from combination: a channel may append values
 * while retaining only a bounded suffix, or overwrite a scalar without any
 * retention work.
 */
enum class ChannelRetentionPolicy : std::uint8_t {
    Unbounded,  ///< Keep the reducer result unchanged.
    Latest,     ///< Keep the newest array element (as a one-element array).
    Bounded,    ///< Keep at most `retention_limit` newest array elements.
};

/**
 * @brief Whether a channel value is part of serialized checkpoints.
 */
enum class ChannelPersistencePolicy : std::uint8_t {
    Checkpoint, ///< Include value and version in checkpoints.
    Ephemeral,   ///< Omit value; checkpoint resume rejects written ephemeral state.
};

struct ChannelLifecyclePolicy {
    ChannelRetentionPolicy    retention = ChannelRetentionPolicy::Unbounded;
    std::uint64_t              retention_limit = 0;
    ChannelPersistencePolicy  persistence = ChannelPersistencePolicy::Checkpoint;

    bool operator==(const ChannelLifecyclePolicy&) const = default;
};


/**
 * @brief Custom reducer function signature.
 * @param current The current value in the channel.
 * @param incoming The new value being written.
 * @return The merged result.
 */
using ReducerFn = std::function<json(const json& current, const json& incoming)>;

/**
 * @brief A state channel that holds a reducer, lifecycle policy, and version.
 *
 * Combination (`reducer_type`/`reducer`) happens first. Retention then
 * normalizes the combined value, and persistence controls checkpoint
 * projection. Keeping those stages explicit avoids conflating "append" with
 * "keep forever" or "persist".
 */
struct Channel {
    std::string              name;  ///< Channel name.
    ReducerType              reducer_type = ReducerType::OVERWRITE; ///< Merge strategy.
    ReducerFn                reducer; ///< Custom reducer (when type == CUSTOM).
    ChannelLifecyclePolicy   lifecycle; ///< Retention and persistence policy.
    json                     value; ///< Current channel value.
    /// Value of the state's single write counter (GraphState::global_version) at
    /// this channel's last write; 0 until the channel is written. Every channel
    /// shares the counter, so this is not a count of this channel's writes.
    uint64_t                 version = 0;
};

/**
 * @brief Output of a node: a write to a named channel.
 */
struct ChannelWrite {
    /// What the write means for the channel's current value (issue #91).
    enum class Mode {
        /// Feed the value through the channel's reducer. The default, and what
        /// every write did before this existed.
        Reduce,
        /// Replace the channel's value outright, ignoring the reducer. Use this
        /// to trim conversation history, drop a poisoned message, or reset a
        /// scratchpad; the channel's retention policy still applies afterward.
        Overwrite,
    };

    std::string channel;              ///< Target channel name.
    json        value;                ///< Value to write.
    Mode        mode = Mode::Reduce;  ///< Default preserves the pre-#91 behavior.
    /// Authoritative ordered provider messages paired with this portable write.
    std::shared_ptr<const std::vector<sp::Message>> native_messages;
};

inline ChannelWrite provider_messages_write(std::vector<sp::Message> messages,
    ChannelWrite::Mode mode = ChannelWrite::Mode::Reduce) {
    json projection = json::array();
    for (const auto& message : messages) {
        json item;
        to_json(item, project_message(message));
        projection.push_back(std::move(item));
    }
    return ChannelWrite{"messages", std::move(projection), mode,
        std::make_shared<const std::vector<sp::Message>>(std::move(messages))};
}

inline ChannelWrite provider_messages_write(const sp::runtime::Result& outcome,
    ChannelWrite::Mode mode = ChannelWrite::Mode::Reduce) {
    if (!outcome) throw std::invalid_argument("Provider returned no owned outcome");
    const auto& messages = outcome_messages(*outcome);
    json projection = json::array();
    for (const auto& message : messages) {
        json item;
        to_json(item, project_message(message));
        projection.push_back(std::move(item));
    }
    return ChannelWrite{"messages", std::move(projection), mode,
        std::shared_ptr<const std::vector<sp::Message>>(outcome, &messages)};
}

/**
 * @brief Exception thrown from inside a node to trigger a dynamic breakpoint.
 *
 * When a node throws NodeInterrupt, the graph engine saves a checkpoint and
 * pauses execution, allowing Human-in-the-Loop (HITL) intervention. Execution
 * continues with GraphEngine::resume(), whose @c resume_value comes back to
 * the node as RunContext::resume_value. Only the invocation that paused
 * receives it; a node of a later step of the resumed run sees none (#393).
 *
 * Unlike @c interrupt_before / @c interrupt_after in the graph definition,
 * which pause at a node chosen when the graph was written, this pauses on a
 * decision the node makes about what it is holding — which is what an
 * approval prompt actually needs:
 *
 * @code
 * // Out: why we stopped, and what needs approving.
 * throw NodeInterrupt("shell command needs approval",
 *                     json{{"tool", "shell"}, {"cmd", "rm -rf build/"}});
 *
 * // In (on the resumed call): what the human said.
 * if (in.ctx.resume_value->value("approved", false)) { ... }
 * @endcode
 *
 * The caller sees the reason at @c RunResult::interrupt_value["reason"], the
 * payload at @c ["value"], and the node that paused at
 * @c RunResult::interrupt_node.
 */
class NEOGRAPH_API NodeInterrupt : public std::runtime_error {
public:
    /// @brief Construct a NodeInterrupt with a reason message.
    /// @param reason Human-readable explanation of why the interrupt was triggered.
    explicit NodeInterrupt(const std::string& reason)
        : std::runtime_error(reason), reason_(reason) {}

    /// @brief Construct a NodeInterrupt carrying a structured payload.
    /// @param reason Human-readable explanation, for logs and for humans.
    /// @param value  Machine-readable payload the caller can branch on
    ///               without parsing prose (which tool, which arguments, ...).
    NodeInterrupt(const std::string& reason, json value)
        : std::runtime_error(reason), reason_(reason),
          value_(std::move(value)) {}

    /// @brief Get the interrupt reason.
    /// @return The reason string provided at construction.
    const std::string& reason() const { return reason_; }

    /// @brief Get the structured payload.
    /// @return The payload, or a null json when the node attached none.
    const json& value() const { return value_; }

    /// @brief The node that threw this interrupt.
    ///
    /// Stamped by the executor, which is the only layer that knows the name —
    /// a node body does not know what the graph definition called it. Empty
    /// on an interrupt that has not yet passed through the executor.
    const std::string& node() const { return node_; }

    /// @brief Record the throwing node's name. Called by the executor.
    void set_node(std::string node) { node_ = std::move(node); }

private:
    std::string reason_;
    json        value_;
    std::string node_;
};

/**
 * @brief One NodeInterrupt of a paused super-step (#388).
 *
 * When several nodes or Sends of one super-step raise NodeInterrupt, the run
 * pauses on all of them. Each is answered individually: a resume answers the
 * interrupt that RunMetadata::resume_interrupt_id names, or the first one,
 * and every other invocation that paused runs again without the resume value
 * and asks again with its own payload.
 */
struct PendingInterrupt {
    /// The paused invocation's stable task id, unique in its super-step:
    /// "s<step>:<node>" for a node of the ready batch,
    /// "s<step>:send[<index>]:<node>:<hash>" for a Send.
    std::string id;
    std::string node;  ///< The node that raised it.
    /// {"type": "NodeInterrupt", "reason": ..., "value": ...}, the shape of
    /// RunResult::interrupt_value ("value" only when the node attached one).
    json value;

    bool operator==(const PendingInterrupt&) const = default;
};

/**
 * @brief A node failure annotated by the executor with dispatch context.
 *
 * The original exception remains available through @c cause() and can be
 * rethrown with @c std::rethrow_exception. Control-flow exceptions such as
 * NodeInterrupt and CancelledException are never wrapped.
 */
class NEOGRAPH_API NodeExecutionError : public std::runtime_error {
public:
    NodeExecutionError(std::string node_name, int attempts,
                       std::exception_ptr cause)
        : std::runtime_error(make_message(node_name, attempts, cause)),
          node_name_(std::move(node_name)), attempts_(attempts),
          cause_(std::move(cause)) {}

    const std::string& node_name() const noexcept { return node_name_; }
    int attempts() const noexcept { return attempts_; }
    const std::exception_ptr& cause() const noexcept { return cause_; }

private:
    static std::string make_message(const std::string& node_name, int attempts,
                                    const std::exception_ptr& cause) {
        std::string detail = "unknown exception";
        try {
            if (cause) std::rethrow_exception(cause);
        } catch (const std::exception& e) {
            detail = e.what();
        } catch (...) {}
        return "Node '" + node_name + "' failed after "
            + std::to_string(attempts) + " attempt(s): " + detail;
    }

    std::string        node_name_;
    int                attempts_;
    std::exception_ptr cause_;
};

/**
 * @brief What a node failure means for retry and for failure routing.
 *
 * One classifier decides it for every node failure and every tool failure
 * ("Node failure contract" in the reference). It walks the whole cause chain
 * (NodeExecutionError causes, std::nested_exception, subgraph failures) and
 * the most severe class found anywhere wins. The values are ordered by that
 * severity. The four least severe classes (Ordinary, Timeout, ProviderFailed,
 * EffectCommitted) are routable; only Ordinary and Timeout are retried.
 */
enum class NodeFailureClass : std::uint8_t {
    /// NG.TaskFailed, NG.SubgraphFailed or an author code. Retried unless the
    /// author marked it non-retryable. Routable.
    Ordinary = 0,
    /// NG.Timeout: the attempt ran past its `attempt_timeout_ms`, was
    /// cancelled, and stopped (NodeAttemptTimeout). Retried. Routable.
    Timeout = 1,
    /// NG.ProviderFailed: a transient provider failure (transport, timeout,
    /// server, overloaded, rate limited). Not retried, because the provider
    /// runtime owns provider retries. Routable.
    ProviderFailed = 2,
    /// NG.EffectCommitted: the attempt committed a non-idempotent effect, so
    /// running the node again could repeat it. Never retried. Routable, so a
    /// failure route can compensate the effects listed in NodeFailure::effects.
    EffectCommitted = 3,
    /// NG.LogicError: std::logic_error, which includes integrity checks.
    LogicError = 4,
    /// NG.ConfigError: configuration or misuse, including provider request,
    /// authentication and permission failures.
    ConfigError = 5,
    /// NG.SafetyBlocked: a provider safety block.
    SafetyBlocked = 6,
    /// NG.BudgetExhausted: budget or quota exhaustion.
    BudgetExhausted = 7,
    /// NG.EffectUncertain: an effect whose outcome is not known
    /// (ProviderOutcomeError, an unconfirmed Tool effect).
    EffectUncertain = 8,
    /// NG.UnknownFailure: std::bad_alloc, an exception outside the known
    /// families, or a non-standard exception.
    Unknown = 9,
    /// Run control: NodeInterrupt. Stops the run as before.
    Interrupted = 10,
    /// Run control: HookBoundaryBlocked. Stops the run as before.
    HookBlocked = 11,
    /// Run control: cancellation. Stops the run as before.
    Cancelled = 12,
};

/// Why the executor stopped trying a failed node.
enum class NodeFailureKind : std::uint8_t {
    Exhausted,        ///< Retryable, but every allowed attempt failed.
    /// The failure's class, the author's hint or the node's `non_retryable`
    /// codes rule out a retry.
    NonRetryable,
    EffectCommitted,  ///< The final attempt committed a non-idempotent effect.
    /// The backoff before the next attempt would cross the run's deadline
    /// (RunContext::deadline, a Program's wall-time budget).
    Deadline,
    /// The run-level retry ceiling (Program RunBudget::max_node_retries) was
    /// reached before a retry.
    Ceiling,
    /// The node was activated once more than its `max_visits`; it did not run
    /// (code NG.VisitLimit, 0 attempts).
    VisitLimit,
};

/// The node failure classifier's verdict on any failure (see
/// classify_failure).
struct FailureVerdict {
    NodeFailureClass failure_class = NodeFailureClass::Unknown;
    /// "NG.TaskFailed", "NG.HookBlocked", "NG.Cancelled", an author code, ...
    std::string code;
    /// Text from typed safe sources only (NodeFailureError::public_message).
    std::string public_message;
    /// Sending the same request again may succeed: retryable_by_class, unless
    /// the node's retry loop already used up the node's attempts on it
    /// (NodeFailureKind::Exhausted). A node the loop stopped retrying for the
    /// run's deadline or retry ceiling keeps it, as a new run has a new
    /// budget. Protocol hosts put it on the wire (#500).
    bool retryable = false;
    /// The failure's class and hints allow a retry, whether or not attempts
    /// were left: NodeFailure::retryable, and also NG.ProviderFailed, which
    /// the node retry loop leaves to the provider runtime. Protocol hosts put
    /// it on the wire next to `retryable`, for callers that retry outside the
    /// engine.
    bool retryable_by_class = false;
    bool routable = false;
    /// For the run control classes, the signal itself as found in the cause
    /// chain: the HookBoundaryBlocked, the NodeInterrupt or the
    /// CancelledException (null for an aborted asio operation of a cancelled
    /// run). Null for every other class.
    std::exception_ptr signal;
};

class CancelToken;

/// Classify any failure the way the node retry loop and every tool path do:
/// the most severe class found anywhere in its cause chain, with its stable
/// code. A run control signal is NG.Cancelled, NG.HookBlocked or
/// NG.Interrupted. `run_token` only decides whether an aborted asio operation
/// is cancellation. Protocol hosts report the code on the wire (reference,
/// "Protocol failure mapping").
NEOGRAPH_API FailureVerdict classify_failure(const std::exception_ptr& error,
                                             const CancelToken* run_token = nullptr) noexcept;

/// The stable code of a class: "NG.TaskFailed", "NG.LogicError", ...
NEOGRAPH_API const char* node_failure_code(NodeFailureClass failure_class) noexcept;
/// Whether a failure of this class may be retried at all.
NEOGRAPH_API bool node_failure_retryable(NodeFailureClass failure_class) noexcept;
/// Whether a failure of this class may be routed to a failure handler.
NEOGRAPH_API bool node_failure_routable(NodeFailureClass failure_class) noexcept;
/// "exhausted", "non_retryable", "effect_committed", "deadline", "ceiling",
/// "visit_limit".
NEOGRAPH_API const char* to_string(NodeFailureKind kind) noexcept;
/// True for an author code: `[a-z][a-z0-9_]*(\.[a-z0-9_]+)+`, at most 128
/// bytes. The `NG.` prefix is reserved and never matches.
NEOGRAPH_API bool is_author_failure_code(std::string_view code) noexcept;

/// One mediated Tool effect of a node attempt, as seen by the run's
/// ToolEffectBroker. `status` is the to_string() of its ToolTerminalStatus.
struct NodeFailureEffect {
    std::string   tool;
    std::uint64_t ordinal = 0;
    std::string   status;
    bool operator==(const NodeFailureEffect&) const = default;
};

/**
 * @brief The classified outcome of a failed node.
 *
 * The executor attaches one to the NodeExecutionError it throws when it gives
 * up on a node; read it with node_failure_of(). It holds structured fields
 * only: `public_message` comes from typed safe sources (NodeFailureError, a
 * Python exception's `public_message` attribute), never from what().
 */
struct NodeFailure {
    /// The node whose retry loop gave up.
    std::string node;
    /// "NG.TaskFailed", "NG.SubgraphFailed", an author code, ...
    std::string code;
    std::string public_message;
    NodeFailureClass failure_class = NodeFailureClass::Ordinary;
    NodeFailureKind kind = NodeFailureKind::NonRetryable;
    /// The failure itself was retryable (its class and the author's hint),
    /// whether or not attempts were left.
    bool retryable = false;
    bool routable = false;
    /// Attempts made, counting attempts made before a crash-resume.
    int attempts = 0;
    /// Effects of the final attempt through the run's ToolEffectBroker, in
    /// the order they settled; empty without a broker. An earlier attempt
    /// cannot have committed a non-idempotent effect: it would not have been
    /// retried.
    std::vector<NodeFailureEffect> effects;
};

/**
 * @brief Fail a node with an author code.
 *
 * @code
 * throw NodeFailureError("app.compile_error", "the patch does not compile",
 *                        false);  // never retry this
 * @endcode
 *
 * The code must be an author code (is_author_failure_code()); otherwise the
 * constructor throws std::invalid_argument. A `retryable` of false stops the
 * retry loop. `public_message` is the only text a failure record may carry.
 */
class NEOGRAPH_API NodeFailureError : public std::runtime_error {
public:
    explicit NodeFailureError(std::string code, std::string public_message = {},
                              std::optional<bool> retryable = std::nullopt)
        : NodeFailureError(what_of(code, public_message), code, public_message, retryable) {}

    /// The author code; empty when the failure carries none (NG.TaskFailed).
    const std::string& code() const noexcept { return code_; }
    const std::string& public_message() const noexcept { return public_message_; }
    std::optional<bool> retryable() const noexcept { return retryable_; }

protected:
    /// For bindings that translate a foreign error: what() keeps that error's
    /// text. `code` must be empty or an author code.
    NodeFailureError(std::string what, std::string code, std::string public_message,
                     std::optional<bool> retryable)
        : std::runtime_error(std::move(what)), code_(std::move(code)),
          public_message_(std::move(public_message)), retryable_(retryable) {}

private:
    static std::string what_of(const std::string& code, const std::string& public_message) {
        if (!is_author_failure_code(code))
            throw std::invalid_argument(
                "NodeFailureError code must match [a-z][a-z0-9_]*(.[a-z0-9_]+)+ "
                "and must not use the reserved NG. prefix");
        return public_message.empty() ? code : code + ": " + public_message;
    }

    std::string         code_;
    std::string         public_message_;
    std::optional<bool> retryable_;
};

/**
 * @brief A run control signal a remote peer reported for one call.
 *
 * NeoGraph's protocol clients raise it when the server's Hook blocked the call
 * (MCP JSON-RPC error -32010, a gRPC status whose ErrorInfo code is
 * `NG.HookBlocked`) or the server's run paused for input (-32011,
 * `NG.Interrupted`). The signal belongs to the remote run, not to this one:
 * it is an ordinary failure that carries the remote code, so it does not stop
 * or pause the local run, and it is not retried. The public message is the
 * remote's public message. Carrying a remote interrupt into the local run as a
 * native pause is a later phase.
 */
class NEOGRAPH_API RemoteControlFailure : public NodeFailureError {
public:
    /// @p code is "NG.HookBlocked" or "NG.Interrupted"; anything else throws
    /// std::invalid_argument.
    RemoteControlFailure(const std::string& code, const std::string& public_message)
        : NodeFailureError(what_of(code, public_message), checked(code), public_message,
                           false) {}

private:
    static std::string checked(const std::string& code) {
        if (code != "NG.HookBlocked" && code != "NG.Interrupted")
            throw std::invalid_argument(
                "RemoteControlFailure code must be NG.HookBlocked or NG.Interrupted");
        return code;
    }
    static std::string what_of(const std::string& code, const std::string& public_message) {
        return public_message.empty() ? code : code + ": " + public_message;
    }
};

/**
 * @brief A node attempt ran past its `attempt_timeout_ms` (#364).
 *
 * The executor raises it as the cause of an attempt that timed out; node code
 * never throws it. The attempt was cancelled through its own CancelToken (a
 * child of the run's) and whatever it returned or threw afterwards was
 * discarded. When it stopped before its stop deadline, stopped() is true and
 * the failure is NG.Timeout, which is retried and routable. When it did not,
 * its effects are uncertain: the failure is NG.EffectUncertain, which is
 * neither retried nor routed, so the run fails.
 */
class NEOGRAPH_API NodeAttemptTimeout : public std::runtime_error {
public:
    NodeAttemptTimeout(std::string node, int attempt, std::chrono::milliseconds timeout,
                       bool stopped)
        : std::runtime_error(what_of(node, attempt, timeout, stopped)), node_(std::move(node)),
          attempt_(attempt), timeout_(timeout), stopped_(stopped) {}

    /// The node whose attempt timed out.
    const std::string& node() const noexcept { return node_; }
    /// The attempt that timed out: 0 for the first one.
    int attempt() const noexcept { return attempt_; }
    std::chrono::milliseconds timeout() const noexcept { return timeout_; }
    /// The cancelled attempt stopped before its stop deadline.
    bool stopped() const noexcept { return stopped_; }

private:
    static std::string what_of(const std::string& node, int attempt,
                               std::chrono::milliseconds timeout, bool stopped) {
        auto text = "Node '" + node + "' attempt " + std::to_string(attempt + 1) +
                    " timed out after " + std::to_string(timeout.count()) + " ms";
        if (!stopped) text += " and did not stop by its stop deadline; its effects are uncertain";
        return text;
    }

    std::string               node_;
    int                       attempt_ = 0;
    std::chrono::milliseconds timeout_{0};
    bool                      stopped_ = true;
};

/// The record the executor attached to @p error, or null when the executor's
/// retry loop did not throw @p error.
NEOGRAPH_API const NodeFailure* node_failure_of(const NodeExecutionError& error) noexcept;
/// Same for a captured exception: empty unless it is such a NodeExecutionError.
NEOGRAPH_API std::optional<NodeFailure> node_failure_of(const std::exception_ptr& error);

/**
 * @brief Decides the free text a failure record may carry (#364).
 *
 * A node whose retry policy sets `error_text: true` asks for free text in the
 * failure record its failure route writes. The text comes only from typed
 * safe sources (NodeFailure::public_message: NodeFailureError, a Python
 * exception's `public_message` attribute), never from what(). The host's
 * redactor receives the whole record and returns the text to keep; an empty
 * string keeps none, and without a redactor no text is written. The engine
 * then strips C0, bidirectional, zero-width and tag characters and truncates
 * the result to 512 bytes on a UTF-8 boundary. It runs on the executor, once
 * per handled failure, possibly from parallel branches at the same time, so it
 * must be thread-safe; a redactor that throws keeps no text.
 */
using FailureTextRedactor = std::function<std::string(const NodeFailure& failure)>;

/// NG.VisitLimit: the code of a node activated once more than its max_visits.
inline constexpr const char* kVisitLimitCode = "NG.VisitLimit";
/// NG.Aborted: the code of a failure exit that declares none.
inline constexpr const char* kAbortedCode = "NG.Aborted";

/**
 * @brief Dynamic fan-out request (map-reduce pattern).
 *
 * A node can return Send objects to dispatch the same (or different) node
 * multiple times with different inputs. Send targets are joined as one Asio
 * parallel group; CPU work uses multiple threads only when the caller or engine
 * supplies a multi-threaded executor.
 *
 * ## Isolation semantics
 *
 * Each multi-Send worker runs on an **isolated GraphState copy**: channel
 * writes made inside a Send target are scoped to that worker and only
 * merged back (via each channel's reducer) after all siblings finish.
 * Concurrent workers therefore cannot corrupt each other's channel view.
 *
 * This isolation does **NOT** extend to out-of-state side effects. If two
 * Send workers call the same LLM provider instance, hit the same HTTP
 * client, or write to the same file descriptor, they do so concurrently
 * — whatever thread safety those external objects offer is what governs
 * the outcome. Make sure any resource a Send target touches is either
 * thread-safe or scoped per-invocation; a shared provider handle alone
 * does not establish that a custom implementation is concurrency-safe.
 *
 * ## Execution trace
 *
 * Each Send execution is listed in RunResult::execution_trace as
 * "<target_node>[send]", so a node that runs by Send and by an edge shows two
 * kinds of entry. A step lists its ready nodes first, then its Sends in the
 * order they were emitted (the ready nodes' order, then each node's own), not
 * in the order they finished.
 *
 * @code
 * NodeResult result;
 * for (auto& item : work_items) {
 *     result.sends.push_back(Send{"worker_node", {{"item", item}}});
 * }
 * @endcode
 */
struct Send {
    std::string target_node;  ///< Node to dispatch.
    json        input;        ///< Channel writes for that invocation.
    // Filled by GraphEngine when it collects a node's output. User-created
    // Sends leave this empty until they are returned from a node.
    std::string source_node;
};

/**
 * @brief Combined routing override + state update.
 *
 * A node returns a Command to simultaneously update state AND control
 * the next node to execute, overriding normal edge-based routing.
 *
 * @code
 * NodeResult result;
 * result.command = Command{"specific_node", {{"status", "approved"}}};
 * @endcode
 */
struct Command {
    std::string                goto_node;  ///< Next node to execute (overrides edge routing).
    std::vector<ChannelWrite>  updates;    ///< State updates to apply before routing.
};

/**
 * @brief Retry policy for node execution with exponential backoff.
 *
 * When a node fails, the engine retries according to this policy.
 * Delay between retries grows exponentially: delay = initial_delay_ms * backoff_multiplier^attempt,
 * capped at max_delay_ms.
 */
struct RetryPolicy {
    int    max_retries      = 0;       ///< Maximum retry attempts. 0 = no retry.
    int    initial_delay_ms = 100;     ///< Delay before the first retry (milliseconds).
    float  backoff_multiplier = 2.0f;  ///< Multiplier applied to delay after each retry.
    int    max_delay_ms     = 5000;    ///< Maximum delay cap (milliseconds).
    /// Random jitter as a fraction of the computed delay, in [0, 1].
    /// The actual sleep is `delay * (1 + uniform(-jitter_pct, +jitter_pct))`.
    /// Default 0.0 = deterministic backoff (back-compat). Set to ~0.2 in
    /// fan-out scenarios where N parallel branches hit the same upstream
    /// rate-limit; without jitter they all retry in lockstep, producing
    /// thundering-herd 429 second waves.
    float  jitter_pct       = 0.0f;
};

/**
 * @brief Bitfield flags for selecting which events to stream during execution.
 *
 * Combine with bitwise OR to select multiple event types:
 * @code
 * StreamMode mode = StreamMode::EVENTS | StreamMode::TOKENS;
 * @endcode
 */
enum class StreamMode : uint8_t {
    EVENTS   = 0x01,  ///< NODE_START, NODE_END, INTERRUPT, ERROR events.
    TOKENS   = 0x02,  ///< LLM_TOKEN events (streaming tokens).
    VALUES   = 0x04,  ///< Full state snapshot after each super-step.
    UPDATES  = 0x08,  ///< Channel write deltas per node.
    DEBUG    = 0x10,  ///< Internal debug info (retry attempts, routing decisions).
    ALL      = 0xFF   ///< All event types.
};

/// @brief Bitwise OR for StreamMode flags.
/// @param a Left operand.
/// @param b Right operand.
/// @return Combined StreamMode flags.
inline StreamMode operator|(StreamMode a, StreamMode b) {
    return static_cast<StreamMode>(static_cast<uint8_t>(a) | static_cast<uint8_t>(b));
}
/// @brief Bitwise AND for StreamMode flags.
/// @param a Left operand.
/// @param b Right operand.
/// @return Intersection of StreamMode flags.
inline StreamMode operator&(StreamMode a, StreamMode b) {
    return static_cast<StreamMode>(static_cast<uint8_t>(a) & static_cast<uint8_t>(b));
}
/// @brief Check if a specific stream mode flag is set.
/// @param flags The combined StreamMode bitfield.
/// @param test The flag to test for.
/// @return True if the flag is set.
inline bool has_mode(StreamMode flags, StreamMode test) {
    return static_cast<uint8_t>(flags & test) != 0;
}

/**
 * @brief A static edge connecting two nodes.
 */
struct Edge {
    std::string from;  ///< Source node name.
    std::string to;    ///< Destination node name.
};

/**
 * @brief A conditional edge with runtime routing based on state.
 *
 * The condition function is looked up in ConditionRegistry by name,
 * and its return value is matched against the routes map.
 */
struct ConditionalEdge {
    std::string from;                                ///< Source node name.
    std::string condition;                           ///< Condition function name in ConditionRegistry.
    std::map<std::string, std::string> routes;       ///< Mapping of condition result to destination node.
    std::optional<json> config;                      ///< Optional config passed to a condition factory.
};

/// Reserved route key selected when an open/unspecified condition returns no
/// exact match. Omitting it makes an unknown label a runtime error.
constexpr const char* DEFAULT_ROUTE = "default";
class GraphRegistry;


/**
 * @brief Dependency injection context passed to nodes during construction.
 *
 * Provides the LLM provider, available tools, model name, and any
 * extra configuration a node might need.
 */
struct NodeContext {
    std::shared_ptr<Provider> provider;    ///< LLM provider for making completions.
    /// Owned tool collection, shared cheaply across copies of this context,
    /// the compiled graph, and the linked engine. Assignment replaces the
    /// context's selection without invalidating earlier compiled engines.
    /// Factories may use tools.view() for temporary raw-pointer lookup.
    ToolSet                   tools;
    std::string               model;       ///< Model name override (empty = use provider default).
    std::string               instructions; ///< System prompt / instructions for the LLM.
    json                      extra_config; ///< Additional configuration (node-type specific).
    /// Non-executable metadata for an admitted node's exact Tool requirements.
    /// Program brokered factories receive this without raw Tool pointers.
    std::vector<ChatTool>    tool_definitions;
    /// Identity metadata for an admitted Provider requirement. Brokered
    /// Program factories receive this without the executable Provider pointer.
    std::string              provider_name;
    /// Construction-only registry snapshot inherited by built-in subgraphs.
    std::shared_ptr<const GraphRegistry> registry;
    ProviderControls provider_controls; ///< Explicit typed admission controls, including finite output cap.
};

/**
 * @brief An event emitted during graph execution for streaming.
 */
struct GraphEvent {
    /// Event type enumeration.
    enum class Type {
        NODE_START,     ///< A node began execution.
        NODE_END,       ///< A node finished execution.
        LLM_TOKEN,      ///< A token was received from the LLM.
        CHANNEL_WRITE,  ///< A value was written to a channel.
        INTERRUPT,      ///< Execution was interrupted (HITL).
        ERROR           ///< An error occurred during execution.
    };
    Type        type;       ///< The event type.
    std::string node_name;  ///< Name of the node that generated this event.
    json        data;       ///< Event-specific data payload.
};

/// Typed view of a node-start event. `data` preserves extension fields.
struct NodeStartEvent {
    std::string        node_name;
    std::optional<int> retry_attempt;
    json               data;
};

/// Typed view of a node-end event. `data` preserves extension fields.
struct NodeEndEvent {
    std::string                node_name;
    std::optional<std::string> command_goto;
    std::size_t                send_count = 0;
    json                       data;
};

/// Typed LLM token event.
struct LlmTokenEvent {
    std::string node_name;
    std::string token;
};

/// Typed channel update event.
struct ChannelWriteEvent {
    std::string node_name;
    std::string channel;
    json        value;
};

/// Full serialized state emitted for StreamMode::VALUES.
struct StateSnapshotEvent {
    json state;
};

/// Routing decision emitted for StreamMode::DEBUG.
struct RoutingEvent {
    std::optional<std::string> command_goto;
    std::vector<std::string>   next_nodes;
    std::optional<int>         step;
    json                       data;
};

/// Dynamic Send batch emitted for StreamMode::DEBUG.
struct SendDispatchEvent {
    std::vector<Send> sends;
};

/// Typed HITL interrupt event. `data` remains available for custom metadata.
struct InterruptEvent {
    std::string                node_name;
    std::optional<std::string> phase;
    std::optional<std::string> checkpoint_id;
    json                       data;
};

/// Typed execution error event. `data` preserves retry diagnostics.
struct ErrorEvent {
    std::string node_name;
    std::string message;
    json        data;
};

/// Escape hatch for malformed input or payload shapes added by future versions.
struct RawGraphEvent {
    GraphEvent event;
};

using TypedGraphEvent = std::variant<NodeStartEvent,
                                     NodeEndEvent,
                                     LlmTokenEvent,
                                     ChannelWriteEvent,
                                     StateSnapshotEvent,
                                     RoutingEvent,
                                     SendDispatchEvent,
                                     InterruptEvent,
                                     ErrorEvent,
                                     RawGraphEvent>;

/**
 * @brief Convert the stable GraphEvent wire shape to an owning typed event.
 *
 * Existing JSON and callback contracts remain canonical. Sentinel debug events
 * (`__state__`, `__routing__`, and `__send__`) receive dedicated alternatives;
 * malformed or unknown payloads are returned as RawGraphEvent instead of
 * throwing from a streaming callback.
 */
NEOGRAPH_API TypedGraphEvent to_typed_event(const GraphEvent& event);

/// Callback for receiving graph execution events.
/// @param event The graph event to process.
using GraphStreamCallback = std::function<void(const GraphEvent&)>;

/// Callback for the additive typed event view.
using TypedGraphStreamCallback = std::function<void(const TypedGraphEvent&)>;

/// @brief Adapt a typed callback to the existing GraphStreamCallback surface.
inline GraphStreamCallback adapt_typed_stream(TypedGraphStreamCallback callback) {
    if (!callback) return {};
    return [callback = std::move(callback)](const GraphEvent& event) {
        callback(to_typed_event(event));
    };
}

/**
 * @brief Extended result returned by node execution.
 *
 * Wraps channel writes with optional Command (routing override) and
 * Send (dynamic fan-out) directives. Backward-compatible: constructing
 * from a plain vector of ChannelWrite produces a NodeResult with no
 * Command or Send.
 */
struct NodeResult {
    std::vector<ChannelWrite> writes;          ///< Channel writes from this node.
    std::optional<Command>    command;          ///< If set, overrides edge-based routing.
    std::vector<Send>         sends;           ///< If non-empty, triggers dynamic fan-out.

    NodeResult() = default;

    /// @brief Construct from plain channel writes (backward compatible).
    /// @param w Vector of channel writes.
    NodeResult(std::vector<ChannelWrite> w) : writes(std::move(w)) {}
};

/**
 * @brief Condition function signature for conditional edge routing.
 * @param state The current graph state to evaluate.
 * @return A string key that is matched against ConditionalEdge::routes.
 */
using ConditionFn = std::function<std::string(const GraphState&)>;
using ConditionFactoryFn = std::function<ConditionFn(const json& config)>;

/// Special node name representing the graph entry point.
constexpr const char* START_NODE = "__start__";
/// Special node name representing the graph exit point.
constexpr const char* END_NODE   = "__end__";

} // namespace neograph::graph

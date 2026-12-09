/**
 * @file tool_execution.h
 * @brief Resource-aware, coroutine-safe execution boundary for tools.
 *
 * A Tool is an untrusted unit of work from the scheduler's perspective: an
 * implementation may suspend, block, mutate an external system, or hold a
 * process-wide resource.  This contract keeps admission separate from Tool's
 * historical synchronous interface.  Every dispatcher enters through a
 * ToolExecutionController; the controller applies a named policy, obtains a
 * lease from a fair FIFO resource arbiter, and only then invokes the tool.
 *
 * The default policy is deliberately conservative: calls with the same tool
 * name are keyed-exclusive, while different tools may overlap.  Hosts that
 * know a tool is re-entrant or that a concrete resource supports N sessions
 * must opt in through ToolExecutionPolicyRegistry.  A policy never grants
 * more concurrency implicitly.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/host_admission.h>
#include <neograph/json.h>
#include <asio/awaitable.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace neograph {
class Tool;
struct ToolExecutionContext;

namespace graph {
class CancelToken;
}

/** How an admitted invocation enters a Tool implementation. */
enum class ToolExecutionImplementation : std::uint8_t {
    /// Call Tool::execute_async. The base implementation offloads sync work.
    NativeAsync,
    /// Invoke Tool::execute on the bounded blocking executor explicitly. A
    /// build without threads refuses it with SynchronousToolUnavailable.
    BlockingThread,
    /// Launch a ProcessTool in its own process group on the blocking bridge.
    BlockingProcess,
};

/** Terminal state returned by the typed tool-execution surface. */
enum class ToolTerminalStatus : std::uint8_t {
    Succeeded,
    Failed,
    CancelledBeforeStart,
    CancellationRequested,
    Expired,
    TimedOut,
    Killed,
    InputRequired,
    ReconciliationRequired,
    Rejected,
};

NEOGRAPH_API std::string_view to_string(ToolTerminalStatus status) noexcept;
NEOGRAPH_API ToolTerminalStatus tool_terminal_status_from_string(std::string_view value);

/// The statuses of a call that never started: the run was cancelled first,
/// its deadline or queue wait ran out, or admission refused it. Such a call
/// performed no effect; a ToolEffectBroker records it as terminal with no
/// effect and frees its slot.
inline bool tool_call_not_started(ToolTerminalStatus status) noexcept {
    return status == ToolTerminalStatus::CancelledBeforeStart ||
           status == ToolTerminalStatus::Expired || status == ToolTerminalStatus::Rejected;
}

/** One stable result contract for native async and blocking Tool bridges. */
struct NEOGRAPH_API ToolExecutionResult {
    ToolTerminalStatus status = ToolTerminalStatus::Failed;
    std::string output;
    std::string error;
    bool retryable = false;
    bool effect_uncertain = false;
    /// Exit status of a completed process bridge, when a child was launched.
    std::optional<int> exit_code;
    /// Signal that terminated a process bridge, when applicable.
    std::optional<int> signal_number;
    /// True when the bridge stopped after hitting the policy output limit.
    bool output_truncated = false;
    /// The tool's service refused the call before running it (the tool threw
    /// a ToolRequestRefusal), so nothing ran; `retryable` says whether the
    /// same call may succeed when sent again.
    bool refused = false;

    [[nodiscard]] bool succeeded() const noexcept {
        return status == ToolTerminalStatus::Succeeded;
    }
};

/**
 * Thrown by the throwing facade ToolExecutionController::execute_async for
 * every terminal status except Succeeded and the two cancellation statuses
 * (which throw graph::CancelledException): it carries the whole typed result.
 * The node failure classifier reads it: an uncertain effect is
 * NG.EffectUncertain, a timed-out or expired call NG.Timeout, anything else
 * an ordinary failure, which is not retried when the call was refused
 * (`refused`) and the refusal is not retryable.
 */
class NEOGRAPH_API ToolExecutionError : public std::runtime_error {
public:
    explicit ToolExecutionError(ToolExecutionResult result);
    [[nodiscard]] const ToolExecutionResult& result() const noexcept { return result_; }
    [[nodiscard]] ToolTerminalStatus status() const noexcept { return result_.status; }

private:
    ToolExecutionResult result_;
};

/**
 * What an exception says when the call it ended is known not to have run: the
 * service that hosts the tool refused the request before executing it, such as
 * an MCP JSON-RPC protocol error for invalid params or a gRPC
 * `INVALID_ARGUMENT`. The outcome is known, so the ToolExecutionController
 * reports a plain `failed` result that is not effect-uncertain whatever the
 * tool's execution policy says, where any other exception from a started call
 * is `reconciliation_required` unless the policy rules out an effect. The
 * exception's message is the text the model reads.
 *
 * ToolRequestRejected is the ready-made exception. An exception type that has
 * a base of its own to keep, such as mcp::MCPError, adds this interface
 * instead. The node failure classifier reads such an exception as an ordinary
 * failure that is retried only when `retryable()` is true.
 */
class NEOGRAPH_API ToolRequestRefusal {
public:
    virtual ~ToolRequestRefusal();

    /// Whether sending the same request again may succeed. A request refused
    /// for its content does not: the model has to change it.
    [[nodiscard]] virtual bool retryable() const noexcept = 0;
};

/** Thrown by a Tool that knows its call did not run (see ToolRequestRefusal). */
class NEOGRAPH_API ToolRequestRejected : public std::runtime_error, public ToolRequestRefusal {
public:
    explicit ToolRequestRejected(const std::string& message, bool retryable = false);
    ~ToolRequestRejected() override;
    [[nodiscard]] bool retryable() const noexcept override { return retryable_; }

private:
    bool retryable_;
};

/**
 * The default Tool::execute_async and the BlockingThread policy run a synchronous Tool::execute on a pool of worker
 * threads and resume the caller on its executor. A build without threads (NEOGRAPH_THREADS=OFF, the default on
 * WebAssembly) has no workers, so the call is refused with this type before anything is queued, instead of waiting
 * for a thread that never starts. Override Tool::execute_async, or derive from AsyncTool, to use the tool there.
 *
 * The tool did not run: it is a ToolRequestRefusal that is not retryable, so the ToolExecutionController reports a
 * `failed` result that is refused and whose effect is not uncertain. It is also a graph::ConfigurationFailure:
 * running it again reproduces it.
 */
class NEOGRAPH_API SynchronousToolUnavailable final : public std::runtime_error,
                                                      public graph::ConfigurationFailure,
                                                      public ToolRequestRefusal {
public:
    SynchronousToolUnavailable();
    ~SynchronousToolUnavailable() override;
    [[nodiscard]] bool retryable() const noexcept override { return false; }
};

/** Explicit effect classification used to decide retry and recovery behavior. */
enum class ToolEffectClass : std::uint8_t {
    Unknown,
    ReadOnly,
    ExternalRead,
    WorkspaceWrite,
    ExternalWrite,
};

enum class ToolIdempotency : std::uint8_t {
    Unknown,
    Idempotent,
    Conditional,
    NonIdempotent,
};

/** Scheduler concurrency semantics for one policy-derived resource key. */
enum class ToolConcurrency : std::uint8_t {
    /// No arbiter lease. Only safe for a host-declared re-entrant tool.
    Reentrant,
    /// One active invocation for each derived resource key.
    KeyedExclusive,
    /// One process-wide invocation regardless of argument-derived aliases.
    Exclusive,
    /// Up to capacity active invocations for each derived resource key.
    Capacity,
    /// One in-flight invocation per key; concurrent callers share its result.
    SingleFlight,
    /// The external service owns concurrency; enforce the declared local capacity.
    ExternalLimited,
};
/** Stable request identity used for resource accounting and audit correlation. */
struct ToolExecutionIdentity {
    /// Stable caller or tenant scope. Empty is normalized to "anonymous".
    std::string owner_scope;
    /// Durable root Program run identity, when the call originated in Program.
    std::string root_run_id;
    /// Current graph thread identity, when available.
    std::string thread_id;
    /// Host-generated request/correlation identifier, when available.
    std::string request_id;
};

/** Exact host authorization for one invocation of mediated Tool dispatch. */
struct ToolEffectGrantIdentity {
    std::string program_version_id;
    std::string operation_id;
    std::string grant_id;
    /// Retry provenance; advancing attempt must not change the logical call slot.
    std::uint64_t attempt = 0;
    std::string binding_fingerprint;
};

/**
 * Host-owned policy for a named tool.
 *
 * resource_key_template is a literal with only these substitutions:
 * `{tool}`, `{owner}`, `{root}`, `{thread}`, and `{arg:name}`.  Argument
 * substitutions accept scalar JSON values only; missing or structured values
 * fail closed instead of silently collapsing unrelated resources together.
 */
struct ToolExecutionPolicy {
    static constexpr std::uint32_t SCHEMA_VERSION = 2;
    /// The default of error_limit_bytes.
    static constexpr std::size_t DEFAULT_ERROR_LIMIT_BYTES = 2048;

    std::uint32_t schema_version = SCHEMA_VERSION;
    std::string   policy_id;
    std::string   policy_source{"host-default"};
    std::string   policy_hash;
    ToolExecutionImplementation implementation = ToolExecutionImplementation::NativeAsync;
    ToolConcurrency concurrency = ToolConcurrency::KeyedExclusive;
    std::uint32_t capacity = 1;
    std::uint32_t max_pending = 128;
    std::chrono::milliseconds queue_timeout{60'000};
    std::chrono::milliseconds execution_timeout{0};
    bool cancellable = true;
    ToolEffectClass effect = ToolEffectClass::Unknown;
    ToolIdempotency idempotency = ToolIdempotency::Unknown;
    std::uint32_t retry_max_attempts = 1;
    std::chrono::milliseconds retry_backoff{0};
    std::size_t output_limit_bytes = 16U * 1024U * 1024U;
    /// The most bytes of error text a failed call carries (ToolExecutionResult::error,
    /// and so the `error` of the tool message the model reads). A tool's
    /// exception can embed a response body or a payload, so longer text is cut
    /// on a code-point boundary and ends with a marker; the result, marker
    /// included, is at most this long. validate() accepts 1 byte to 1 MiB.
    std::size_t error_limit_bytes = DEFAULT_ERROR_LIMIT_BYTES;
    std::string resource_key_template{"tool:{tool}"};
    /**
     * Host-wide reservation held while the tool implementation executes. For
     * non-reentrant policies it is acquired after tool-resource arbitration,
     * so a queued request never occupies host capacity.
     */
    HostResourceVector host_resources;
    std::uint8_t host_priority = 0;
    std::uint8_t priority_ceiling = 255;
    std::uint8_t fairness_weight = 1;

    /// Throws std::invalid_argument for a malformed or unsafe policy.
    NEOGRAPH_API void validate() const;
};

/** One admission request to the fair resource arbiter. */
struct ResourceRequest {
    std::string resource_key;
    std::string owner_scope;
    std::uint32_t capacity = 1;
    std::uint32_t max_pending = 128;
    std::chrono::milliseconds queue_timeout{60'000};
    std::uint8_t priority = 0;
    std::uint8_t fairness_weight = 1;
};

namespace detail {
class ResourceArbiterImpl;

/// Shared bounded executor used only by synchronous Tool fallbacks.
asio::awaitable<std::string> execute_blocking_tool_async(Tool& tool, json arguments);
/// ProcessTool bridge. It returns stdout/stderr and throws a typed bridge
/// exception for timeout, cancellation, input-required, or non-zero exit.
asio::awaitable<std::string> execute_process_tool_async(
    Tool& tool, json arguments, ToolExecutionContext context,
    std::size_t output_limit_bytes, std::chrono::milliseconds timeout);
} // namespace detail

/** RAII proof that the caller owns one ResourceArbiter capacity slot. */
class NEOGRAPH_API ResourceLease final {
public:
    ResourceLease() = default;
    ResourceLease(const ResourceLease&) = delete;
    ResourceLease& operator=(const ResourceLease&) = delete;
    ResourceLease(ResourceLease&& other) noexcept;
    ResourceLease& operator=(ResourceLease&& other) noexcept;
    ~ResourceLease() noexcept;

    [[nodiscard]] bool held() const noexcept;
    [[nodiscard]] std::string_view resource_key() const noexcept;
    void release() noexcept;

private:
    friend class ResourceArbiter;
    friend class detail::ResourceArbiterImpl;
    ResourceLease(std::shared_ptr<detail::ResourceArbiterImpl> impl,
                  std::string resource_key) noexcept;

    std::shared_ptr<detail::ResourceArbiterImpl> impl_;
    std::string resource_key_;
};

/**
 * Thread-safe FIFO resource arbiter.
 *
 * A waiter is removed when its cancellation token is observed or when its
 * queue deadline expires. Granted leases retain the implementation, so
 * releasing a lease remains safe during host teardown.
 */
class NEOGRAPH_API ResourceArbiter final {
public:
    ResourceArbiter();
    ~ResourceArbiter();
    ResourceArbiter(const ResourceArbiter&) = delete;
    ResourceArbiter& operator=(const ResourceArbiter&) = delete;

    asio::awaitable<ResourceLease> acquire_async(
        ResourceRequest request,
        std::shared_ptr<graph::CancelToken> cancel_token = {});

private:
    std::shared_ptr<detail::ResourceArbiterImpl> impl_;
};

/** Thread-safe named policy registry owned by an application host. */
class NEOGRAPH_API ToolExecutionPolicyRegistry final {
public:
    ToolExecutionPolicyRegistry();
    ~ToolExecutionPolicyRegistry();
    ToolExecutionPolicyRegistry(const ToolExecutionPolicyRegistry&) = delete;
    ToolExecutionPolicyRegistry& operator=(const ToolExecutionPolicyRegistry&) = delete;

    /// Replaces the policy for one exact tool name after validating it.
    void upsert(std::string tool_name, ToolExecutionPolicy policy);
    void erase(std::string_view tool_name);
    void set_default(ToolExecutionPolicy policy);
    [[nodiscard]] ToolExecutionPolicy resolve(std::string_view tool_name) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

struct ToolExecutionControllerConfig {
    std::shared_ptr<ToolExecutionPolicyRegistry> policies;
    std::shared_ptr<ResourceArbiter> arbiter;
    /**
     * Optional host-wide resource boundary. Absent preserves legacy direct
     * embedding behavior; a configured controller admits every path routed
     * through this ToolExecutionController.
     */
    std::shared_ptr<HostAdmissionController> host_admission;
};

/**
 * The single tool execution boundary shared by Agent and graph dispatch.
 *
 * A controller is intentionally host-shareable: injecting the same instance
 * into independently constructed engines makes their resource keys compete in
 * one queue rather than accidentally granting each engine a private limit.
 */
class NEOGRAPH_API ToolExecutionController final {
public:
    explicit ToolExecutionController(ToolExecutionControllerConfig config = {});
    ~ToolExecutionController();
    ToolExecutionController(const ToolExecutionController&) = delete;
    ToolExecutionController& operator=(const ToolExecutionController&) = delete;

    /**
     * Typed terminal contract shared by all tool implementations.
     *
     * Every failure becomes a typed result, cancellation included
     * (CancelledBeforeStart / CancellationRequested), except the run control
     * signals that tool code can raise: HookBoundaryBlocked and
     * graph::NodeInterrupt propagate unchanged, so no caller can turn them
     * into a result a model reads. A call that would start at or after
     * `context.deadline` is Expired; the deadline also bounds the queue wait.
     * A system error from tool code after it started is an ordinary failure.
     * Output and error text are well-formed UTF-8. See "Tool failure
     * contract" in the reference.
     */
    asio::awaitable<ToolExecutionResult> execute_result_async(
        Tool& tool, json arguments, ToolExecutionContext context);

    /**
     * Throwing facade over execute_result_async: the output on success,
     * graph::CancelledException for CancelledBeforeStart and
     * CancellationRequested, and ToolExecutionError, which carries the whole
     * ToolExecutionResult, for every other status. HookBoundaryBlocked and
     * graph::NodeInterrupt from tool code propagate unchanged, as from
     * execute_result_async.
     */
    asio::awaitable<std::string> execute_async(Tool& tool,
                                               json arguments,
                                               ToolExecutionContext context);

    [[nodiscard]] std::shared_ptr<ToolExecutionPolicyRegistry> policies() const;
    [[nodiscard]] std::shared_ptr<ResourceArbiter> arbiter() const;
    [[nodiscard]] std::shared_ptr<HostAdmissionController> host_admission() const;

private:
    friend class NativeHookExecutionAdapter;
    /// A Hook target's attempt: as execute_result_async, except that an
    /// attempt that timed out is final whatever retry_max_attempts allows,
    /// because the timed-out target may still be running.
    asio::awaitable<ToolExecutionResult> execute_hook_target_async(
        Tool& tool, json arguments, ToolExecutionContext context);
    asio::awaitable<ToolExecutionResult> execute_result_async(
        Tool& tool, json arguments, ToolExecutionContext context, bool retry_after_timeout);

    class Impl;
    std::unique_ptr<Impl> impl_;
};

/** Process-default conservative controller for legacy callers. */
NEOGRAPH_API std::shared_ptr<ToolExecutionController> default_tool_execution_controller();

} // namespace neograph

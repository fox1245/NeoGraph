// Engine surface: GraphEngine.compile(), .run(), .run_stream() with
// Python callback, .get_state(), .update_state(), .set_worker_count().
//
// The async surface:
//   .run_async(cfg)               -> awaitable[RunResult]
//   .run_stream_async(cfg, cb)    -> awaitable[RunResult]
//   .resume_async(thread_id, ...) -> awaitable[RunResult]
//
// Async bridge architecture:
//
//   Python side                C++ side
//   -----------                ---------
//   await engine.run_async(cfg)
//       │
//       ▼
//   asyncio.Future <───────── loop.call_soon_threadsafe(fut.set_result, …)
//       ▲                      ▲
//       │                      │ completion callback
//       │                      │ (runs on asio worker, GIL acquired)
//       │                      │
//       │                  ┌───┴────────────┐
//       │                  │ asio coroutine │
//       │                  │ engine.run_async(cfg)
//       │                  └───────▲────────┘
//       │                          │ asio::co_spawn
//       │                          │
//       │                  ┌───────┴───────────┐
//       │                  │ AsyncRuntime      │
//       │                  │ (singleton:       │
//       │                  │  io_context +     │
//       │                  │  worker thread)   │
//       │                  └───────────────────┘
//       │
//   loop.run_until_complete(...) ─── asyncio loop on user's Python thread
//
// Two threads per call: the user's asyncio thread (where the await
// happens) and the asio worker thread (where the engine coroutine
// runs). The bridge uses `loop.call_soon_threadsafe` to hop the
// completion back. GIL is acquired on the asio side before any
// Python ops, including freeing the captured Future / loop refs.

#include "async_runtime.h"
#include "failure_text_redactor.h"
#include "interpreter_exit.h"
#include "json_bridge.h"
#include "opaque_types.h"
#include "provider_bridge.h"

#include <neograph/async/run_sync.h>
#include <neograph/graph/cancel.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/loader.h>
#include <neograph/graph/state.h>
#include <neograph/graph/store.h>
#include <neograph/graph/types.h>
#include <neograph/runtime_interposition_controller.h>
#include <neograph/tool_dispatch.h>
#include <neograph/tool_effect_broker.h>
#include <neograph/tool_execution.h>

#ifdef NEOGRAPH_PYBIND_HAS_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#endif

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#endif

#include <asio/cancellation_signal.hpp>
#include <asio/co_spawn.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include <pybind11/pybind11.h>
#include <pybind11/functional.h>
#include <pybind11/stl.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace py = pybind11;

namespace neograph::pybind {

namespace {

sp::runtime::SteadyTime metadata_deadline(py::handle timeout_ms) {
    const auto timeout = PyLong_AsUnsignedLongLong(timeout_ms.ptr());
    if (PyErr_Occurred()) throw py::error_already_set();
    const auto now = std::chrono::steady_clock::now();
    const auto maximum = std::chrono::duration_cast<std::chrono::milliseconds>(
        sp::runtime::SteadyTime::max() - now).count();
    if (timeout > static_cast<std::uint64_t>(maximum))
        throw py::value_error("timeout_ms exceeds the remaining steady-clock range");
    return now + std::chrono::milliseconds(static_cast<std::int64_t>(timeout));
}

class PyCheckpointStore : public neograph::graph::CheckpointStore {
public:
    using CheckpointStore::CheckpointStore;
    using CheckpointStore::save;
    using CheckpointStore::delete_thread;
    using CheckpointStore::put_writes;
    using CheckpointStore::clear_writes;

    void save(const neograph::graph::Checkpoint& cp) override {
        PYBIND11_OVERRIDE_PURE(void, CheckpointStore, save, cp);
    }

    std::optional<neograph::graph::Checkpoint>
    load_latest(const std::string& thread_id) override {
        PYBIND11_OVERRIDE_PURE(std::optional<neograph::graph::Checkpoint>,
                               CheckpointStore, load_latest, thread_id);
    }

    std::optional<neograph::graph::Checkpoint>
    load_by_id(const std::string& id) override {
        PYBIND11_OVERRIDE_PURE(std::optional<neograph::graph::Checkpoint>,
                               CheckpointStore, load_by_id, id);
    }

    std::vector<neograph::graph::Checkpoint>
    list(const std::string& thread_id, int limit) override {
        PYBIND11_OVERRIDE_PURE(std::vector<neograph::graph::Checkpoint>,
                               CheckpointStore, list, thread_id, limit);
    }

    void delete_thread(const std::string& thread_id) override {
        PYBIND11_OVERRIDE_PURE(void, CheckpointStore, delete_thread, thread_id);
    }

    bool requires_managed_budget(const std::string& thread_id) override {
        PYBIND11_OVERRIDE(bool, CheckpointStore, requires_managed_budget, thread_id);
    }

    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const neograph::graph::PendingWrite& write) override {
        PYBIND11_OVERRIDE(void, CheckpointStore, put_writes,
                          thread_id, parent_checkpoint_id, write);
    }

    std::vector<neograph::graph::PendingWrite>
    get_writes(const std::string& thread_id,
               const std::string& parent_checkpoint_id) override {
        PYBIND11_OVERRIDE(std::vector<neograph::graph::PendingWrite>,
                          CheckpointStore, get_writes,
                          thread_id, parent_checkpoint_id);
    }

    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        PYBIND11_OVERRIDE(void, CheckpointStore, clear_writes,
                          thread_id, parent_checkpoint_id);
    }
};

// Inspect captured Python values without consuming their restore state. Native
// causes still use the registered translators; nested NodeExecutionError causes
// therefore retain the same original Python exception on repeated inspection.
py::object exception_ptr_to_python(std::exception_ptr eptr) {
    return provider_cause(eptr);
}

// C++ callers receive NodeExecutionError as a typed envelope. Python callers
// retain the original exception object and traceback, with graph context added
// as structured attributes instead of changing its type, args, or message.
void translate_node_execution_error(std::exception_ptr eptr) {
    try {
        if (eptr) std::rethrow_exception(eptr);
    } catch (const graph::NodeExecutionError& error) {
        try {
            py::object original = exception_ptr_to_python(error.cause());
            auto add_context = [&](const char* preferred, const char* fallback,
                                   py::object value) {
                int has_preferred = PyObject_HasAttrString(original.ptr(), preferred);
                if (has_preferred < 0) {
                    PyErr_Clear();
                    has_preferred = 1;
                }
                const char* name = has_preferred ? fallback : preferred;
                int has_name = PyObject_HasAttrString(original.ptr(), name);
                if (has_name < 0) {
                    PyErr_Clear();
                    return;
                }
                if (has_name) return;

                py::str key(name);
                // BaseException instances have a writable dictionary. Use the
                // generic setter so a custom __setattr__ cannot replace the
                // original graph failure with its own AttributeError.
                if (PyObject_GenericSetAttr(original.ptr(), key.ptr(),
                                            value.ptr()) != 0) {
                    PyErr_Clear();
                }
            };
            add_context("node_name", "_neograph_node_name",
                        py::str(error.node_name()));
            add_context("attempts", "_neograph_attempts",
                        py::int_(error.attempts()));
            PyErr_SetObject(reinterpret_cast<PyObject*>(Py_TYPE(original.ptr())),
                            original.ptr());
        } catch (py::error_already_set& translated) {
            translated.restore();
        }
    }
}

// ── Plumbing shared by the run, stream and resume entry points ───────────────

using neograph::graph::CancelToken;
using neograph::graph::GraphEngine;
using neograph::graph::GraphEvent;
using neograph::graph::GraphStreamCallback;
using neograph::graph::RunConfig;
using neograph::graph::RunMetadata;
using neograph::graph::RunResult;

// The ``metadata`` argument of an entry point. Absent means the defaults. Converting the argument copies the
// caller's RunMetadata, so changing that object after the call does not reach a run that has begun.
RunMetadata metadata_or_default(std::optional<RunMetadata> metadata) {
    return metadata ? std::move(*metadata) : RunMetadata{};
}

// The stream callback of a synchronous entry point. The engine calls it on the thread that drives the run and may
// copy it into fan-out workers, so the Python callable lives in a shared_ptr whose last owner takes the GIL to
// drop it. A callback that raises does not stop the run: the callback observes the run, it does not steer it. The
// exception goes to sys.unraisablehook, which prints it to stderr by default. PyErr_Print would exit the process
// for SystemExit, and the error that pybind11 catches has already left the error indicator, so PyErr_Print alone
// printed nothing.
GraphStreamCallback sync_stream_callback(std::optional<py::function> callback) {
    if (!callback) return {};
    auto held = std::shared_ptr<py::function>(
        new py::function(std::move(*callback)), &delete_with_gil<py::function>);
    return [held](const GraphEvent& event) {
        py::gil_scoped_acquire acquire;
        try {
            (*held)(event);
        } catch (py::error_already_set& error) {
            error.restore();
            PyErr_WriteUnraisable(held->ptr());
        }
    };
}

// The stream callback of an asyncio entry point. The engine emits on the asio worker; each event hops to the
// loop thread through call_soon_threadsafe, where the callable runs. The event is copied so the queued call sees
// a stable object after the emit returns.
GraphStreamCallback async_stream_callback(
    const std::shared_ptr<py::object>& loop, std::optional<py::function> callback) {
    if (!callback) return {};
    auto held = std::shared_ptr<py::function>(
        new py::function(std::move(*callback)), &delete_with_gil<py::function>);
    return [held, loop](const GraphEvent& event) {
        py::gil_scoped_acquire acquire;
        try {
            if (loop->attr("is_closed")().cast<bool>()) return;
            loop->attr("call_soon_threadsafe")(*held, py::cast(GraphEvent(event)));
        } catch (const py::error_already_set&) {
            PyErr_Clear();
        }
    };
}

// The Future an asyncio entry point returns and the loop it belongs to, held so that the asio worker can drop
// them without owning the GIL.
struct AsyncCall {
    std::shared_ptr<py::object> future;
    std::shared_ptr<py::object> loop;
};

// Creates the Future on the running loop and ties its cancellation to the run: the config's cancel token (the
// caller's, or one made here) is cancelled when the Future is. GraphEngine forks one child of it per operation,
// so the cancel reaches the super-step loop and the cooperative stop token of an in-flight SDK request. It is not
// a provider-side acknowledgement or evidence of zero usage.
AsyncCall begin_async_call(RunConfig& config) {
    py::object loop = py::module_::import("asyncio").attr("get_running_loop")();
    py::object future = loop.attr("create_future")();
    if (!config.cancel_token) config.cancel_token = std::make_shared<CancelToken>();
    py::cpp_function on_done([token = config.cancel_token](py::object finished) {
        try {
            if (finished.attr("cancelled")().cast<bool>()) token->cancel();
        } catch (const py::error_already_set&) {
            PyErr_Clear();
        }
    });
    future.attr("add_done_callback")(on_done);
    return {hold_py(std::move(future)), hold_py(std::move(loop))};
}

// What an in-flight coroutine reads: the engine and the Python wrapper that owns dynamic attributes pinning
// Python-defined Store / CheckpointStore trampolines. The C++ shared_ptr alone does not preserve those overrides.
struct EngineLease {
    std::shared_ptr<GraphEngine> engine;
    std::shared_ptr<py::object> wrapper;
};

std::shared_ptr<EngineLease> lease_engine(py::object self_obj) {
    auto engine = self_obj.cast<std::shared_ptr<GraphEngine>>();
    return std::make_shared<EngineLease>(EngineLease{std::move(engine), hold_py(std::move(self_obj))});
}

// Runs `run` on the asio runtime and resolves the call's Future with its outcome (or its exception). `keep`
// stays alive until the completion handler has run.
void spawn_on_runtime(AsyncCall call, std::shared_ptr<void> keep, asio::awaitable<RunResult> run) {
    asio::co_spawn(
        AsyncRuntime::executor(), std::move(run),
        [call, keep](std::exception_ptr error, RunResult result) {
            resolve_future_async(call.future, call.loop, error, std::move(result));
        });
}

} // namespace

void close_async_runtime() { AsyncRuntime::close_if_started(); }

void init_graph(py::module_& m) {
    using namespace neograph::graph;

    py::register_exception_translator(&translate_node_execution_error);

    // A scoped registry exports its effective built-in + local palette;
    // the no-argument convenience form intentionally retains global behavior.
    m.def("export_schema",
        [](std::shared_ptr<GraphRegistry> registry) {
            return json_to_py(registry ? registry->export_effective_schema()
                                       : NodeFactory::instance().export_schema());
        },
        py::arg("registry") = nullptr,
        "Return the topology schema for the selected registry (or the legacy global palette).");

    // ── Async-bridge safe-resolve helpers ────────────────────────────────
    //
    // Hand these to `loop.call_soon_threadsafe` instead of raw
    // `future.set_result` / `future.set_exception`. They guard against
    // resolving a future that the user already cancelled — the textbook
    // case is a frontend AbortController firing every keystroke (300 ms
    // debounce) under FastAPI SSE: `request.is_disconnected()` cancels
    // the asyncio task, the C++ engine worker still finishes the run,
    // and the completion lambda races to set_result on a now-cancelled
    // future, raising InvalidStateError on the loop thread.
    //
    // Bound here (rather than in a `_async_bridge.py` module) so the
    // resolve path stays inside the `_neograph` extension — one fewer
    // import to keep in sync, and the helpers are available before any
    // user code can call run_async.
    m.def("_safe_set_future_result",
        [](py::object fut, py::object value) {
            if (!fut.attr("done")().cast<bool>()) {
                fut.attr("set_result")(value);
            }
        },
        py::arg("future"),
        py::arg("value"),
        "Internal: cancel-safe peer of Future.set_result. No-op when "
        "the future is already done/cancelled (raised "
        "InvalidStateError pre-fix).");

    m.def("_safe_set_future_exception",
        [](py::object fut, py::object exc) {
            if (!fut.attr("done")().cast<bool>()) {
                fut.attr("set_exception")(exc);
            }
        },
        py::arg("future"),
        py::arg("exception"),
        "Internal: cancel-safe peer of Future.set_exception. No-op "
        "when the future is already done/cancelled.");

    // ── Runtime policy and metadata ──────────────────────────────────────
    py::class_<RetryPolicy>(m, "RetryPolicy",
        "Runtime retry policy. It can be installed after compile and "
        "overridden per node; graph-definition retry_policy remains the "
        "declarative default.")
        .def(py::init<>())
        .def_readwrite("max_retries", &RetryPolicy::max_retries)
        .def_readwrite("initial_delay_ms", &RetryPolicy::initial_delay_ms)
        .def_readwrite("backoff_multiplier", &RetryPolicy::backoff_multiplier)
        .def_readwrite("max_delay_ms", &RetryPolicy::max_delay_ms)
        .def_readwrite("jitter_pct", &RetryPolicy::jitter_pct);

    py::enum_<CacheScope>(m, "CacheScope")
        .value("Execution", CacheScope::Execution)
        .value("Reusable", CacheScope::Reusable);

    py::class_<RunMetadata>(m, "RunMetadata",
        "Invocation metadata copied into RunContext. timeout_ms becomes an "
        "absolute monotonic deadline when assigned.")
        .def(py::init([](py::object timeout_ms,
                         std::string trace_id,
                         std::string run_id,
                         std::string owner_scope,
                         std::shared_ptr<CancelToken> budget_cancel_token) {
            RunMetadata value;
            if (!timeout_ms.is_none()) {
                value.deadline = metadata_deadline(timeout_ms);
            }
            value.trace_id = std::move(trace_id);
            value.run_id = std::move(run_id);
            value.owner_scope = std::move(owner_scope);
            value.budget_cancel_token = std::move(budget_cancel_token);
            return value;
        }),
        py::arg("timeout_ms") = py::none(),
        py::arg("trace_id") = "",
        py::arg("run_id") = "",
        py::arg("owner_scope") = "",
        py::arg("budget_cancel_token") = nullptr)
        .def_readwrite("trace_id", &RunMetadata::trace_id)
        .def_readwrite("run_id", &RunMetadata::run_id)
        .def_readwrite("owner_scope", &RunMetadata::owner_scope)
        .def_readwrite("budget_cancel_token", &RunMetadata::budget_cancel_token)
        .def_readwrite("resume_interrupt_id", &RunMetadata::resume_interrupt_id,
            "On a resume from a NodeInterrupt checkpoint, the interrupt the resume "
            "answers: an id from RunResult.interrupts (#388). Empty answers the "
            "single pending interrupt, or the first of several.")
        .def_property_readonly("has_deadline",
            [](const RunMetadata& value) { return value.deadline.has_value(); })
        .def("set_timeout_ms", [](RunMetadata& value, py::object timeout) {
            // Evaluate admission completely before replacing an existing deadline.
            value.deadline = metadata_deadline(timeout);
        })
        .def("clear_deadline", [](RunMetadata& value) { value.deadline.reset(); });

    // ── RunConfig ────────────────────────────────────────────────────────
    // ── UsageAccumulator (issue #88) ─────────────────────────────────────
    //
    // Hand one to RunConfig to total tokens across several runs — a multi-turn
    // chat is N runs on one thread_id, and the number people actually want is
    // what the conversation cost, not what the last turn cost.
    py::class_<UsageAccumulator::AuthoritySnapshot>(m, "ProviderBudgetAuthority")
        .def_readonly("charged", &UsageAccumulator::AuthoritySnapshot::charged)
        .def_readonly("reserved", &UsageAccumulator::AuthoritySnapshot::reserved)
        .def_readonly("provider_effects", &UsageAccumulator::AuthoritySnapshot::provider_effects)
        .def_readonly("reports", &UsageAccumulator::AuthoritySnapshot::reports)
        .def_readonly("has_report", &UsageAccumulator::AuthoritySnapshot::has_report);
    py::class_<UsageAccumulator, std::shared_ptr<UsageAccumulator>>(m, "UsageAccumulator",
        "Nullable provider reports, separate from conservative budget reservations.")
        .def(py::init<>())
        .def("snapshot", &UsageAccumulator::snapshot)
        .def("add", &UsageAccumulator::add, py::arg("usage"))
        .def("observe", &UsageAccumulator::observe, py::arg("usage"))
        .def("authority_snapshot", &UsageAccumulator::authority_snapshot)
        .def_property_readonly("total_tokens_wide", &UsageAccumulator::total_tokens_wide);
    py::class_<ProviderOutcomes, std::shared_ptr<ProviderOutcomes>>(m, "ProviderOutcomes")
        .def(py::init<>())
        .def("snapshot", &ProviderOutcomes::snapshot);
    py::class_<ProviderLoopHistory::Entry>(m, "ProviderLoopEntry")
        .def_property_readonly("messages", [](const ProviderLoopHistory::Entry& entry) { return entry.messages; })
        .def_readonly("turns", &ProviderLoopHistory::Entry::turns)
        .def_readonly("client_calls_ready", &ProviderLoopHistory::Entry::client_calls_ready);
    py::class_<ProviderLoopHistory, std::shared_ptr<ProviderLoopHistory>>(m, "ProviderLoopHistory")
        .def(py::init<>())
        .def("snapshot", &ProviderLoopHistory::snapshot);

    py::class_<RunConfig>(m, "RunConfig",
        "Per-run configuration: thread_id, input dict, max_steps, "
        "stream_mode for run_stream(), and resume_if_exists for "
        "multi-turn chat semantics.")
        .def(py::init([](const std::string& thread_id,
                         py::object input,
                         int max_steps,
                         StreamMode stream_mode,
                         bool resume_if_exists) {
            RunConfig c;
            c.thread_id = thread_id;
            c.input = py_to_json(input);
            c.max_steps = max_steps;
            c.stream_mode = stream_mode;
            c.resume_if_exists = resume_if_exists;
            return c;
        }),
            py::arg("thread_id") = "",
            py::arg("input") = py::dict(),
            py::arg("max_steps") = 50,
            py::arg("stream_mode") = StreamMode::ALL,
            py::arg("resume_if_exists") = false)
        .def_readwrite("thread_id",   &RunConfig::thread_id)
        .def_property("input",
            [](const RunConfig& c) { return json_to_py(c.input); },
            [](RunConfig& c, py::object v) { c.input = py_to_json(v); })
        .def_readwrite("max_steps",        &RunConfig::max_steps)
        .def_readwrite("stream_mode",      &RunConfig::stream_mode)
        .def_property("provider_messages",
            [](const RunConfig& c) { return c.provider_messages; },
            [](RunConfig& c, std::optional<std::vector<sp::Message>> messages) { c.provider_messages = std::move(messages); },
            "Detached full typed history snapshot; assign to replace the messages channel only.")
        .def_readwrite("native_history_archive", &RunConfig::native_history_archive)
        .def_readwrite("provider_outcomes", &RunConfig::provider_outcomes)
        .def_readwrite("provider_loop_history", &RunConfig::provider_loop_history)
        .def_property("on_provider_event",
            [](const RunConfig& c) { return provider_observer_function(c.on_provider_event); },
            [](RunConfig& c, py::object callback) { c.on_provider_event = provider_observer(std::move(callback)); })
        .def_readwrite("model_token_budget", &RunConfig::model_token_budget,
            "Hard model-token ceiling enforced by budget-aware nodes. Zero disables it.")
        .def_readwrite("resume_if_exists", &RunConfig::resume_if_exists,
            "Opt-in: when True and a checkpoint store is configured, "
            "engine.run/run_async/run_stream loads the latest checkpoint "
            "for thread_id (if any) and applies input on top before "
            "running. Default False preserves the historical fresh-start "
            "semantics. For HITL resume from an interrupted run, use "
            "engine.resume() instead.")
        .def_readwrite("usage", &RunConfig::usage,
            "Optional UsageAccumulator (issue #88). Leave None and the engine "
            "makes one per run; supply your own to total tokens across several "
            "runs on the same conversation.")
        .def_readwrite("cancel_token", &RunConfig::cancel_token,
            "Optional cooperative cancellation handle. Construct a "
            "CancelToken, assign it here, and call token.cancel() from another "
            "thread to stop engine.run() at the next cancellation point.");

    // ── ToolDecision / ToolGateContext (issue #89) ───────────────────────
    //
    // What a Python gate returns, and what it is told. Kept next to RunConfig
    // because GraphEngine.set_tool_gate() is the only way to install one.
    py::class_<neograph::ToolGateContext>(m, "ToolGateContext",
        "What a tool gate is told about the run it is gating.")
        .def_property_readonly("resume_value",
            [](const neograph::ToolGateContext& c) -> py::object {
                if (!c.resume_value) return py::none();
                return json_to_py(*c.resume_value);
            },
            "The human's answer from engine.resume(). None until someone has "
            "actually answered — which is how a gate tells \"nobody has been "
            "asked yet\" from \"the answer was no\", and therefore how it "
            "avoids interrupting forever. Only the node whose question the "
            "resume answers carries it; a gate in a later step of the resumed "
            "run sees None and asks again (#393).")
        .def_readonly("thread_id", &neograph::ToolGateContext::thread_id)
        .def_readonly("step",      &neograph::ToolGateContext::step);

    py::class_<neograph::ToolDecision> tool_decision(m, "ToolDecision",
        "A gate's verdict on one tool call: Allow (optionally with rewritten "
        "arguments), Deny (the model is told why), or Interrupt (pause and ask "
        "a human).");

    py::enum_<neograph::ToolDecision::Kind>(tool_decision, "Kind")
        .value("Allow",     neograph::ToolDecision::Kind::Allow)
        .value("Deny",      neograph::ToolDecision::Kind::Deny)
        .value("Interrupt", neograph::ToolDecision::Kind::Interrupt);

    tool_decision
        .def_readonly("kind",   &neograph::ToolDecision::kind)
        .def_readonly("reason", &neograph::ToolDecision::reason)
        .def_static("allow",
            [](py::object rewritten_args) {
                if (rewritten_args.is_none()) return neograph::ToolDecision::allow();
                return neograph::ToolDecision::allow(py_to_json(rewritten_args));
            },
            py::arg("args") = py::none(),
            "Run the tool. Pass a dict to rewrite its arguments — that is how "
            "ambient values (tenant, thread, credentials) get injected without "
            "every tool having to know about them.")
        .def_static("deny", &neograph::ToolDecision::deny,
            py::arg("reason"),
            "Do not run the tool. The reason goes back to the model as the "
            "tool's result, so it can react instead of asking for the same "
            "tool again next turn.")
        .def_static("interrupt",
            [](std::string reason, py::object payload) {
                if (payload.is_none())
                    return neograph::ToolDecision::interrupt(std::move(reason));
                return neograph::ToolDecision::interrupt(std::move(reason),
                                                         py_to_json(payload));
            },
            py::arg("reason"), py::arg("payload") = py::none(),
            "Do not run the tool, and pause the whole run for a human. The "
            "payload surfaces at RunResult.interrupt_value[\"value\"] to "
            "render a prompt from; answer with engine.resume(thread_id, ...), "
            "which the gate reads back on ToolGateContext.resume_value.");

    // ── RunResult ────────────────────────────────────────────────────────
    py::enum_<RunStatus>(m, "RunStatus")
        .value("Completed", RunStatus::Completed)
        .value("Interrupted", RunStatus::Interrupted)
        .value("StepLimit", RunStatus::StepLimit)
        .value("SafePoint", RunStatus::SafePoint)
        .value("BarrierStalled", RunStatus::BarrierStalled)
        .value("FailureExit", RunStatus::FailureExit);
    py::class_<RunResult>(m, "RunResult",
        "Run completion record: serialized final state, interrupt info, "
        "checkpoint id, and execution trace.")
        .def(py::init<>())
        .def_property_readonly("output",
            [](const RunResult& r) { return json_to_py(r.output); })
        .def_property_readonly("max_steps_exhausted",
            &RunResult::max_steps_exhausted,
            "True when max_steps stopped execution while runnable work remained.")
        .def_readonly("interrupted",     &RunResult::interrupted)
        .def_readonly("interrupt_node",  &RunResult::interrupt_node)
        .def_property_readonly("interrupt_value",
            [](const RunResult& r) { return json_to_py(r.interrupt_value); })
        .def_readonly("checkpoint_id",   &RunResult::checkpoint_id)
        .def_readonly("interrupt_id",    &RunResult::interrupt_id,
            "Id of the NodeInterrupt this result reports (#388): the first pending "
            "interrupt of the paused step. Empty for interrupt_before/after pauses.")
        .def_property_readonly("interrupts",
            [](const RunResult& r) {
                py::list out;
                for (const auto& pending : r.interrupts) {
                    py::dict entry;
                    entry["id"]    = pending.id;
                    entry["node"]  = pending.node;
                    entry["value"] = json_to_py(pending.value);
                    out.append(std::move(entry));
                }
                return out;
            },
            "Every NodeInterrupt of the paused step as {'id', 'node', 'value'} dicts, "
            "the reported one first (#388). resume(..., interrupt_id=...) answers one; "
            "every other one asks again with its own payload.")
        .def_readonly("execution_trace", &RunResult::execution_trace)
        .def_property_readonly("native_messages", [](const RunResult& r) { return r.native_messages; })
        .def_readonly("provider_outcomes", &RunResult::provider_outcomes)
        .def_readonly("usage", &RunResult::usage,
            "Actual nullable cumulative provider reports, not conservative reservations.")
        .def_property_readonly("status", &RunResult::status)
        .def_property_readonly("barrier_stalled", &RunResult::barrier_stalled,
            "True when the run stopped at a barrier that can no longer fire "
            "without reaching __end__; details in output['_neograph']['barrier_stalled'].")
        .def_property_readonly("safe_point_reached", &RunResult::safe_point_reached)
        .def_property_readonly("failure_exited", &RunResult::failure_exited,
            "True when a failure-exit node completed (#364); {'node', 'code'} is at "
            "output['_neograph']['failure_exit'] and status is RunStatus.FailureExit.");

    // ── CheckpointStore (abstract base) + InMemoryCheckpointStore ────────
    //
    // Required for engine.update_state() / engine.fork() to work — both
    // mutate the checkpoint store, and refuse to run when one isn't
    // configured. In-memory, SQLite and optional Postgres stores implement
    // the same checkpoint boundary.
    py::enum_<CheckpointPhase>(m, "CheckpointPhase")
        .value("Before", CheckpointPhase::Before)
        .value("After", CheckpointPhase::After)
        .value("Completed", CheckpointPhase::Completed)
        .value("NodeInterrupt", CheckpointPhase::NodeInterrupt)
        .value("Updated", CheckpointPhase::Updated);

    py::enum_<CheckpointDurability>(m, "CheckpointDurability",
        "Declared durability contract for a CheckpointStore.")
        .value("PerStep", CheckpointDurability::PerStep)
        .value("AtBarriers", CheckpointDurability::AtBarriers);

    py::class_<Checkpoint>(m, "Checkpoint")
        .def(py::init([]() { return Checkpoint{}; }))
        .def_readwrite("id", &Checkpoint::id)
        .def_readwrite("thread_id", &Checkpoint::thread_id)
        .def_property("channel_values",
            [](const Checkpoint& cp) { return json_to_py(cp.channel_values); },
            [](Checkpoint& cp, py::object value) {
                cp.channel_values = py_to_json(value);
            })
        .def_property("channel_versions",
            [](const Checkpoint& cp) { return json_to_py(cp.channel_versions); },
            [](Checkpoint& cp, py::object value) {
                cp.channel_versions = py_to_json(value);
            })
        .def_readwrite("parent_id", &Checkpoint::parent_id)
        .def_readwrite("current_node", &Checkpoint::current_node)
        .def_readwrite("next_nodes", &Checkpoint::next_nodes)
        .def_readwrite("interrupt_phase", &Checkpoint::interrupt_phase)
        .def_readwrite("barrier_state", &Checkpoint::barrier_state)
        .def_property("metadata",
            [](const Checkpoint& cp) { return json_to_py(cp.metadata); },
            [](Checkpoint& cp, py::object value) {
                cp.metadata = py_to_json(value);
            })
        .def_readwrite("step", &Checkpoint::step)
        .def_readwrite("timestamp", &Checkpoint::timestamp)
        .def_readwrite("schema_version", &Checkpoint::schema_version)
        .def_static("generate_id", &Checkpoint::generate_id);

    py::class_<PendingWrite>(m, "PendingWrite")
        .def(py::init([]() { return PendingWrite{}; }))
        .def_readwrite("task_id", &PendingWrite::task_id)
        .def_readwrite("task_path", &PendingWrite::task_path)
        .def_readwrite("node_name", &PendingWrite::node_name)
        .def_property("writes",
            [](const PendingWrite& write) { return json_to_py(write.writes); },
            [](PendingWrite& write, py::object value) {
                write.writes = py_to_json(value);
            })
        .def_property("command",
            [](const PendingWrite& write) { return json_to_py(write.command); },
            [](PendingWrite& write, py::object value) {
                write.command = py_to_json(value);
            })
        .def_property("sends",
            [](const PendingWrite& write) { return json_to_py(write.sends); },
            [](PendingWrite& write, py::object value) {
                write.sends = py_to_json(value);
            })
        .def_readwrite("step", &PendingWrite::step)
        .def_readwrite("timestamp", &PendingWrite::timestamp);

    py::class_<CheckpointStore, PyCheckpointStore,
               std::shared_ptr<CheckpointStore>>(m,
        "CheckpointStore",
        "Abstract checkpoint persistence interface. Construct a "
        "concrete subclass like InMemoryCheckpointStore and pass it "
        "to engine.set_checkpoint_store().")
        .def(py::init<>())
        .def("save", py::overload_cast<const Checkpoint&>(&CheckpointStore::save),
             py::arg("checkpoint"))
        .def("load_latest", &CheckpointStore::load_latest,
             py::arg("thread_id"))
        .def("load_by_id", &CheckpointStore::load_by_id,
             py::arg("checkpoint_id"))
        .def("list", &CheckpointStore::list,
             py::arg("thread_id"), py::arg("limit") = 100)
        .def("delete_thread",
             py::overload_cast<const std::string&>(&CheckpointStore::delete_thread),
             py::arg("thread_id"))
        .def("requires_managed_budget", &CheckpointStore::requires_managed_budget,
             py::arg("thread_id"),
             "Read persisted managed-bank denial obligations; absent support fails explicitly. This does not grant spending authority.")
        .def_property_readonly("durability", &CheckpointStore::durability,
             "Declared durability contract of this CheckpointStore.")
        .def("sync_barrier", &CheckpointStore::sync_barrier,
             py::call_guard<py::gil_scoped_release>(),
             "Flush durability for any prior deferred interior step commits.")
        .def("put_writes",
             py::overload_cast<const std::string&, const std::string&, const PendingWrite&>(
                 &CheckpointStore::put_writes),
             py::arg("thread_id"), py::arg("parent_checkpoint_id"),
             py::arg("write"))
        .def("get_writes", &CheckpointStore::get_writes,
             py::arg("thread_id"), py::arg("parent_checkpoint_id"))
        .def("clear_writes",
             py::overload_cast<const std::string&, const std::string&>(
                 &CheckpointStore::clear_writes),
             py::arg("thread_id"), py::arg("parent_checkpoint_id"));

    py::class_<InMemoryCheckpointStore, CheckpointStore,
               std::shared_ptr<InMemoryCheckpointStore>>(m,
        "InMemoryCheckpointStore",
        "Process-lifetime checkpoint store. State survives across "
        "runs sharing the same engine + thread_id, but is lost when "
        "the engine is destroyed. Pick PostgresCheckpointStore for "
        "durable, multi-process state.")
        .def(py::init<>());

#ifdef NEOGRAPH_PYBIND_HAS_POSTGRES
    // ── PostgresCheckpointStore (NEOGRAPH_BUILD_POSTGRES=ON) ──────────
    //
    // libpq-backed durable store, schema mirrors LangGraph's
    // PostgresSaver (with a `neograph_` table prefix to coexist).
    // Eagerly opens the connection pool in the constructor and runs
    // ensure_schema(); raises RuntimeError on bad credentials or DDL
    // failure rather than waiting until first save().
    //
    // Available when the binding was built with NEOGRAPH_BUILD_POSTGRES=ON.
    // Supported wheels bundle libpq; source builds can enable the target
    // explicitly with -DNEOGRAPH_BUILD_POSTGRES=ON.
    py::class_<PostgresCheckpointStore, CheckpointStore,
               std::shared_ptr<PostgresCheckpointStore>>(m,
        "PostgresCheckpointStore",
        "Durable, multi-process checkpoint store backed by PostgreSQL "
        "(libpq). Schema mirrors LangGraph's PostgresSaver under a "
        "`neograph_` prefix; the same database can host both. The "
        "constructor opens a fixed-size connection pool eagerly and "
        "runs DDL — credential or permission errors surface "
        "immediately rather than at first save().")
        .def(py::init<const std::string&, std::size_t>(),
             py::arg("conn_str"),
             py::arg("pool_size") = 8,
             "conn_str is any libpq connection URI "
             "(e.g. 'postgresql://user:pass@host:5432/dbname').\n"
             "pool_size controls how many libpq backends the store "
             "opens; default 8 matches a typical small worker pool. "
             "Set to 1 for embedded / single-thread use to save one "
             "PG backend per store.")
        .def_property_readonly("pool_size",
            &PostgresCheckpointStore::pool_size,
            "Number of connections in the pool (set at construction).")
        .def_property_readonly("reconnect_count",
            &PostgresCheckpointStore::reconnect_count,
            "Cumulative number of pool slots replaced after a broken-"
            "connection detection (PG restart, pgbouncer idle timeout, "
            "network blip). Useful as a Prometheus gauge.");
#endif

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
    // ── SqliteCheckpointStore (NEOGRAPH_BUILD_SQLITE=ON, default) ──────
    //
    // Single-file, libsqlite3-backed durable store. Same schema and
    // dedup semantics as PostgresCheckpointStore (neograph_* table
    // prefix, INSERT ... ON CONFLICT DO NOTHING) — swapping backends is
    // a one-line change at the call site. State survives across
    // separate processes that open the same DB path, so a CLI tool can
    // resume a thread_id after exiting (the use case Postgres serves
    // without provisioning a DB server). libsqlite3 is a tiny, ubiquitous
    // system library, so unlike the Postgres binding this is wired into
    // the default build (NEOGRAPH_BUILD_SQLITE=ON).
    py::class_<SqliteCheckpointStore, CheckpointStore,
               std::shared_ptr<SqliteCheckpointStore>>(m,
        "SqliteCheckpointStore",
        "Durable, single-file checkpoint store backed by SQLite "
        "(libsqlite3). State survives across separate processes that "
        "open the same DB path — a CLI tool can resume a thread_id on "
        "the next invocation. Same schema/dedup as "
        "PostgresCheckpointStore under a `neograph_` prefix; no DB "
        "server to provision. The constructor opens the file (created "
        "if missing) and materialises the schema, raising RuntimeError "
        "on open or DDL failure rather than at first save().")
        .def(py::init([](const std::string& db_path, bool commit_queue,
                         CheckpointDurability durability) {
                 SqliteCheckpointStore::Options options;
                 options.commit_queue = commit_queue
                                            ? SqliteCheckpointStore::CommitQueueOptions{}
                                            : SqliteCheckpointStore::CommitQueueOptions::off();
                 options.durability = durability;
                 return std::make_shared<SqliteCheckpointStore>(db_path, std::move(options));
             }),
             py::arg("db_path"), py::arg("commit_queue") = true,
             py::arg("durability") = CheckpointDurability::PerStep,
             "db_path is a filesystem path (created if missing) or "
             "':memory:' for an ephemeral per-process store (tests). "
             "Anything sqlite3_open accepts. commit_queue=True (the "
             "default): asynchronous writes that runs issue while an "
             "earlier write of the store commits share one transaction, "
             "on a thread the store starts with its first such write. "
             "commit_queue=False: every write commits alone and the store "
             "starts no thread. durability defaults to CheckpointDurability.PerStep; "
             "CheckpointDurability.AtBarriers defers WAL fsyncs on interior "
             "step commits until durability barriers (run end, interrupts, "
             "safe points, CheckpointPublished hooks, or external effects).")
        .def_property_readonly("blob_count",
            &SqliteCheckpointStore::blob_count,
            "Number of distinct channel-value blobs currently held. "
            "Mirrors InMemory/Postgres blob_count() so dedup tests can "
            "be written uniformly against the abstract interface.")
        .def_static("required_library_version",
            &SqliteCheckpointStore::required_library_version,
            "Minimum SQLite version number required by SqliteCheckpointStore.")
        .def_static("loaded_library_version",
            &SqliteCheckpointStore::loaded_library_version,
            "SQLite library version number loaded at run time by SqliteCheckpointStore.");
#endif

    // ── Host-owned tool execution policy ─────────────────────────────────
    //
    // The default controller serializes repeated calls to one named tool.
    // Python hosts must opt in only after they establish that the remote
    // resource is re-entrant or has the declared capacity.
    py::enum_<ToolConcurrency>(m, "ToolConcurrency",
        "Host-declared concurrency contract for one named tool.")
        .value("Reentrant", ToolConcurrency::Reentrant)
        .value("KeyedExclusive", ToolConcurrency::KeyedExclusive)
        .value("Exclusive", ToolConcurrency::Exclusive)
        .value("Capacity", ToolConcurrency::Capacity)
        .value("SingleFlight", ToolConcurrency::SingleFlight)
        .value("ExternalLimited", ToolConcurrency::ExternalLimited);

    py::class_<ToolExecutionPolicy>(m, "ToolExecutionPolicy",
        "Host-owned execution policy. The default is keyed-exclusive: repeated "
        "calls to one tool serialize until the host explicitly widens it.")
        .def(py::init<>())
        .def_readwrite("concurrency", &ToolExecutionPolicy::concurrency)
        .def_readwrite("capacity", &ToolExecutionPolicy::capacity)
        .def_readwrite("max_pending", &ToolExecutionPolicy::max_pending)
        .def_readwrite("resource_key_template",
                       &ToolExecutionPolicy::resource_key_template)
        .def_readwrite("error_limit_bytes", &ToolExecutionPolicy::error_limit_bytes,
                       "The most bytes of error text a failed call carries to the model "
                       "(2048 by default); longer text is cut and ends with a marker.")
        .def("validate", &ToolExecutionPolicy::validate);

    py::class_<ToolExecutionPolicyRegistry,
               std::shared_ptr<ToolExecutionPolicyRegistry>>(
        m, "ToolExecutionPolicyRegistry",
        "Thread-safe host-owned policies keyed by exact tool name.")
        .def(py::init<>())
        .def("upsert", &ToolExecutionPolicyRegistry::upsert,
             py::arg("tool_name"), py::arg("policy"),
             "Replace the host policy for one exact tool name.")
        .def("erase", &ToolExecutionPolicyRegistry::erase,
             py::arg("tool_name"))
        .def("set_default", &ToolExecutionPolicyRegistry::set_default,
             py::arg("policy"))
        .def("resolve", &ToolExecutionPolicyRegistry::resolve,
             py::arg("tool_name"));

    py::class_<ToolExecutionController,
               std::shared_ptr<ToolExecutionController>>(
        m, "ToolExecutionController",
        "Host-shareable boundary that enforces ToolExecutionPolicyRegistry "
        "before every graph tool invocation.")
        .def(py::init([](std::shared_ptr<ToolExecutionPolicyRegistry> policies) {
                ToolExecutionControllerConfig config;
                config.policies = std::move(policies);
                return std::make_shared<ToolExecutionController>(std::move(config));
             }),
             py::arg("policies") = nullptr,
             "Create a controller. Pass one registry to share resource limits "
             "across engines.")
        .def_property_readonly("policies", &ToolExecutionController::policies);

    // ── GraphEngine ──────────────────────────────────────────────────────
    //
    // Holder is shared_ptr so NodeContext sharing across engines stays
    // simple. compile() returns unique_ptr; we move into shared_ptr at
    // the binding boundary.
    py::class_<GraphEngine, std::shared_ptr<GraphEngine>>(m, "GraphEngine",
        py::dynamic_attr(),
        "Compiled graph runtime. Construct via GraphEngine.compile(), "
        "then call run() or run_stream(). Single instance is safe to "
        "share across threads with distinct thread_ids.")
        .def_static("compile",
            [](py::object definition,
               py::object ctx_obj,
               py::object store_obj,
               std::shared_ptr<GraphRegistry> registry,
               py::object failure_text_redactor,
               bool stderr_notices) {
                // Take the Python wrapper as py::object (rather than
                // const NodeContext&) so we can read the `_pytools`
                // dynamic attr carrying user-defined Python Tool
                // instances. The C++ NodeContext data still comes
                // through .cast<NodeContext>() — same struct, just
                // accessed via the Python side first.
                NodeContext ctx = ctx_obj.cast<NodeContext>();

                // Wrap Python, native MCP, and C++ Tool objects into the same
                // shared ToolSet before factories can retain their pointers.
                if (py::hasattr(ctx_obj, "_pytools")) {
                    ctx.tools = neograph::ToolSet(
                        wrap_python_tools_shared(ctx_obj.attr("_pytools")));
                }

                auto store = store_obj.is_none()
                    ? std::shared_ptr<CheckpointStore>{}
                    : store_obj.cast<std::shared_ptr<CheckpointStore>>();
                auto j = py_to_json(definition);
                // GIL held: compile is fast (just walks the JSON).
                EngineConfig config;
                config.node_context = ctx;
                config.checkpoint_store = std::move(store);
                config.failure_text_redactor =
                    neograph::pybind::python_failure_text_redactor(failure_text_redactor);
                config.stderr_notices = stderr_notices;
                EngineResources resources;
                resources.registry = registry;
                std::unique_ptr<GraphEngine> unique =
                    GraphEngine::build(j, std::move(config), std::move(resources));
                // Destroying an engine joins its fan-out workers, and a worker
                // still unwinding a failed branch may need the GIL to release
                // the Python exception the branch holds. A thread that holds
                // the GIL as it drops the last reference must not join with it.
                auto engine = std::shared_ptr<GraphEngine>(
                    unique.release(), [](GraphEngine* released) {
                        // After the interpreter is gone PyGILState_Check()
                        // answers 1 for every thread: nothing to release.
                        if (Py_IsInitialized() && PyGILState_Check()) {
                            py::gil_scoped_release release;
                            delete released;
                        } else {
                            delete released;
                        }
                    });
                py::object result = py::cast(engine);
                result.attr("_pycontext") = ctx_obj;
                result.attr("_pycheckpointstore") = store_obj;
                return result;
            },
            py::arg("definition"),
            py::arg("ctx"),
            py::arg("store") = py::none(),
            py::arg("registry") = nullptr,
            py::arg("failure_text_redactor") = py::none(),
            py::arg("stderr_notices") = true,
            "Compile a graph from a JSON-shaped Python dict.\n\n"
            "Args:\n"
            "    definition: JSON graph definition (nodes, edges, "
            "channels).\n"
            "    ctx: NodeContext providing the LLM provider, tools, "
            "model, system instructions.\n"
            "    store: Optional CheckpointStore for HITL / resume / multi-turn.\n"
            "    registry: Optional engine-scoped GraphRegistry. If omitted, "
            "uses the legacy process-global registrations. If supplied, "
            "its built-ins and local registrations are snapshotted before "
            "compilation; later mutation cannot affect this engine.\n"
            "    failure_text_redactor: Optional callable for the free text of "
            "#364 failure records, for nodes whose retry policy sets "
            "error_text. It receives {'node', 'code', 'kind', 'attempts', "
            "'retryable', 'public_message'} and returns the text to keep "
            "(str) or None; without it no text is written.\n"
            "    stderr_notices: Print validation lint (for example E7 for a node "
            "that only Send or Command starts) and the one-time notice that "
            "fan-out runs serially to stderr. Default True, as "
            "``EngineConfig::stderr_notices``; pass False to silence them. "
            "Validation errors still raise.\n\n"
            "Raises ``RuntimeError`` on bad shape.")

        .def("run",
            [](GraphEngine& self,
               const RunConfig& cfg,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                const RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (tool_effect_broker || tool_effect_grant) {
                    RunResources resources;
                    resources.tool_effect_broker = std::move(tool_effect_broker);
                    if (tool_effect_grant) {
                        resources.tool_effect_grant = std::move(*tool_effect_grant);
                    }
                    auto* cancel = cfg.cancel_token.get();
                    py::gil_scoped_release release;
                    return neograph::async::run_sync(
                        self.run_async(cfg, run_metadata, std::move(resources)),
                        cancel);
                }
                // Release the GIL for the entire run. Built-in node
                // types do no Python callbacks; concurrent runs from
                // other Python threads stay live.
                py::gil_scoped_release release;
                return self.run(cfg, run_metadata);
            },
            py::arg("config"),
            py::arg("metadata") = py::none(),
            py::kw_only(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Run the graph synchronously to completion (or interrupt).\n\n"
            "``metadata`` is an optional ``RunMetadata`` (deadline, trace and run "
            "identity, owner scope). Every run, stream and resume entry point takes "
            "it, plus optional keyword-only ``tool_effect_broker`` and "
            "``tool_effect_grant`` for write-ahead mediated tool effects.")

        .def("set_store",
            [](py::object self, py::object store_obj) {
                auto store = store_obj.is_none()
                    ? std::shared_ptr<Store>{}
                    : store_obj.cast<std::shared_ptr<Store>>();
                self.cast<GraphEngine&>().set_store(std::move(store));
                self.attr("_pystore") = store_obj;
            },
            py::arg("store"),
            "Install the long-term memory the graph's nodes will see at "
            "``input.ctx.store``.\n\n"
            "A checkpoint remembers one conversation; a Store remembers the "
            "user across all of them (issue #97).")

        .def("get_store",
            [](GraphEngine& self) { return self.get_store(); },
            "The Store installed with set_store(), or None.")

        .def("set_tool_gate",
            [](GraphEngine& self, py::object fn) {
                if (fn.is_none()) { self.set_tool_gate({}); return; }
                // The Python gate is an ordinary function returning a
                // ToolDecision — no coroutines asked of the user. It is called
                // under the GIL and wrapped in the coroutine the C++ ToolGate
                // signature wants.
                auto held = std::shared_ptr<py::object>(
                    new py::object(std::move(fn)),
                    &delete_with_gil<py::object>);
                self.set_tool_gate([held](neograph::ToolCall call,
                                          neograph::ToolGateContext gctx)
                        -> asio::awaitable<neograph::ToolDecision> {
                    neograph::ToolDecision decision;
                    {
                        py::gil_scoped_acquire g;
                        decision = (*held)(call, gctx)
                                       .cast<neograph::ToolDecision>();
                    }
                    co_return decision;
                });
            },
            py::arg("gate"),
            "Intercept every tool call before it runs (issue #89).\n\n"
            "``gate(call, gctx) -> ToolDecision`` is consulted for every call "
            "in a batch BEFORE any tool runs, so an Interrupt has no side "
            "effects to undo and the resumed node cannot double-apply a "
            "sibling's effects.\n\n"
            "It lives on the engine rather than RunConfig on purpose: "
            "``resume()`` builds its own RunConfig, so a per-run gate would "
            "vanish the moment a human answered the very prompt it raised, and "
            "the dangerous tool would run unchecked. Set it once; it holds for "
            "every run and resume.\n\n"
            "Pass None to remove it.")

        .def("set_tool_execution_controller",
             &GraphEngine::set_tool_execution_controller,
             py::arg("controller"),
             "Install the host-owned tool execution controller. Its policies "
             "survive run() and resume(); configure before concurrent use. "
              "Pass None to restore the conservative process-default policy.")

        .def("set_hook_runtime", &GraphEngine::set_hook_runtime,
             py::arg("runtime"), py::keep_alive<1, 2>(),
             "Install the host-owned mandatory lifecycle Hook runtime. Pass None to clear it.")

        .def("set_runtime_interposition",
             &GraphEngine::set_runtime_interposition,
             py::arg("controller"),
             py::keep_alive<1, 2>(),
             "Opt into epoch-assembled, receipt-journaled dispatch for built-in "
             "LLMCallNode instances. Pass None to retain direct provider behavior.")

        .def("resume",
            [](GraphEngine& self,
               const std::string& thread_id,
               py::object resume_value,
               std::optional<std::string> interrupt_id,
               std::optional<py::function> callback,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                // Convert while we still hold the GIL, then drop it for the
                // run — same shape as the resume_async binding below.
                json rv = resume_value.is_none() ? json()
                                                 : py_to_json(resume_value);
                const auto stream = sync_stream_callback(std::move(callback));
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (interrupt_id) run_metadata.resume_interrupt_id = std::move(*interrupt_id);
                RunConfig config;
                config.thread_id = thread_id;
                if (tool_effect_broker || tool_effect_grant) {
                    RunResources resources;
                    resources.tool_effect_broker = std::move(tool_effect_broker);
                    if (tool_effect_grant) {
                        resources.tool_effect_grant = std::move(*tool_effect_grant);
                    }
                    auto* cancel = config.cancel_token.get();
                    py::gil_scoped_release release;
                    return neograph::async::run_sync(
                        self.resume_async(std::move(config), std::move(rv), stream,
                                          std::move(run_metadata), std::move(resources)),
                        cancel);
                }
                py::gil_scoped_release release;
                return self.resume(config, rv, stream, run_metadata);
            },
            py::arg("thread_id"),
            py::arg("resume_value") = py::none(),
            py::arg("interrupt_id") = py::none(),
            py::kw_only(),
            py::arg("callback") = py::none(),
            py::arg("metadata") = py::none(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Continue an interrupted run, synchronously.\n\n"
            "``resume_value`` is the human's answer. The node that asked reads "
            "it from ``input.ctx.resume_value``, in the step the resume "
            "re-enters; a node of a later step sees ``None`` and asks its own "
            "question (#393). Graphs with a ``messages`` channel also receive "
            "it as a user turn there, except while an assistant turn's tool "
            "calls have no results yet (#544).\n\n"
            "Until now only ``resume_async`` was bound, so answering an "
            "approval prompt meant standing up an asyncio loop to do it "
            "(issue #94).\n\n"
            "``interrupt_id`` names the interrupt this answers, from "
            "``RunResult.interrupts`` (#388). Without it the step's first pending "
            "interrupt is answered; every other interrupt of that step asks again "
            "with its own payload.\n\n"
            "``callback(GraphEvent)`` receives the events of the resumed turn, "
            "as ``run_stream`` does for a run: a turn that continues after an "
            "approval streams its tokens too. ``metadata`` is a fresh "
            "``RunMetadata`` for this attempt; a deadline from the interrupted run "
            "is not carried over. Both are keyword-only.")

        .def("resume_from",
            [](GraphEngine& self,
               RunConfig config,
               std::string checkpoint_id,
               py::object resume_value,
               std::optional<RunMetadata> metadata,
               std::optional<std::string> interrupt_id,
               std::optional<py::function> callback,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                json value = resume_value.is_none() ? json() : py_to_json(resume_value);
                const auto stream = sync_stream_callback(std::move(callback));
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (interrupt_id) run_metadata.resume_interrupt_id = std::move(*interrupt_id);
                RunResources resources;
                resources.tool_effect_broker = std::move(tool_effect_broker);
                if (tool_effect_grant) {
                    resources.tool_effect_grant = std::move(*tool_effect_grant);
                }
                py::gil_scoped_release release;
                return self.resume_from(std::move(config), std::move(checkpoint_id),
                                        std::move(value), stream, std::move(run_metadata),
                                        std::move(resources));
            },
            py::arg("config"),
            py::arg("checkpoint_id"),
            py::arg("resume_value") = py::none(),
            py::arg("metadata") = py::none(),
            py::arg("interrupt_id") = py::none(),
            py::kw_only(),
            py::arg("callback") = py::none(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Resume from exactly checkpoint_id. Never substitutes a newer checkpoint. "
            "interrupt_id names the interrupt this answers (#388). "
            "``callback(GraphEvent)`` receives the events of the resumed turn "
            "(keyword-only), as for ``resume``.")

        .def("run_stream",
            [](GraphEngine& self,
               const RunConfig& cfg,
               py::function py_cb,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                const auto stream = sync_stream_callback(std::move(py_cb));
                const RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (tool_effect_broker || tool_effect_grant) {
                    RunResources resources;
                    resources.tool_effect_broker = std::move(tool_effect_broker);
                    if (tool_effect_grant) {
                        resources.tool_effect_grant = std::move(*tool_effect_grant);
                    }
                    auto* cancel = cfg.cancel_token.get();
                    py::gil_scoped_release release;
                    return neograph::async::run_sync(
                        self.run_stream_async(cfg, stream, run_metadata, std::move(resources)),
                        cancel);
                }
                py::gil_scoped_release release;
                return self.run_stream(cfg, stream, run_metadata);
            },
            py::arg("config"),
            py::arg("callback"),
            py::arg("metadata") = py::none(),
            py::kw_only(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Run the graph and invoke `callback(GraphEvent)` for every "
            "event admitted by config.stream_mode. An exception raised "
            "from the Python callback is reported through "
            "``sys.unraisablehook`` (stderr by default) and does not "
            "abort the run. ``metadata`` is an optional ``RunMetadata``, "
            "as for ``run``.")

        .def("get_state",
            [](const GraphEngine& self, const std::string& thread_id) -> py::object {
                auto opt = self.get_state(thread_id);
                if (!opt.has_value()) return py::none();
                return json_to_py(*opt);
            },
            py::arg("thread_id"),
            "Latest serialized state for thread_id, or None if no "
            "checkpoint has been written.\n\n"
            "**v0.4 soft-deprecated**: prefer "
            "``engine.get_state_view(thread_id)``. The view exposes channels as flat "
            "attributes (``view.messages``) and supports typed "
            "Pydantic subclasses; this raw-dict accessor stays as the "
            "escape hatch for callers that need the nested "
            "``{'channels': {name: {value, version}}}`` shape "
            "verbatim. Slated for removal in v1.0 only if the "
            "deprecation is loud enough; otherwise stays available.")

        .def("get_state_history",
            [](const GraphEngine& self, const std::string& thread_id, int limit) {
                if (limit < 0) {
                    throw py::value_error(
                        "get_state_history: limit must be non-negative");
                }
                return self.get_state_history(thread_id, limit);
            },
            py::arg("thread_id"),
            py::arg("limit") = 100,
            "Checkpoint history for thread_id, newest first. Returns an "
            "empty list when no checkpoint store or matching thread exists.")

        .def("update_state",
            [](GraphEngine& self,
               const std::string& thread_id,
               py::object channel_writes,
               const std::string& as_node) {
                // v0.3.2: accept BOTH a
                // ``dict`` (channel_name → value) and a
                // ``list[ChannelWrite]`` form. Pre-fix only dict
                // worked — passing a list silently no-op'd because
                // the C++ engine's update_state checks
                // ``channel_writes.is_object()`` and skips otherwise.
                // The list form is symmetric with how every node
                // body builds writes, so it's the natural shape a
                // caller from a Python REPL or UI would try.
                if (py::isinstance<py::dict>(channel_writes)) {
                    self.update_state(thread_id, py_to_json(channel_writes), as_node);
                } else if (py::isinstance<py::list>(channel_writes) ||
                           py::isinstance<py::tuple>(channel_writes)) {
                    std::vector<ChannelWrite> writes;
                    writes.reserve(py::len(channel_writes));
                    for (auto item : channel_writes) {
                        // Accept either an actual ChannelWrite instance
                        // or a duck-typed object exposing .channel /
                        // .value (so a SimpleNamespace works in tests).
                        if (!py::hasattr(item, "channel") ||
                            !py::hasattr(item, "value")) {
                            throw py::type_error(
                                "update_state: list items must be "
                                "ChannelWrite (or expose .channel / "
                                ".value attributes); got "
                                + py::str(item.attr("__class__")
                                              .attr("__name__"))
                                      .cast<std::string>());
                        }
                        ChannelWrite write;
                        write.channel = item.attr("channel").cast<std::string>();
                        write.value = py_to_json(item.attr("value"));
                        if (py::hasattr(item, "mode")) {
                            write.mode = item.attr("mode").cast<ChannelWrite::Mode>();
                        }
                        writes.push_back(std::move(write));
                    }
                    self.update_state_writes(thread_id, writes, as_node);
                } else {
                    throw py::type_error(
                        "update_state: channel_writes must be a dict "
                        "{channel_name: value} or a list of ChannelWrite; "
                        "got " +
                        py::str(channel_writes.attr("__class__")
                                    .attr("__name__"))
                            .cast<std::string>());
                }
            },
            py::arg("thread_id"),
            py::arg("channel_writes"),
            py::arg("as_node") = "",
            "Apply channel writes to the latest checkpoint for "
            "thread_id and save a new checkpoint. Useful for injecting "
            "external state from a UI / REPL.\n\n"
            "``channel_writes`` accepts two shapes:\n"
            "  - ``dict``: ``{channel_name: value}`` — direct keyed form.\n"
            "  - ``list[ChannelWrite]``: ``[ChannelWrite('messages', [...])]``\n"
            "    — applied in order and preserving each write mode.\n"
            "Other types raise TypeError so a silent no-op (the pre-v0.3.2 "
            "trap) can't reoccur.")

        .def("fork", &GraphEngine::fork,
            py::arg("source_thread_id"),
            py::arg("new_thread_id"),
            py::arg("checkpoint_id") = "",
            "Copy a checkpoint from source thread to a new thread, "
            "enabling branching execution paths.")

        .def("set_worker_count", &GraphEngine::set_worker_count,
            py::arg("n"),
            "Resize (or install) the engine-owned worker pool used for "
            "parallel fan-out. **compile() default is set_worker_count(1)** "
            "— no engine-owned pool, fan-out branches dispatch inline on "
            "the coroutine's own executor (cheap for sequential / "
            "single-Send workloads, safe for nodes holding non-thread-safe "
            "state). Call this with N >= 2 to opt into real CPU "
            "parallelism for multi-Send fan-out or multi-outgoing edges "
            "(e.g. set_worker_count(4) for a 4-way Send). "
            "set_worker_count_auto() picks hardware_concurrency() for you. "
            "Must be called before any run(). Values < 1 clamp to 1. "
            "Resizing mid-run is a hard error.")

        .def("set_worker_count_auto", &GraphEngine::set_worker_count_auto,
            "Opt into a hardware_concurrency()-sized worker pool for "
            "parallel fan-out (fallback 4 if the platform fails to "
            "detect). Equivalent to "
            "set_worker_count(hardware_concurrency()). "
            "**compile() default is set_worker_count(1)** — fan-out runs "
            "serially on a single thread until this (or set_worker_count(N)) "
            "is called explicitly. Must be called before any run().")

        .def("set_retry_policy", &GraphEngine::set_retry_policy,
            py::arg("policy"),
            "Install the runtime default retry policy after compile.")

        .def("resolved_retry_policy", &GraphEngine::resolved_retry_policy,
            py::arg("node_name"),
            "The retry timing node_name runs with: the default, then the "
            "definition's per-node fields, then a host per-node policy, which "
            "may only tighten a node whose definition declares one (#364).")
        .def("set_node_retry_policy", &GraphEngine::set_node_retry_policy,
            py::arg("node_name"), py::arg("policy"),
            "Override the runtime retry policy for one node.")
        .def("set_node_attempt_timeout_ms", &GraphEngine::set_node_attempt_timeout_ms,
            py::arg("node_name"), py::arg("timeout_ms"),
            "Set (100 to 3 600 000 ms) or clear (None) a host attempt timeout "
            "for one node (#364). A timed-out attempt is cancelled and fails "
            "with NG.Timeout; its late completion is discarded. For a node "
            "whose definition declares attempt_timeout_ms the shorter of the "
            "two applies: the host may only tighten it.")
        .def("resolved_attempt_timeout_ms", &GraphEngine::resolved_attempt_timeout_ms,
            py::arg("node_name"),
            "The attempt timeout node_name runs with, in ms, or None (#364).")

        .def("set_node_cache_enabled",
            [](GraphEngine& self, const std::string& node_name, bool enabled,
               CacheScope scope) {
                CacheKeyPolicy policy;
                policy.scope = scope;
                self.set_node_cache_enabled(node_name, enabled, std::move(policy));
            },
            py::arg("node_name"), py::arg("enabled"),
            py::arg("scope") = CacheScope::Execution,
            "Opt a node into result caching. The executor hashes the "
            "input state and replays a cached NodeResult on hit, "
            "skipping the node's run(input) entirely. Off by default — "
            "only enable for pure nodes (deterministic, no side "
            "effects). Streaming runs (run_stream) bypass the cache "
            "for the affected node because cached hits cannot replay "
            "LLM_TOKEN events. Cache entries are execution-local; cross-run "
            "Pass CacheScope.Reusable only for a node proven independent of "
            "tenant, provider, Store, tools, credentials, and resume context.")

        .def("clear_node_cache", &GraphEngine::clear_node_cache,
            "Drop all cached NodeResults. Per-node enable state is "
            "preserved. Useful between bench iterations or after "
            "external state changes the cached results would no "
            "longer reflect.")

        .def("set_node_cache_max_entries",
             &GraphEngine::set_node_cache_max_entries,
             py::arg("max_entries"),
             "Set the global cache entry bound. Zero preserves unbounded "
             "behavior. Lowering the value evicts least-recently-used "
             "entries immediately.")

        .def("node_cache_stats", [](const GraphEngine& self) {
            const auto& nc = self.node_cache();
            py::dict d;
            d["size"]   = nc.size();
            d["hits"]   = nc.hit_count();
            d["misses"] = nc.miss_count();
            d["evictions"] = nc.eviction_count();
            d["max_entries"] = nc.max_entries();
            return d;
        }, "Return cache size, hits, misses, evictions, and entry bound.")

        .def("set_checkpoint_store",
            [](py::object self, py::object store_obj) {
                auto store = store_obj.is_none()
                    ? std::shared_ptr<CheckpointStore>{}
                    : store_obj.cast<std::shared_ptr<CheckpointStore>>();
                self.cast<GraphEngine&>().set_checkpoint_store(std::move(store));
                self.attr("_pycheckpointstore") = store_obj;
            },
            py::arg("store"),
            "Wire a CheckpointStore instance into the engine. Required "
            "before update_state() / fork(); without it those methods "
            "raise. Pass an InMemoryCheckpointStore() for ephemeral "
            "in-process state. Must be called before any run().")

        // ── Async surface (asyncio-compatible) ───────────────────────────
        //
        // Each method returns a freshly-created asyncio.Future bound
        // to the calling thread's running event loop. The C++
        // engine coroutine is spawned on the binding's AsyncRuntime
        // (a single io_context + worker thread shared across
        // engines); when the coroutine completes, its result is
        // hopped back to the asyncio loop via
        // `loop.call_soon_threadsafe(fut.set_result, …)`.
        //
        // Every method takes the same per-run values as its synchronous
        // peer (metadata, stream callback).
        //
        // The engine and its Python wrapper stay alive for the in-flight
        // coroutine (EngineLease), and cancelling the Future cancels the run
        // (begin_async_call).
        .def("run_async",
            [](py::object self_obj,
               RunConfig cfg,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                auto lease = lease_engine(std::move(self_obj));
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                RunResources resources;
                resources.tool_effect_broker = std::move(tool_effect_broker);
                if (tool_effect_grant) {
                    resources.tool_effect_grant = std::move(*tool_effect_grant);
                }
                auto call = begin_async_call(cfg);
                auto future = call.future;
                spawn_on_runtime(std::move(call), lease,
                    lease->engine->run_async(std::move(cfg), std::move(run_metadata),
                                             std::move(resources)));
                return *future;
            },
            py::arg("config"),
            py::arg("metadata") = py::none(),
            py::kw_only(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Awaitable peer of run(). Use under an asyncio loop:\n\n"
            "    import asyncio\n"
            "    async def go():\n"
            "        result = await engine.run_async(cfg)\n"
            "    asyncio.run(go())\n"
            "\n"
            "Multiple concurrent run_async() calls overlap on the "
            "binding's internal asio worker; combine with "
            "asyncio.gather to fan out across thread_ids.\n\n"
            "``metadata`` is an optional ``RunMetadata``, as for ``run``; it is "
            "copied when the call is made.\n\n"
            "v0.3+: cancelling the returned Future "
            "(`fut.cancel()`, asyncio task cancel, FastAPI "
            "request_disconnected) propagates through the engine "
            "super-step loop and into in-flight LLM HTTP requests "
            "via asio cancellation, so a cancelled run no longer "
            "burns LLM tokens until the upstream call finishes.")

        .def("run_stream_async",
            [](py::object self_obj,
               RunConfig cfg,
               py::function py_cb,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                auto lease = lease_engine(std::move(self_obj));
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                RunResources resources;
                resources.tool_effect_broker = std::move(tool_effect_broker);
                if (tool_effect_grant) {
                    resources.tool_effect_grant = std::move(*tool_effect_grant);
                }
                auto call = begin_async_call(cfg);
                auto future = call.future;
                auto stream = async_stream_callback(call.loop, std::move(py_cb));
                spawn_on_runtime(std::move(call), lease,
                    lease->engine->run_stream_async(
                        std::move(cfg), std::move(stream), std::move(run_metadata),
                        std::move(resources)));
                return *future;
            },
            py::arg("config"),
            py::arg("callback"),
            py::arg("metadata") = py::none(),
            py::kw_only(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Awaitable peer of run_stream(). The callback is invoked "
            "for each GraphEvent — events are hopped onto the asyncio "
            "loop, so the callback runs on the user's Python thread, "
            "not on the engine worker. ``metadata`` is an optional "
            "``RunMetadata``, as for ``run_async``.\n\n"
            "v0.3+: cancelling the returned Future propagates into "
            "in-flight LLM HTTP requests via asio cancellation, so "
            "a cancelled stream stops billable token generation.")

        .def("resume_async",
            [](py::object self_obj,
               std::string thread_id,
               py::object resume_value,
               std::optional<std::string> interrupt_id,
               std::optional<py::function> callback,
               std::optional<RunMetadata> metadata,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                auto lease = lease_engine(std::move(self_obj));
                json value = resume_value.is_none() ? json() : py_to_json(resume_value);
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (interrupt_id) run_metadata.resume_interrupt_id = std::move(*interrupt_id);
                RunResources resources;
                resources.tool_effect_broker = std::move(tool_effect_broker);
                if (tool_effect_grant) {
                    resources.tool_effect_grant = std::move(*tool_effect_grant);
                }
                RunConfig config;
                config.thread_id = std::move(thread_id);
                auto call = begin_async_call(config);
                auto future = call.future;
                auto stream = async_stream_callback(call.loop, std::move(callback));
                spawn_on_runtime(std::move(call), lease,
                    lease->engine->resume_async(
                        std::move(config), std::move(value), std::move(stream),
                        std::move(run_metadata), std::move(resources)));
                return *future;
            },
            py::arg("thread_id"),
            py::arg("resume_value") = py::none(),
            py::arg("interrupt_id") = py::none(),
            py::kw_only(),
            py::arg("callback") = py::none(),
            py::arg("metadata") = py::none(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Awaitable peer of resume(). Restart an interrupted run "
            "from the most recent checkpoint, optionally injecting a "
            "value (typically the human's response in HITL flows).\n\n"
            "``callback(GraphEvent)`` receives the events of the resumed turn on "
            "the loop thread, as for ``run_stream_async``. ``metadata`` is a "
            "fresh ``RunMetadata`` for this attempt. Both are keyword-only. "
            "Cancelling the returned Future cancels the resumed run, as it "
            "does for ``run_async``.")

        .def("resume_from_async",
            [](py::object self_obj,
               RunConfig config,
               std::string checkpoint_id,
               py::object resume_value,
               std::optional<RunMetadata> metadata,
               std::optional<std::string> interrupt_id,
               std::optional<py::function> callback,
               std::shared_ptr<neograph::ToolEffectBroker> tool_effect_broker,
               std::optional<neograph::ToolEffectGrantIdentity> tool_effect_grant) {
                auto lease = lease_engine(std::move(self_obj));
                json value = resume_value.is_none() ? json() : py_to_json(resume_value);
                RunMetadata run_metadata = metadata_or_default(std::move(metadata));
                if (interrupt_id) run_metadata.resume_interrupt_id = std::move(*interrupt_id);
                RunResources resources;
                resources.tool_effect_broker = std::move(tool_effect_broker);
                if (tool_effect_grant) {
                    resources.tool_effect_grant = std::move(*tool_effect_grant);
                }
                auto call = begin_async_call(config);
                auto future = call.future;
                auto stream = async_stream_callback(call.loop, std::move(callback));
                spawn_on_runtime(std::move(call), lease,
                    lease->engine->resume_from_async(
                        std::move(config), std::move(checkpoint_id), std::move(value),
                        std::move(stream), std::move(run_metadata), std::move(resources)));
                return *future;
            },
            py::arg("config"),
            py::arg("checkpoint_id"),
            py::arg("resume_value") = py::none(),
            py::arg("metadata") = py::none(),
            py::arg("interrupt_id") = py::none(),
            py::kw_only(),
            py::arg("callback") = py::none(),
            py::arg("tool_effect_broker") = nullptr,
            py::arg("tool_effect_grant") = py::none(),
            "Awaitable peer of resume_from(): resume from exactly "
            "checkpoint_id, never from a newer checkpoint. Arguments are "
            "those of ``resume_from``; ``callback`` delivers events on the "
            "loop thread. Cancelling the returned Future cancels the "
            "resumed run.")

        .def_property_readonly("name", &GraphEngine::get_graph_name);

    // Scoped registrations retain their own Python callables rather than
    // resolving a mutable process-global name when the engine runs.
    py::class_<GraphRegistry, std::shared_ptr<GraphRegistry>>(m, "GraphRegistry")
        .def(py::init([](bool global_fallback) {
            return std::make_shared<GraphRegistry>(
                global_fallback ? GraphRegistry::Fallback::GlobalFallback
                                : GraphRegistry::Fallback::BuiltinsOnly);
        }), py::arg("global_fallback") = false)
        .def("register_type", &register_scoped_python_node,
             py::arg("type"), py::arg("factory"))
        .def("register_reducer",
             [](GraphRegistry& self, const std::string& name, py::function fn) {
                 auto held = std::shared_ptr<py::function>(
                     new py::function(std::move(fn)), &delete_with_gil<py::function>);
                 self.register_reducer(name, [held](const json& current, const json& incoming) {
                     py::gil_scoped_acquire g;
                     return py_to_json((*held)(json_to_py(current), json_to_py(incoming)));
                 });
             }, py::arg("name"), py::arg("reducer"))
        .def("register_condition",
             [](GraphRegistry& self, const std::string& name, py::function fn) {
                 auto held = std::shared_ptr<py::function>(
                     new py::function(std::move(fn)), &delete_with_gil<py::function>);
                 self.register_condition(name, [held](const GraphState& state) {
                     py::gil_scoped_acquire g;
                     return (*held)(py::cast(&state, py::return_value_policy::reference))
                         .cast<std::string>();
                 });
             }, py::arg("name"), py::arg("condition"))
        .def("export_schema", [](const GraphRegistry& self) {
            return json_to_py(self.export_effective_schema());
        });

    // ── ReducerRegistry / ConditionRegistry — Python registration hooks ──
    //
    // Both are C++ process-lifetime singletons. Same Py_DECREF-after-
    // Py_Finalize hazard as NodeFactory (see bind_node.cpp), so we
    // mirror the pattern: stash the Python callable in a module-level
    // dict (Python-owned lifetime) and have the C++ closure capture
    // only the name string. Lookup happens at call time, under GIL.
    m.attr("_python_reducers")   = py::dict();
    m.attr("_python_conditions") = py::dict();

    m.def("_register_python_reducer_internal",
        [m](const std::string& name) {
            ReducerRegistry::instance().register_reducer(name,
                [name](const json& current,
                       const json& incoming) -> json {
                    py::gil_scoped_acquire g;
                    py::module_ mod =
                        py::module_::import("neograph_engine._neograph");
                    py::dict registry =
                        mod.attr("_python_reducers").cast<py::dict>();
                    if (!registry.contains(name.c_str())) {
                        throw std::runtime_error(
                            "neograph: reducer '" + name +
                            "' is registered with the C++ ReducerRegistry "
                            "but missing from the Python reducer "
                            "registry — did you call register_reducer "
                            "from a different interpreter?");
                    }
                    py::function fn =
                        registry[name.c_str()].cast<py::function>();
                    py::object out = fn(json_to_py(current),
                                        json_to_py(incoming));
                    return py_to_json(out);
                });
        },
        py::arg("name"),
        "Internal: wires the C++ ReducerRegistry slot for `name` to "
        "the Python callable in `_python_reducers[name]`. Called by "
        "ReducerRegistry.register_reducer.");

    m.def("_register_python_condition_internal",
        [m](const std::string& name) {
            ConditionRegistry::instance().register_condition(name,
                [name](const GraphState& state) -> std::string {
                    py::gil_scoped_acquire g;
                    py::module_ mod =
                        py::module_::import("neograph_engine._neograph");
                    py::dict registry =
                        mod.attr("_python_conditions").cast<py::dict>();
                    if (!registry.contains(name.c_str())) {
                        throw std::runtime_error(
                            "neograph: condition '" + name +
                            "' is registered with the C++ "
                            "ConditionRegistry but missing from the "
                            "Python condition registry — did you call "
                            "register_condition from a different "
                            "interpreter?");
                    }
                    py::function fn =
                        registry[name.c_str()].cast<py::function>();
                    // The Python callable receives the GraphState
                    // wrapper (already bound in bind_state.cpp), not
                    // a serialised dict — gives the user state.get(),
                    // state.get_messages() &c. just like @ng.node.
                    py::object out = fn(py::cast(&state,
                        py::return_value_policy::reference));
                    return out.cast<std::string>();
                });
        },
        py::arg("name"),
        "Internal: wires the C++ ConditionRegistry slot for `name` to "
        "the Python callable in `_python_conditions[name]`. Called by "
        "ConditionRegistry.register_condition.");

    py::class_<ReducerRegistry>(m, "ReducerRegistry",
        "Singleton registry mapping reducer names to merge functions. "
        "Built-in reducers: \"overwrite\", \"append\". Use "
        "register_reducer() to add custom Python reducers; the "
        "callable is invoked as `fn(current, incoming) -> merged` "
        "where current/incoming are Python objects (dict / list / "
        "scalar) decoded from the channel JSON.")
        .def_static("register_reducer",
            [m](const std::string& name, py::function py_reducer) {
                py::dict registry =
                    m.attr("_python_reducers").cast<py::dict>();
                registry[name.c_str()] = py_reducer;
                m.attr("_register_python_reducer_internal")(name);
            },
            py::arg("name"),
            py::arg("reducer"),
            "Register a Python callable as a reducer. The callable is "
            "invoked as `reducer(current, incoming)` — both are decoded "
            "from JSON into Python objects — and must return a JSON-"
            "serialisable result. Re-registering an existing name "
            "replaces the previous reducer.\n\n"
            "Example::\n\n"
            "    def sum_reducer(current, incoming):\n"
            "        return (current or 0) + incoming\n\n"
            "    ng.ReducerRegistry.register_reducer(\"sum\", sum_reducer)\n\n"
            "    # Now `\"reducer\": \"sum\"` works in your channels.")
        .def_static("instance",
            []() { return std::ref(ReducerRegistry::instance()); },
            py::return_value_policy::reference,
            "Return the singleton ReducerRegistry instance.");

    py::class_<ConditionRegistry>(m, "ConditionRegistry",
        "Singleton registry mapping conditional-edge condition names "
        "to predicate functions. Built-in conditions: "
        "\"has_tool_calls\", \"route_channel\". Use "
        "register_condition() to add custom Python conditions; the "
        "callable is invoked as `fn(state) -> str` and must return "
        "one of the keys in the conditional edge's `routes` map.")
        .def_static("register_condition",
            [m](const std::string& name, py::function py_condition) {
                py::dict registry =
                    m.attr("_python_conditions").cast<py::dict>();
                registry[name.c_str()] = py_condition;
                m.attr("_register_python_condition_internal")(name);
            },
            py::arg("name"),
            py::arg("condition"),
            "Register a Python callable as a condition. The callable "
            "is invoked as `condition(state)` where state is a "
            "GraphState wrapper (use state.get(channel) / "
            "state.get_messages() to inspect). Must return a string "
            "key matching one of the routes in the conditional edge.\n\n"
            "Example::\n\n"
            "    def is_long(state):\n"
            "        msgs = state.get(\"messages\") or []\n"
            "        return \"long\" if len(msgs) > 10 else \"short\"\n\n"
            "    ng.ConditionRegistry.register_condition(\"is_long\", is_long)")
        .def_static("instance",
            []() { return std::ref(ConditionRegistry::instance()); },
            py::return_value_policy::reference,
            "Return the singleton ConditionRegistry instance.");
}

} // namespace neograph::pybind

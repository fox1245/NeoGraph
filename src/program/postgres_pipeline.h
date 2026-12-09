#pragma once

/**
 * @file postgres_pipeline.h
 * @brief libpq pipeline mode for the PostgreSQL Program transition store.
 *
 * `PgPipeline` owns the pipeline mode of one connection: it enters the mode, puts the connection in nonblocking mode,
 * sends statements without waiting for their answers, and reads every answer up to one synchronization point. On an
 * idle connection its destructor leaves the connection idle, out of pipeline mode and blocking again (or resets it if
 * queued work never synchronized). Inside a caller's active transaction it ends pipeline mode by sending a sync and
 * draining pending results so the caller's transaction remains open (or in its server-reported failed state) for the
 * caller to roll back, resetting the connection only when pipeline mode cannot be left cleanly and reporting every
 * reset through per-connection reset observers. No other code calls PQenterPipelineMode.
 *
 * A write that cannot be flushed while the server is writing answers must not deadlock against it: the flush loop
 * waits for the socket to be writable or readable and consumes input whenever it is readable (the pattern libpq's
 * documentation prescribes for nonblocking connections).
 */

#include <libpq-fe.h>
#include <libpq-events.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <poll.h>
#endif

namespace neograph::program::detail {

struct PipelineResultDeleter {
    void operator()(PGresult* result) const noexcept {
        if (result) PQclear(result);
    }
};
using PipelineResult = std::unique_ptr<PGresult, PipelineResultDeleter>;

/// libpq wire format codes accepted by PQexecParams / PQsendQueryParams.
enum class PgWireFormat : int {
    Text   = 0,
    Binary = 1,
};

/// Maximum single parameter byte length accepted below PostgreSQL's 1 GiB MaxAllocSize limit.
inline constexpr std::size_t kMaxPgParamBytes = (std::size_t{1} << 30U) - 1U;

/// Structured refusal reasons for PostgreSQL wire parameter construction.
enum class PgParamErrorReason : std::uint8_t {
    EmbeddedZeroByte = 1,
    BindLengthExceeded = 2,
};

/// Raised when a PostgreSQL parameter cannot be represented safely on the libpq wire interface.
class PgParamError final : public std::invalid_argument {
public:
    PgParamError(PgParamErrorReason reason, const std::string& message)
        : std::invalid_argument(message), reason_(reason) {}

    [[nodiscard]] PgParamErrorReason reason() const noexcept { return reason_; }

private:
    PgParamErrorReason reason_;
};

/// Structured failure reasons for PostgreSQL transaction commit checks.
enum class PgTransactionErrorReason : std::uint8_t {
    ConnectionReset  = 1,
    NotInTransaction = 2,
};

/// Raised when a PostgreSQL transaction cannot commit because its session was reset or is inactive.
class PgTransactionError final : public std::runtime_error {
public:
    PgTransactionError(PgTransactionErrorReason reason, const std::string& message)
        : std::runtime_error(message), reason_(reason) {}

    [[nodiscard]] PgTransactionErrorReason reason() const noexcept { return reason_; }

private:
    PgTransactionErrorReason reason_;
};

/// Single parameter binding descriptor for libpq text or raw binary parameters.
/// A descriptor points into bytes it does not own, so it is made only from a `std::string` that outlives the call it is
/// passed to. There is no constructor from a C string (its length is unknown and a zero byte would end it), none from a
/// string view (a view of a temporary dangles) and none from a temporary string: each of those overloads is deleted.
/// A text parameter with an embedded zero byte is refused with `PgParamErrorReason::EmbeddedZeroByte`, because the server
/// would read it as a different, shorter value.
class PgParam final {
public:
    PgParam() = delete;

    [[nodiscard]] static constexpr PgParam null(PgWireFormat fmt = PgWireFormat::Text) noexcept {
        return PgParam(nullptr, 0, fmt, true);
    }

    [[nodiscard]] static PgParam text(const std::string& value) {
        require_bind_length(value.size(), "text");
        if (value.find('\0') != std::string::npos) {
            throw PgParamError(PgParamErrorReason::EmbeddedZeroByte,
                               "PostgreSQL text parameter contains an embedded zero byte");
        }
        return PgParam(value.c_str(), static_cast<int>(value.size()), PgWireFormat::Text, false);
    }

    static PgParam text(const char*)         = delete;
    static PgParam text(std::string&&)       = delete;
    static PgParam text(const std::string&&) = delete;
    static PgParam text(std::string_view)    = delete;
    static PgParam text(std::nullptr_t)      = delete;

    [[nodiscard]] static PgParam binary(const std::string& value) {
        require_bind_length(value.size(), "binary");
        return PgParam(value.c_str(), static_cast<int>(value.size()), PgWireFormat::Binary, false);
    }

    static PgParam binary(const char*)         = delete;
    static PgParam binary(std::string&&)       = delete;
    static PgParam binary(const std::string&&) = delete;
    static PgParam binary(std::string_view)    = delete;
    static PgParam binary(std::nullptr_t)      = delete;

    [[nodiscard]] const char*  data() const noexcept { return data_; }
    [[nodiscard]] int          length() const noexcept { return length_; }
    [[nodiscard]] PgWireFormat format() const noexcept { return format_; }
    [[nodiscard]] bool         is_null() const noexcept { return is_null_; }

private:
    friend struct PgParamTestAccess;  // lets a test reach the length check without a gigabyte string

    static void require_bind_length(std::size_t size, const char* kind) {
        if (size > kMaxPgParamBytes) {
            throw PgParamError(PgParamErrorReason::BindLengthExceeded,
                               std::string("PostgreSQL ") + kind + " parameter exceeds server bind length limit");
        }
    }

    constexpr PgParam(const char* data, int length, PgWireFormat format, bool is_null) noexcept
        : data_(data), length_(length), format_(format), is_null_(is_null) {}

    const char*  data_;
    int          length_;
    PgWireFormat format_;
    bool         is_null_;
};

/// Text parameters over strings that outlive the returned descriptors; an absent value is NULL. A value with an embedded
/// zero byte is refused before anything is sent.
[[nodiscard]] inline std::vector<PgParam> text_params(const std::vector<std::string>& values) {
    std::vector<PgParam> params;
    params.reserve(values.size());
    for (const std::string& value : values) params.push_back(PgParam::text(value));
    return params;
}

[[nodiscard]] inline std::vector<PgParam> text_params(const std::vector<std::optional<std::string>>& values) {
    std::vector<PgParam> params;
    params.reserve(values.size());
    for (const auto& value : values) params.push_back(value ? PgParam::text(*value) : PgParam::null());
    return params;
}

std::vector<PgParam> text_params(std::vector<std::string>&&)                   = delete;
std::vector<PgParam> text_params(std::vector<std::optional<std::string>>&&)    = delete;

/// The parallel arrays libpq takes for a list of parameters.
struct PgWireArrays {
    std::vector<const char*> values;
    std::vector<int>         lengths;
    std::vector<int>         formats;
};

[[nodiscard]] inline PgWireArrays wire_arrays(std::span<const PgParam> params) {
    if (params.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::length_error("PostgreSQL parameter count exceeds libpq limit");
    }
    PgWireArrays arrays;
    arrays.values.reserve(params.size());
    arrays.lengths.reserve(params.size());
    arrays.formats.reserve(params.size());
    for (const PgParam& param : params) {
        arrays.values.push_back(param.is_null() ? nullptr : param.data());
        arrays.lengths.push_back(param.is_null() ? 0 : param.length());
        arrays.formats.push_back(static_cast<int>(param.format()));
    }
    return arrays;
}

/// Wire-level counts of one connection, or the difference between two readings of them: logical query statements
/// handed to libpq, logical network round trips (one per synchronous query call and one per pipeline flush), and
/// pipeline synchronization points. Auto-prepare activity is tracked separately in `PgPreparedCounters`.
struct PgWireCounters {
    std::uint64_t statements     = 0;
    std::uint64_t round_trips    = 0;
    std::uint64_t pipeline_syncs = 0;
};

/// Descriptor returned by a connection's prepared statement resolver for a static SQL statement.
struct PgPreparedDescriptor {
    std::uint16_t id        = 0;
    const char*   wire_name = nullptr;
    const char*   sql_cstr  = nullptr;
};

/// Resolves static SQL text to a per-connection prepared statement descriptor (no allocations on hit).
using PgPreparedResolverFn = std::optional<PgPreparedDescriptor> (*)(std::string_view sql) noexcept;

/// Per-connection counts of auto-prepared statements and prepared executions.
struct PgPreparedCounters {
    std::uint64_t prepares_sent       = 0;
    std::uint64_t prepared_executions = 0;
};

[[nodiscard]] inline PgPreparedCounters operator-(const PgPreparedCounters& later,
                                                  const PgPreparedCounters& earlier) noexcept {
    return PgPreparedCounters{later.prepares_sent - earlier.prepares_sent,
                              later.prepared_executions - earlier.prepared_executions};
}

namespace pg_conn_detail {

struct ResetObserverNode {
    bool               reset = false;
    ResetObserverNode* prev  = nullptr;
    ResetObserverNode* next  = nullptr;
};

/// What was sent on one connection. The counts belong to the connection (and so to the store that owns it), never to
/// the thread that happens to use it, and they survive a reset of the connection.
struct ConnectionCounters {
    std::atomic<std::uint64_t> statements{0};
    std::atomic<std::uint64_t> round_trips{0};
    std::atomic<std::uint64_t> pipeline_syncs{0};
    /// The statements a store counts as its own (see `note_transition_statement`).
    std::atomic<std::uint64_t> transition_statements{0};
    std::atomic<std::uint64_t> prepares_sent{0};
    std::atomic<std::uint64_t> prepared_executions{0};
};

struct PreparedSlot {
    bool        prepared  = false;
    const char* wire_name = nullptr;
};

struct ConnectionResetState {
    ResetObserverNode*        head = nullptr;
    std::function<void()>     on_reset;
    ConnectionCounters        counters;
    PgPreparedResolverFn      prepared_resolver = nullptr;
    std::vector<PreparedSlot> prepared_slots;

    [[nodiscard]] bool is_prepared(std::uint16_t id) const noexcept {
        return id < prepared_slots.size() && prepared_slots[id].prepared;
    }

    void reserve_prepared_slot(std::uint16_t id) {
        if (id >= prepared_slots.size()) {
            prepared_slots.resize(static_cast<std::size_t>(id) + 1U);
        }
    }

    void mark_prepared(std::uint16_t id, const char* wire_name) {
        reserve_prepared_slot(id);
        prepared_slots[id] = PreparedSlot{true, wire_name};
    }

    void clear_prepared() noexcept {
        std::fill(prepared_slots.begin(), prepared_slots.end(), PreparedSlot{});
    }
};

inline int pg_reset_event_proc(PGEventId evtId, void* evtInfo, void* passThrough) {
    (void)passThrough;
    switch (evtId) {
    case PGEVT_REGISTER:
        return 1;
    case PGEVT_CONNRESET: {
        const auto* info = static_cast<const PGEventConnReset*>(evtInfo);
        if (info && info->conn) {
            auto* state = static_cast<ConnectionResetState*>(PQinstanceData(info->conn, &pg_reset_event_proc));
            if (state) {
                state->clear_prepared();
                for (auto* node = state->head; node; node = node->next) {
                    node->reset = true;
                }
                if (state->on_reset) {
                    state->on_reset();
                }
            }
        }
        return 1;
    }
    case PGEVT_CONNDESTROY: {
        const auto* info = static_cast<const PGEventConnDestroy*>(evtInfo);
        if (info && info->conn) {
            auto* state = static_cast<ConnectionResetState*>(PQinstanceData(info->conn, &pg_reset_event_proc));
            if (state) {
                for (auto* node = state->head; node; node = node->next) {
                    node->reset = true;
                    node->prev  = nullptr;
                    node->next  = nullptr;
                }
                delete state;
                (void)PQsetInstanceData(info->conn, &pg_reset_event_proc, nullptr);
            }
        }
        return 1;
    }
    case PGEVT_RESULTCREATE:
    case PGEVT_RESULTCOPY:
    case PGEVT_RESULTDESTROY:
        return 1;
    }
    return 0;
}

inline ConnectionResetState* find_reset_state(PGconn* connection) noexcept {
    if (!connection) return nullptr;
    return static_cast<ConnectionResetState*>(PQinstanceData(connection, &pg_reset_event_proc));
}

inline ConnectionResetState* ensure_reset_state(PGconn* connection) {
    if (!connection) return nullptr;
    if (auto* existing = find_reset_state(connection)) return existing;
    auto state = std::make_unique<ConnectionResetState>();
    if (PQregisterEventProc(connection, &pg_reset_event_proc, "neograph_pg_reset_observer", nullptr) != 1) {
        return nullptr;
    }
    if (PQsetInstanceData(connection, &pg_reset_event_proc, state.get()) != 1) {
        return nullptr;
    }
    return state.release();
}

}  // namespace pg_conn_detail

namespace pg_conn_detail {

/// The counters of `connection`. A connection whose bookkeeping cannot be created reads and writes a shared sink.
inline ConnectionCounters& counters_of(PGconn* connection) {
    static ConnectionCounters sink;
    if (auto* state = ensure_reset_state(connection)) return state->counters;
    return sink;
}

}  // namespace pg_conn_detail

[[nodiscard]] inline const pg_conn_detail::ConnectionCounters* connection_counters_ptr(PGconn* connection) {
    return &pg_conn_detail::counters_of(connection);
}

[[nodiscard]] inline std::uint64_t transition_statements_of(
    const pg_conn_detail::ConnectionCounters* counters) noexcept {
    return counters ? counters->transition_statements.load(std::memory_order_relaxed) : 0U;
}

[[nodiscard]] inline PgWireCounters wire_counters_of(
    const pg_conn_detail::ConnectionCounters* counters) noexcept {
    if (!counters) return {};
    return PgWireCounters{counters->statements.load(std::memory_order_relaxed),
                          counters->round_trips.load(std::memory_order_relaxed),
                          counters->pipeline_syncs.load(std::memory_order_relaxed)};
}

inline void note_pg_sync_query(PGconn* connection) {
    auto& counters = pg_conn_detail::counters_of(connection);
    counters.statements.fetch_add(1, std::memory_order_relaxed);
    counters.round_trips.fetch_add(1, std::memory_order_relaxed);
}

inline void note_pg_pipeline_statement(PGconn* connection) {
    pg_conn_detail::counters_of(connection).statements.fetch_add(1, std::memory_order_relaxed);
}

inline void note_pg_pipeline_round_trip(PGconn* connection) {
    auto& counters = pg_conn_detail::counters_of(connection);
    counters.round_trips.fetch_add(1, std::memory_order_relaxed);
    counters.pipeline_syncs.fetch_add(1, std::memory_order_relaxed);
}

/// Counts one statement that the transition store sends as part of a call (its own statement counter).
inline void note_transition_statement(PGconn* connection) {
    pg_conn_detail::counters_of(connection).transition_statements.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline std::uint64_t transition_statements_of(PGconn* connection) {
    return pg_conn_detail::counters_of(connection).transition_statements.load(std::memory_order_relaxed);
}

/// What `connection` has sent so far.
[[nodiscard]] inline PgWireCounters wire_counters_of(PGconn* connection) {
    const auto& counters = pg_conn_detail::counters_of(connection);
    return PgWireCounters{counters.statements.load(std::memory_order_relaxed),
                          counters.round_trips.load(std::memory_order_relaxed),
                          counters.pipeline_syncs.load(std::memory_order_relaxed)};
}

/// What was sent between two readings of a connection's counters.
[[nodiscard]] inline PgWireCounters operator-(const PgWireCounters& later, const PgWireCounters& earlier) noexcept {
    return PgWireCounters{later.statements - earlier.statements, later.round_trips - earlier.round_trips,
                          later.pipeline_syncs - earlier.pipeline_syncs};
}

/// Deallocates ONLY the per-connection statements tracked by this client on a ready, non-pipelined connection
/// (idle or inside an active, non-aborted transaction).
inline void deallocate_pg_prepared_statements(PGconn* connection) noexcept {
    auto* state = pg_conn_detail::find_reset_state(connection);
    if (!state || !connection) return;
    if (PQstatus(connection) != CONNECTION_OK) return;
    const auto tx = PQtransactionStatus(connection);
    if (tx != PQTRANS_IDLE && tx != PQTRANS_INTRANS) return;
#ifdef LIBPQ_HAS_PIPELINING
    if (PQpipelineStatus(connection) != PQ_PIPELINE_OFF) return;
#endif
    for (std::size_t i = 0; i < state->prepared_slots.size(); ++i) {
        if (!state->prepared_slots[i].prepared) continue;
        const char* name = state->prepared_slots[i].wire_name;
        if (!name || !*name) {
            state->prepared_slots[i] = pg_conn_detail::PreparedSlot{};
            continue;
        }
        char* escaped = PQescapeIdentifier(connection, name, std::strlen(name));
        if (!escaped) continue;
        std::string cmd;
        try {
            cmd = "DEALLOCATE ";
            cmd += escaped;
        } catch (...) {
            PQfreemem(escaped);
            break;
        }
        PQfreemem(escaped);
        PGresult*            res      = PQexec(connection, cmd.c_str());
        const ExecStatusType status   = res ? PQresultStatus(res) : PGRES_FATAL_ERROR;
        const char*          sqlstate = res ? PQresultErrorField(res, PG_DIAG_SQLSTATE) : nullptr;
        const bool           cleared  =
            (status == PGRES_COMMAND_OK) || (sqlstate && std::strcmp(sqlstate, "26000") == 0);
        if (res) PQclear(res);
        if (!res || PQstatus(connection) != CONNECTION_OK) break;
        if (cleared) {
            state->prepared_slots[i] = pg_conn_detail::PreparedSlot{};
        }
        if (PQtransactionStatus(connection) == PQTRANS_INERROR) {
            break;
        }
    }
}

/// Registers a per-connection prepared statement resolver on `connection`. Switching from a different non-null
/// resolver deallocates and clears any prior resolver's tracked slots first so slot IDs never alias across resolvers.
inline void set_pg_prepared_statement_resolver(PGconn* connection, PgPreparedResolverFn resolver) {
    if (auto* state = pg_conn_detail::ensure_reset_state(connection)) {
        if (state->prepared_resolver && state->prepared_resolver != resolver) {
            deallocate_pg_prepared_statements(connection);
            state->clear_prepared();
        }
        state->prepared_resolver = resolver;
    }
}

/// Clears client-side prepared resolver and slot bookkeeping without wire I/O (safe during connection teardown).
inline void clear_pg_prepared_statement_resolver(PGconn* connection) noexcept {
    if (auto* state = pg_conn_detail::find_reset_state(connection)) {
        state->prepared_resolver = nullptr;
        state->clear_prepared();
    }
}

/// Returns per-connection counters for auto-prepared statements and prepared executions.
[[nodiscard]] inline PgPreparedCounters prepared_counters_of(PGconn* connection) {
    const auto& counters = pg_conn_detail::counters_of(connection);
    return PgPreparedCounters{counters.prepares_sent.load(std::memory_order_relaxed),
                              counters.prepared_executions.load(std::memory_order_relaxed)};
}

/// Registers a callback invoked whenever `connection` is reset via `reset_pg_connection` or `PQreset`.
template <typename Fn>
inline void set_pg_connection_reset_handler(PGconn* connection, Fn&& handler) {
    if (auto* state = pg_conn_detail::ensure_reset_state(connection)) {
        state->on_reset = std::forward<Fn>(handler);
    }
}

/// Clears any registered reset callback on `connection` before the owning store tears down.
inline void clear_pg_connection_reset_handler(PGconn* connection) noexcept {
    if (auto* state = pg_conn_detail::find_reset_state(connection)) {
        state->on_reset = nullptr;
    }
}

/// Returns true when `connection` currently holds a registered reset callback.
inline bool has_pg_connection_reset_handler(PGconn* connection) noexcept {
    const auto* state = pg_conn_detail::find_reset_state(connection);
    return state && static_cast<bool>(state->on_reset);
}

/// Resets `connection` into blocking mode, notifying per-connection reset observers via libpq's PGEVT_CONNRESET event.
inline void reset_pg_connection(PGconn* connection) noexcept {
    if (!connection) return;
    (void)pg_conn_detail::ensure_reset_state(connection);
    PQreset(connection);
    (void)PQsetnonblocking(connection, 0);
}

/// Scoped observer attached to one PGconn* that records whether a reset occurred during the scope's lifetime.
class PgConnectionResetScope final {
public:
    explicit PgConnectionResetScope(PGconn* connection) noexcept : connection_(connection) {
        if (auto* state = pg_conn_detail::ensure_reset_state(connection_)) {
            node_.next = state->head;
            if (state->head) state->head->prev = &node_;
            state->head = &node_;
            attached_   = true;
        }
    }
    PgConnectionResetScope(const PgConnectionResetScope&)            = delete;
    PgConnectionResetScope& operator=(const PgConnectionResetScope&) = delete;
    ~PgConnectionResetScope() {
        if (!attached_) return;
        if (auto* state = pg_conn_detail::find_reset_state(connection_)) {
            if (node_.prev) node_.prev->next = node_.next;
            if (node_.next) node_.next->prev = node_.prev;
            if (state->head == &node_) state->head = node_.next;
        }
        node_.prev = nullptr;
        node_.next = nullptr;
    }

    [[nodiscard]] bool was_reset() const noexcept { return node_.reset; }

private:
    PGconn*                           connection_ = nullptr;
    pg_conn_detail::ResetObserverNode node_;
    bool                              attached_ = false;
};

/// Executes one parameterized query outside pipeline mode with per-parameter wire formats and result format.
inline PipelineResult exec_params_formatted(PGconn* connection, std::string_view sql, std::span<const PgParam> params,
                                            PgWireFormat result_format = PgWireFormat::Text) {
    if (!connection) {
        throw std::invalid_argument("PostgreSQL query requires a non-null connection");
    }
    const PgWireArrays arrays = wire_arrays(params);
    if (auto* state = pg_conn_detail::find_reset_state(connection);
        state && state->prepared_resolver && PQtransactionStatus(connection) != PQTRANS_INERROR) {
        if (const auto desc = state->prepared_resolver(sql); desc && desc->wire_name && desc->sql_cstr) {
            if (!state->is_prepared(desc->id)) {
                state->reserve_prepared_slot(desc->id);
                PipelineResult prep(PQprepare(connection, desc->wire_name, desc->sql_cstr, 0, nullptr));
                state->counters.prepares_sent.fetch_add(1, std::memory_order_relaxed);
                if (!prep || PQresultStatus(prep.get()) != PGRES_COMMAND_OK) {
                    note_pg_sync_query(connection);
                    return prep;
                }
                state->mark_prepared(desc->id, desc->wire_name);
            }
            note_pg_sync_query(connection);
            state->counters.prepared_executions.fetch_add(1, std::memory_order_relaxed);
            return PipelineResult(PQexecPrepared(connection, desc->wire_name, static_cast<int>(params.size()),
                                                 arrays.values.empty() ? nullptr : arrays.values.data(),
                                                 arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                                                 arrays.formats.empty() ? nullptr : arrays.formats.data(),
                                                 static_cast<int>(result_format)));
        }
    }
    const std::string sql_copy(sql);
    note_pg_sync_query(connection);
    return PipelineResult(PQexecParams(connection, sql_copy.c_str(), static_cast<int>(params.size()), nullptr,
                                       arrays.values.empty() ? nullptr : arrays.values.data(),
                                       arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                                       arrays.formats.empty() ? nullptr : arrays.formats.data(),
                                       static_cast<int>(result_format)));
}

/// Whether this build and the libpq it runs against have pipeline mode (libpq 14 or later).
inline bool pipeline_mode_supported() noexcept {
#ifdef LIBPQ_HAS_PIPELINING
    return PQlibVersion() >= 140000;
#else
    return false;
#endif
}

/// Reads what has arrived on the socket without waiting, so a closed socket sets CONNECTION_BAD even when an earlier
/// answer is already in the kernel buffer.
inline void consume_available_input(PGconn* connection) noexcept {
    for (;;) {
        const auto socket = PQsocket(connection);
        if (socket < 0) return;
#ifdef _WIN32
        WSAPOLLFD wait{static_cast<SOCKET>(socket), POLLRDNORM, 0};
        const int ready = WSAPoll(&wait, 1, 0);
        const bool readable = ready > 0 && (wait.revents & (POLLRDNORM | POLLERR | POLLHUP));
#else
        pollfd wait{socket, POLLIN, 0};
        const int ready = ::poll(&wait, 1, 0);
        if (ready < 0 && errno == EINTR) continue;
        const bool readable = ready > 0 && (wait.revents & (POLLIN | POLLERR | POLLHUP));
#endif
        if (!readable) return;
        if (PQconsumeInput(connection) != 1) return;
    }
}

#ifdef LIBPQ_HAS_PIPELINING
class PgPipeline final {
public:
    /// Enters pipeline mode on a connection and switches it to nonblocking mode.
    explicit PgPipeline(PGconn* connection, bool* fail_leave = nullptr,
                        std::atomic<std::uint64_t>* sync_counter = nullptr)
        : connection_(connection),
          fail_leave_(fail_leave),
          sync_counter_(sync_counter),
          in_caller_transaction_(connection &&
                                 (PQtransactionStatus(connection) == PQTRANS_INTRANS ||
                                  PQtransactionStatus(connection) == PQTRANS_INERROR)),
          in_error_tx_(connection && PQtransactionStatus(connection) == PQTRANS_INERROR) {
        if (PQenterPipelineMode(connection_) != 1) fail("PostgreSQL pipeline could not be entered");
        entered_ = true;
        if (PQsetnonblocking(connection_, 1) != 0) {
            leave();  // a constructor that throws runs no destructor
            fail("PostgreSQL connection could not be made nonblocking");
        }
    }
    PgPipeline(const PgPipeline&)            = delete;
    PgPipeline& operator=(const PgPipeline&) = delete;
    ~PgPipeline() { leave(); }

    /// Queues one statement with typed PgParam descriptors and result format. Nothing waits for its answer. The
    /// descriptors only need to live until this call returns.
    void send(std::string_view sql, std::span<const PgParam> params, PgWireFormat result_format = PgWireFormat::Text) {
        const PgWireArrays arrays = wire_arrays(params);
        if (auto* state = pg_conn_detail::find_reset_state(connection_);
            !in_error_tx_ && state && state->prepared_resolver) {
            if (const auto desc = state->prepared_resolver(sql); desc && desc->wire_name && desc->sql_cstr) {
                const int cur_group = static_cast<int>(sync_points_.size());
                const int pending_group =
                    (desc->id < pending_prepare_group_.size()) ? pending_prepare_group_[desc->id] : -1;
                if (state->is_prepared(desc->id) || pending_group == cur_group) {
                    wire_ops_.reserve(wire_ops_.size() + 1U);
                    if (PQsendQueryPrepared(connection_, desc->wire_name, static_cast<int>(params.size()),
                                            arrays.values.empty() ? nullptr : arrays.values.data(),
                                            arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                                            arrays.formats.empty() ? nullptr : arrays.formats.data(),
                                            static_cast<int>(result_format)) != 1) {
                        fail("PostgreSQL pipeline could not queue a prepared statement");
                    }
                    wire_ops_.push_back(WireOp{WireOp::Kind::Query, desc->id, desc->wire_name, false});
                    ++queued_;
                    note_pg_pipeline_statement(connection_);
                    state->counters.prepared_executions.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                if (pending_group < 0) {
                    state->reserve_prepared_slot(desc->id);
                    wire_ops_.reserve(wire_ops_.size() + 2U);
                    if (desc->id >= pending_prepare_group_.size()) {
                        pending_prepare_group_.resize(static_cast<std::size_t>(desc->id) + 1U, -1);
                    }
                    if (PQsendPrepare(connection_, desc->wire_name, desc->sql_cstr, 0, nullptr) != 1) {
                        fail("PostgreSQL pipeline could not queue a prepare statement");
                    }
                    wire_ops_.push_back(WireOp{WireOp::Kind::Prepare, desc->id, desc->wire_name, false});
                    pending_prepare_group_[desc->id] = cur_group;
                    state->counters.prepares_sent.fetch_add(1, std::memory_order_relaxed);
                    if (PQsendQueryPrepared(connection_, desc->wire_name, static_cast<int>(params.size()),
                                            arrays.values.empty() ? nullptr : arrays.values.data(),
                                            arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                                            arrays.formats.empty() ? nullptr : arrays.formats.data(),
                                            static_cast<int>(result_format)) != 1) {
                        fail("PostgreSQL pipeline could not queue a prepared statement");
                    }
                    wire_ops_.push_back(WireOp{WireOp::Kind::Query, desc->id, desc->wire_name, true});
                    ++queued_;
                    note_pg_pipeline_statement(connection_);
                    state->counters.prepared_executions.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                // Prepared in an earlier sync group of this same pipeline whose outcome is not yet drained:
                // execute directly with PQsendQueryParams to avoid 26000 or 42P05 if that group aborted/succeeded.
            }
        }
        const std::string sql_copy(sql);
        wire_ops_.reserve(wire_ops_.size() + 1U);
        if (PQsendQueryParams(connection_, sql_copy.c_str(), static_cast<int>(params.size()), nullptr,
                              arrays.values.empty() ? nullptr : arrays.values.data(),
                              arrays.lengths.empty() ? nullptr : arrays.lengths.data(),
                              arrays.formats.empty() ? nullptr : arrays.formats.data(),
                              static_cast<int>(result_format)) != 1)
            fail("PostgreSQL pipeline could not queue a statement");
        wire_ops_.push_back(WireOp{WireOp::Kind::Query, 0, nullptr, false});
        ++queued_;
        note_pg_pipeline_statement(connection_);
    }

    [[nodiscard]] std::size_t queued() const noexcept { return queued_; }
    [[nodiscard]] std::size_t syncs_sent() const noexcept { return syncs_sent_; }

    /// Ends the group of statements queued so far with a synchronization point and sends nothing yet: the server runs
    /// the group (as its own implicit transaction unless it began one), and a statement that fails there aborts only
    /// the rest of its group. finish() still sends the whole pipeline in one round trip.
    void sync_point() {
        sync_points_.reserve(sync_points_.size() + 1U);
        if (PQpipelineSync(connection_) != 1) fail("PostgreSQL pipeline could not be synchronized");
        sync_points_.push_back(wire_ops_.size());
    }

    /// Ends the pipeline with one synchronization point, sends everything, and returns one result per queued statement
    /// in order. A statement that failed is its own result; every statement after it carries PGRES_PIPELINE_ABORTED.
    std::vector<PipelineResult> finish(const std::function<void(int)>* after_send = nullptr, bool fail_send = false) {
        if (PQpipelineSync(connection_) != 1) fail("PostgreSQL pipeline could not be synchronized");
        synced_ = true;
        flush();
        if (after_send && *after_send) {
            (*after_send)(PQsocket(connection_));
            consume_available_input(connection_);
            if (PQstatus(connection_) == CONNECTION_BAD) fail("PostgreSQL pipeline lost its connection");
        }
        if (fail_send) fail("PostgreSQL pipeline could not be flushed");
        ++syncs_sent_;
        if (sync_counter_) {
            sync_counter_->fetch_add(1, std::memory_order_relaxed);
        }
        note_pg_pipeline_round_trip(connection_);
        std::vector<PipelineResult> results;
        results.reserve(queued_);
        auto* const state             = pg_conn_detail::find_reset_state(connection_);
        const auto  drain_sync_points = [&]() {
            while (next_sync_point_ < sync_points_.size() && sync_points_[next_sync_point_] == drained_wire_) {
                PipelineResult sync(PQgetResult(connection_));
                if (!sync || PQresultStatus(sync.get()) != PGRES_PIPELINE_SYNC)
                    fail("PostgreSQL pipeline did not reach one of its synchronization points");
                pending_prepare_error_.reset();
                has_pending_prepare_error_ = false;
                ++next_sync_point_;
            }
        };
        for (; drained_wire_ < wire_ops_.size(); ++drained_wire_) {
            drain_sync_points();
            const WireOp   op = wire_ops_[drained_wire_];
            PipelineResult result(PQgetResult(connection_));
            if (!result) fail("PostgreSQL pipeline lost an answer");
            PipelineResult end(PQgetResult(connection_));  // each statement's answer is followed by a null result
            if (end) fail("PostgreSQL pipeline answer was not terminated");
            if (op.kind == WireOp::Kind::Prepare) {
                const auto status = PQresultStatus(result.get());
                if (status == PGRES_COMMAND_OK) {
                    if (state && op.wire_name) state->mark_prepared(op.id, op.wire_name);
                    pending_prepare_error_.reset();
                    has_pending_prepare_error_ = false;
                } else if (status != PGRES_PIPELINE_ABORTED) {
                    pending_prepare_error_     = std::move(result);
                    pending_prepare_error_id_  = op.id;
                    has_pending_prepare_error_ = true;
                }
            } else {
                if (op.paired_with_prepare && has_pending_prepare_error_ && pending_prepare_error_id_ == op.id &&
                    PQresultStatus(result.get()) == PGRES_PIPELINE_ABORTED) {
                    results.push_back(std::move(pending_prepare_error_));
                } else {
                    results.push_back(std::move(result));
                }
                pending_prepare_error_.reset();
                has_pending_prepare_error_ = false;
            }
        }
        drain_sync_points();
        PipelineResult sync(PQgetResult(connection_));
        if (!sync || PQresultStatus(sync.get()) != PGRES_PIPELINE_SYNC)
            fail("PostgreSQL pipeline did not reach its synchronization point");
        sync_seen_ = true;
        leave();
        return results;
    }

private:
    [[noreturn]] void fail(const char* what) const {
        wire_failed_ = true;
        std::string message(what);
        message += ": ";
        if (connection_) {
            if (const auto* detail = PQerrorMessage(connection_)) message += detail;
        }
        throw std::runtime_error(std::move(message));
    }

    bool try_flush_noexcept() noexcept {
        for (;;) {
            const int flushed = PQflush(connection_);
            if (flushed == 0) return true;
            if (flushed < 0) return false;
            const auto socket = PQsocket(connection_);
            if (socket < 0) return false;
#ifdef _WIN32
            WSAPOLLFD wait{static_cast<SOCKET>(socket), POLLRDNORM | POLLWRNORM, 0};
            const int ready = WSAPoll(&wait, 1, -1);
            const bool readable = ready > 0 && (wait.revents & (POLLRDNORM | POLLERR | POLLHUP));
#else
            pollfd wait{socket, POLLIN | POLLOUT, 0};
            const int ready = ::poll(&wait, 1, -1);
            if (ready < 0 && errno == EINTR) continue;
            const bool readable = ready > 0 && (wait.revents & (POLLIN | POLLERR | POLLHUP));
#endif
            if (ready < 0) return false;
            if (readable && PQconsumeInput(connection_) != 1) return false;
        }
    }

    // Sends the buffered statements. While the output cannot be flushed, waits until the socket is writable or readable
    // and reads whatever the server has sent, so that a large parameter cannot block against the server's answers.
    void flush() const {
        for (;;) {
            const int flushed = PQflush(connection_);
            if (flushed == 0) return;
            if (flushed < 0) fail("PostgreSQL pipeline could not be flushed");
            const auto socket = PQsocket(connection_);
            if (socket < 0) fail("PostgreSQL connection has no socket");
#ifdef _WIN32
            WSAPOLLFD wait{static_cast<SOCKET>(socket), POLLRDNORM | POLLWRNORM, 0};
            const int ready = WSAPoll(&wait, 1, -1);
            const bool readable = ready > 0 && (wait.revents & (POLLRDNORM | POLLERR | POLLHUP));
#else
            pollfd wait{socket, POLLIN | POLLOUT, 0};
            const int ready = ::poll(&wait, 1, -1);
            if (ready < 0 && errno == EINTR) continue;
            const bool readable = ready > 0 && (wait.revents & (POLLIN | POLLERR | POLLHUP));
#endif
            if (ready < 0) fail("PostgreSQL pipeline could not wait for its socket");
            if (readable && PQconsumeInput(connection_) != 1) fail("PostgreSQL pipeline could not read its answers");
        }
    }

    // Leaves pipeline mode and restores blocking I/O on every exit path: cleanly after reaching the sync point or from
    // an unused pipeline; inside a caller's transaction, synchronizes and drains queued statements so the caller keeps
    // its transaction/locks (or server-aborted INERROR state) without resetting unless protocol exit fails; resets via
    // reset_pg_connection otherwise.
    void leave() noexcept {
        if (!entered_) return;
        entered_ = false;
        if (!connection_) return;
        if (fail_leave_ && *fail_leave_) {
            *fail_leave_ = false;
            return;
        }
        if (sync_seen_ && PQstatus(connection_) == CONNECTION_OK) {
            if (PQexitPipelineMode(connection_) != 1) {
                // A null result may still be owed after the synchronization point.
                while (PGresult* result = PQgetResult(connection_)) PQclear(result);
                (void)PQexitPipelineMode(connection_);
            }
            (void)PQsetnonblocking(connection_, 0);
            if (PQstatus(connection_) == CONNECTION_OK && PQpipelineStatus(connection_) == PQ_PIPELINE_OFF &&
                PQisnonblocking(connection_) == 0) {
                return;
            }
        } else if (!sync_seen_ && !wire_failed_ && PQstatus(connection_) == CONNECTION_OK) {
            if (wire_ops_.empty() && !synced_) {
                if (PQexitPipelineMode(connection_) == 1 && PQsetnonblocking(connection_, 0) == 0 &&
                    PQstatus(connection_) == CONNECTION_OK && PQpipelineStatus(connection_) == PQ_PIPELINE_OFF &&
                    PQisnonblocking(connection_) == 0) {
                    return;
                }
            } else if (in_caller_transaction_) {
                bool ok = synced_ || PQpipelineSync(connection_) == 1;
                if (ok) {
                    synced_ = true;
                    ok      = try_flush_noexcept();
                }
                auto* const state             = pg_conn_detail::find_reset_state(connection_);
                const auto  drain_sync_points = [&]() {
                    while (next_sync_point_ < sync_points_.size() && sync_points_[next_sync_point_] == drained_wire_) {
                        PipelineResult sync(PQgetResult(connection_));
                        if (!sync || PQresultStatus(sync.get()) != PGRES_PIPELINE_SYNC) {
                            ok = false;
                            return;
                        }
                        ++next_sync_point_;
                    }
                };
                if (ok) {
                    for (; drained_wire_ < wire_ops_.size(); ++drained_wire_) {
                        drain_sync_points();
                        if (!ok) break;
                        PipelineResult result(PQgetResult(connection_));
                        if (!result) {
                            ok = false;
                            break;
                        }
                        PipelineResult end(PQgetResult(connection_));
                        if (end) {
                            ok = false;
                            break;
                        }
                        const WireOp op = wire_ops_[drained_wire_];
                        if (op.kind == WireOp::Kind::Prepare && PQresultStatus(result.get()) == PGRES_COMMAND_OK &&
                            state && op.wire_name) {
                            try {
                                state->mark_prepared(op.id, op.wire_name);
                            } catch (...) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
                if (ok) drain_sync_points();
                if (ok) {
                    PipelineResult sync(PQgetResult(connection_));
                    ok = sync && PQresultStatus(sync.get()) == PGRES_PIPELINE_SYNC;
                    if (ok) {
                        sync_seen_ = true;
                    }
                }
                if (ok) {
                    if (PQexitPipelineMode(connection_) != 1) {
                        while (PGresult* result = PQgetResult(connection_)) PQclear(result);
                        (void)PQexitPipelineMode(connection_);
                    }
                    (void)PQsetnonblocking(connection_, 0);
                    const auto tx_status = PQtransactionStatus(connection_);
                    if (PQstatus(connection_) == CONNECTION_OK && PQpipelineStatus(connection_) == PQ_PIPELINE_OFF &&
                        PQisnonblocking(connection_) == 0 &&
                        (tx_status == PQTRANS_INTRANS || tx_status == PQTRANS_INERROR)) {
                        return;
                    }
                }
            }
        }
        reset_pg_connection(connection_);
    }

    struct WireOp {
        enum class Kind : std::uint8_t { Prepare = 0, Query = 1 };
        Kind          kind                = Kind::Query;
        std::uint16_t id                  = 0;
        const char*   wire_name           = nullptr;
        bool          paired_with_prepare = false;
    };

    PGconn*                     connection_;
    bool*                       fail_leave_            = nullptr;
    std::atomic<std::uint64_t>* sync_counter_          = nullptr;
    std::size_t                 queued_                = 0;
    std::size_t                 drained_wire_          = 0;
    std::size_t                 next_sync_point_       = 0;
    std::size_t                 syncs_sent_            = 0;
    std::vector<WireOp>         wire_ops_;
    std::vector<std::size_t>    sync_points_;  // wire ops queued before each synchronization point but the last
    std::vector<int>            pending_prepare_group_;
    PipelineResult              pending_prepare_error_{nullptr};
    std::uint16_t               pending_prepare_error_id_  = 0;
    bool                        has_pending_prepare_error_ = false;
    bool                        entered_                   = false;
    bool                        synced_                    = false;
    bool                        sync_seen_                 = false;
    bool                        in_caller_transaction_     = false;
    bool                        in_error_tx_               = false;
    mutable bool                wire_failed_               = false;
};
#endif  // LIBPQ_HAS_PIPELINING

}  // namespace neograph::program::detail

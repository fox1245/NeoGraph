// Cross-version storage compatibility probe built against both released tags
// (v0.12.0..v0.16.0) and the current HEAD build using public headers only.

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/json.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#if NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES
#include <neograph/graph/postgres_checkpoint.h>
#include <neograph/program/postgres_transition_store.h>

#include <libpq-fe.h>
#endif

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;

std::string digest(char ch) {
    return "sha256:" + std::string(64, ch);
}

std::uint64_t parse_non_negative_u64(const std::string& raw, const char* label) {
    if (raw.empty()) {
        throw std::invalid_argument(std::string(label) + " must be a non-negative integer");
    }
    for (unsigned char ch : raw) {
        if (!std::isdigit(ch)) {
            throw std::invalid_argument(std::string(label) + " must be a non-negative integer: " + raw);
        }
    }
    std::size_t      pos   = 0;
    const auto       value = std::stoull(raw, &pos, 10);
    if (pos != raw.size()) {
        throw std::invalid_argument(std::string(label) + " must be a non-negative integer: " + raw);
    }
    return static_cast<std::uint64_t>(value);
}

RunBudget make_budget() {
    RunBudget b;
    b.wall_time_ms           = 1000;
    b.model_tokens           = 100;
    b.monetary_microunits    = 100;
    b.max_concurrency        = 1;
    b.max_program_operations = 1;
    b.max_core_steps         = 10;
    return b;
}

std::string make_prog_version_id() { return digest('1'); }
std::string make_bundle_id() { return digest('2'); }
std::string make_binding_fp() { return digest('3'); }
std::string make_core_gen_id() { return digest('4'); }

CoreCheckpointIdentity make_core_cp_id(std::string_view run_id, std::uint64_t seq) {
    const auto gen_id = make_core_gen_id();
    return CoreCheckpointIdentity{
        "main",
        gen_id,
        program_root_core_thread_id(run_id, gen_id),
        "checkpoint-" + std::to_string(seq),
        1,
    };
}

RunInvocation make_invocation(std::string_view owner, std::string_view run_id) {
    RunInvocation inv;
    inv.owner_scope        = std::string(owner);
    inv.agent_id           = "agent-a";
    inv.program_version_id = make_prog_version_id();
    inv.run_id             = std::string(run_id);
    inv.budget             = make_budget();
    inv.input              = json{{"input", 1}};
    inv.message_sequence   = 1;
    inv.idempotency_key    = "idem-" + std::string(run_id);
    inv.correlation_id     = "trace-" + std::string(run_id);
    return inv;
}

ProgramEvent make_event(std::string_view    run_id,
                        std::uint64_t       sequence,
                        ProgramEventKind    kind,
                        ProgramEventPayload payload,
                        std::int64_t        time_ms) {
    ProgramEvent ev;
    ev.sequence           = sequence;
    ev.timestamp_ms       = time_ms;
    ev.run_id             = std::string(run_id);
    ev.program_version_id = make_prog_version_id();
    ev.bundle_id          = make_bundle_id();
    ev.operation_id       = "root";
    ev.core_generation_id = make_core_gen_id();
    ev.core_run_id        = program_root_core_thread_id(run_id, ev.core_generation_id);
    ev.trace_id           = "trace-" + std::string(run_id);
    ev.kind               = kind;
    ev.payload            = std::move(payload);
    ev.attempt            = 1;
    return ProgramEvent::create(std::move(ev));
}

ProgramContinuation make_continuation(std::string_view op, ContinuationState state, std::uint64_t attempt,
                                      std::uint64_t fence) {
    ProgramContinuation cont;
    cont.operation_id = std::string(op);
    cont.state        = state;
    cont.attempt      = attempt;
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    cont.fence        = fence;
#else
    (void)fence;
#endif
    return cont;
}

std::uint64_t run_fence(const ProgramRunRecord& run) noexcept {
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    return run.continuation().fence;
#else
    (void)run;
    return 1;
#endif
}

template <typename Store>
std::optional<ProgramRunRecord> store_load(const Store& store, std::string_view owner, std::string_view run_id) {
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    return store.load_sync(owner, run_id);
#else
    return store.load(owner, run_id);
#endif
}

template <typename Store>
std::optional<ProgramJournalRecord> store_latest(const Store& store, std::string_view owner, std::string_view run_id) {
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    return store.latest_sync(owner, run_id);
#else
    return store.latest(owner, run_id);
#endif
}

template <typename Store>
ProgramTransitionPublishResult store_compare_publish(Store&                       store,
                                                     std::string_view             owner,
                                                     std::string_view             expected_head,
                                                     std::uint64_t                expected_fence,
                                                     ProgramTransitionPublication pub) {
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    return store.compare_publish_sync(owner, expected_head, expected_fence, std::move(pub));
#else
    (void)expected_fence;
    return store.compare_publish(owner, expected_head, std::move(pub));
#endif
}

std::string to_state_string(ContinuationState state) {
    return std::string(to_string(state));
}

std::string to_publish_result_string(ProgramTransitionPublishResult result) {
    switch (result) {
        case ProgramTransitionPublishResult::Published: return "Published";
        case ProgramTransitionPublishResult::AlreadyPresent: return "AlreadyPresent";
        case ProgramTransitionPublishResult::Conflict: return "Conflict";
        default: break;
    }
    return "Other(" + std::to_string(static_cast<unsigned>(result)) + ")";
}

#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
std::string to_reencode_status_string(ProgramTransitionLegacyReencodeStatus status) {
    switch (status) {
        case ProgramTransitionLegacyReencodeStatus::Completed: return "Completed";
        case ProgramTransitionLegacyReencodeStatus::NothingToReencode: return "NothingToReencode";
        case ProgramTransitionLegacyReencodeStatus::PartialProgress: return "PartialProgress";
        case ProgramTransitionLegacyReencodeStatus::RequiresCurrentWriteFormat: return "RequiresCurrentWriteFormat";
    }
    return "Unknown";
}
#endif

ProgramTransitionPublication build_start_publication(std::string_view owner, std::string_view run_id) {
    const auto b = make_budget();
    ProgramJournalRecordData jd;
    jd.run_id             = std::string(run_id);
    jd.program_version_id = make_prog_version_id();
    jd.bundle_id          = make_bundle_id();
    jd.sequence           = 1;
    jd.continuation       = make_continuation("root", ContinuationState::Running, 1, 1);
    jd.remaining_budget   = b;
    jd.timestamp_ms       = 10;
    auto journal          = ProgramJournalRecord::create(std::move(jd));

    ProgramRunRecordData rd;
    rd.owner_scope         = std::string(owner);
    rd.run_id              = std::string(run_id);
    rd.program_version_id  = journal.program_version_id;
    rd.bundle_id           = journal.bundle_id;
    rd.binding_fingerprint = make_binding_fp();
    rd.invocation          = make_invocation(owner, run_id);
    rd.continuation        = journal.continuation;
    rd.remaining_budget    = b;
    rd.journal_head        = journal.id;
    rd.event_sequence      = 1;
    rd.created_at_ms       = 10;
    rd.updated_at_ms       = 10;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(rd)),
        std::move(journal),
        {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{b}, 10)},
        {},
    };
    return pub;
}

ProgramTransitionPublication build_step_publication(const ProgramRunRecord&     loaded,
                                                      const ProgramJournalRecord& prev_journal) {
    const auto          next_seq = prev_journal.sequence + 1;
    const auto          next_ev  = loaded.event_sequence() + 1;
    const auto          fence    = run_fence(loaded);
    const std::int64_t  time_ms  = 10 + static_cast<std::int64_t>(next_seq) * 10;

    ProgramJournalRecordData jd;
    jd.previous_id        = prev_journal.id;
    jd.run_id             = loaded.run_id();
    jd.program_version_id = loaded.program_version_id();
    jd.bundle_id          = loaded.bundle_id();
    jd.sequence           = next_seq;
    jd.continuation       = make_continuation("root", ContinuationState::Running, 1, fence);
    jd.remaining_budget   = loaded.remaining_budget();
    jd.core_checkpoint    = prev_journal.core_checkpoint;
    jd.timestamp_ms       = time_ms;
    auto journal          = ProgramJournalRecord::create(std::move(jd));

    ProgramRunRecordData rd;
    rd.owner_scope         = loaded.owner_scope();
    rd.run_id              = loaded.run_id();
    rd.program_version_id  = loaded.program_version_id();
    rd.bundle_id           = loaded.bundle_id();
    rd.binding_fingerprint = loaded.binding_fingerprint();
    rd.invocation          = loaded.invocation();
    rd.continuation        = journal.continuation;
    rd.remaining_budget    = journal.remaining_budget;
    rd.exact_checkpoint    = loaded.exact_checkpoint();
    rd.journal_head        = journal.id;
    rd.event_sequence      = next_ev;
    rd.created_at_ms       = loaded.created_at_ms();
    rd.updated_at_ms       = time_ms;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(rd)),
        std::move(journal),
        {make_event(loaded.run_id(), next_ev, ProgramEventKind::Emit,
                    ProgramEmitEvent{"root", json{{"step", next_seq}}}, time_ms)},
        {},
    };
    return pub;
}

ProgramTransitionPublication build_finish_publication(const ProgramRunRecord&     loaded,
                                                        const ProgramJournalRecord& prev_journal) {
    const auto         next_seq = prev_journal.sequence + 1;
    const auto         next_ev  = loaded.event_sequence() + 1;
    const auto         fence    = run_fence(loaded);
    const auto         cp       = make_core_cp_id(loaded.run_id(), next_seq);
    const std::int64_t time_ms  = 20 + static_cast<std::int64_t>(next_seq) * 10;

    ProgramJournalRecordData jd;
    jd.previous_id        = prev_journal.id;
    jd.run_id             = loaded.run_id();
    jd.program_version_id = loaded.program_version_id();
    jd.bundle_id          = loaded.bundle_id();
    jd.sequence           = next_seq;
    jd.continuation       = make_continuation("root", ContinuationState::Completed, 1, fence);
    jd.remaining_budget   = loaded.remaining_budget();
    jd.core_checkpoint    = cp;
    jd.timestamp_ms       = time_ms;
    auto journal          = ProgramJournalRecord::create(std::move(jd));

    ProgramResultData outcome;
    outcome.status             = ProgramTerminalStatus::Completed;
    outcome.run_id             = loaded.run_id();
    outcome.program_version_id = loaded.program_version_id();
    outcome.bundle_id          = loaded.bundle_id();
    outcome.attempt            = 1;
    outcome.output             = json{{"ok", true}};
    outcome.remaining_budget   = journal.remaining_budget;
    outcome.checkpoint         = cp;
    auto result                = ProgramResult::create(std::move(outcome));

    ProgramRunRecordData rd;
    rd.owner_scope         = loaded.owner_scope();
    rd.run_id              = loaded.run_id();
    rd.program_version_id  = loaded.program_version_id();
    rd.bundle_id           = loaded.bundle_id();
    rd.binding_fingerprint = loaded.binding_fingerprint();
    rd.invocation          = loaded.invocation();
    rd.continuation        = journal.continuation;
    rd.remaining_budget    = journal.remaining_budget;
    rd.exact_checkpoint    = cp;
    rd.terminal_result     = result;
    rd.journal_head        = journal.id;
    rd.event_sequence      = next_ev;
    rd.created_at_ms       = loaded.created_at_ms();
    rd.updated_at_ms       = time_ms;

    ProgramTransitionPublication pub{
        ProgramRunRecord::create(std::move(rd)),
        std::move(journal),
        {make_event(loaded.run_id(), next_ev, ProgramEventKind::Terminal,
                    ProgramTerminalEvent{ProgramTerminalStatus::Completed}, time_ms)},
        {},
    };
    return pub;
}

std::string resolve_target(std::string_view backend, std::string_view arg) {
    if (backend == "postgres" && arg == "env:NEOGRAPH_COMPAT_PG_URL") {
        const char* val = std::getenv("NEOGRAPH_COMPAT_PG_URL");
        if (!val || !*val) {
            throw std::runtime_error("NEOGRAPH_COMPAT_PG_URL is not set");
        }
        return std::string(val);
    }
    return std::string(arg);
}

#if NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES
struct PgConnGuard {
    PGconn* conn = nullptr;
    ~PgConnGuard() {
        if (conn) PQfinish(conn);
    }
};

struct PgResGuard {
    PGresult* res = nullptr;
    ~PgResGuard() {
        if (res) PQclear(res);
    }
};

bool is_valid_temp_db_name(std::string_view name) {
    constexpr std::string_view kPrefix = "ng_compat_";
    if (name.size() <= kPrefix.size() || name.size() > 63 || name.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    for (const char ch : name) {
        if (!(std::islower(static_cast<unsigned char>(ch)) || std::isdigit(static_cast<unsigned char>(ch)) ||
              ch == '_')) {
            return false;
        }
    }
    return true;
}

PGconn* pg_connect_checked(const std::string& conninfo) {
    PGconn* conn = PQconnectdb(conninfo.c_str());
    if (!conn || PQstatus(conn) != CONNECTION_OK) {
        std::string msg = conn ? PQerrorMessage(conn) : "PQconnectdb returned null";
        if (conn) PQfinish(conn);
        throw std::runtime_error("PostgreSQL connection failed: " + msg);
    }
    return conn;
}

int cmd_pg_create_or_drop_db(bool create, const std::string& admin_conninfo, const std::string& db_name) {
    if (!is_valid_temp_db_name(db_name)) {
        throw std::invalid_argument("Invalid compat test PostgreSQL database identifier");
    }
    PgConnGuard guard{pg_connect_checked(admin_conninfo)};
    const std::string sql = create ? ("CREATE DATABASE \"" + db_name + "\"")
                                   : ("DROP DATABASE IF EXISTS \"" + db_name + "\" WITH (FORCE)");
    PgResGuard res{PQexec(guard.conn, sql.c_str())};
    if (!res.res || PQresultStatus(res.res) != PGRES_COMMAND_OK) {
        throw std::runtime_error(PQerrorMessage(guard.conn));
    }
    std::cout << json{{"ok", true}, {"database", db_name}}.dump() << "\n";
    return 0;
}

int cmd_pg_inspect_triggers(const std::string& conninfo) {
    PgConnGuard guard{pg_connect_checked(conninfo)};
    const char* trig_sql =
        "SELECT c.relname, t.tgname, t.tgenabled::text "
        "FROM pg_catalog.pg_trigger t "
        "JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid "
        "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
        "WHERE n.nspname = current_schema() AND c.relkind = 'r' AND NOT t.tgisinternal "
        "ORDER BY c.relname, t.tgname";
    PgResGuard tres{PQexec(guard.conn, trig_sql)};
    if (!tres.res || PQresultStatus(tres.res) != PGRES_TUPLES_OK) {
        throw std::runtime_error(PQerrorMessage(guard.conn));
    }
    json triggers = json::array();
    for (int i = 0; i < PQntuples(tres.res); ++i) {
        triggers.push_back(json{{"table", PQgetvalue(tres.res, i, 0)},
                                {"name", PQgetvalue(tres.res, i, 1)},
                                {"enabled", PQgetvalue(tres.res, i, 2)}});
    }

    const char* count_sql =
        "SELECT CASE WHEN to_regclass('neograph_program_transition_run_heads_v2') IS NULL "
        "THEN -1 ELSE (SELECT COUNT(*)::bigint FROM neograph_program_transition_run_heads_v2) END";
    PgResGuard cres{PQexec(guard.conn, count_sql)};
    if (!cres.res || PQresultStatus(cres.res) != PGRES_TUPLES_OK || PQntuples(cres.res) != 1) {
        throw std::runtime_error(PQerrorMessage(guard.conn));
    }
    const std::int64_t head_rows = std::stoll(PQgetvalue(cres.res, 0, 0));
    std::cout << json{{"ok", true}, {"triggers", std::move(triggers)}, {"legacy_head_rows", head_rows}}.dump() << "\n";
    return 0;
}
#endif

template <typename Store>
int run_store_command(std::string_view              cmd,
                      const std::vector<std::string>& args,
                      Store&                          store) {
    if (cmd == "open-only") {
        std::cout << json{{"ok", true}}.dump() << "\n";
        return 0;
    }
    if (cmd == "publish-start") {
        if (args.size() != 5) throw std::invalid_argument("publish-start expects <backend> <target> <owner> <run_id>");
        const auto pub = build_start_publication(args[3], args[4]);
        // Initial publish uses the initial fence (1); older binaries ignore it.
        const auto res = store_compare_publish(store, args[3], "", 1, pub);
        std::cout << json{{"ok", true},
                          {"result", to_publish_result_string(res)},
                          {"journal_head", pub.journal_record.id},
                          {"event_sequence", pub.run_record.event_sequence()},
                          {"state", to_state_string(pub.run_record.continuation().state)}}
                         .dump()
                  << "\n";
        return 0;
    }
    if (cmd == "publish-step") {
        if (args.size() != 5) throw std::invalid_argument("publish-step expects <backend> <target> <owner> <run_id>");
        const auto loaded       = store_load(store, args[3], args[4]);
        const auto prev_journal = store_latest(store, args[3], args[4]);
        if (!loaded || !prev_journal) {
            throw std::runtime_error("publish-step: run not found");
        }
        const auto pub = build_step_publication(*loaded, *prev_journal);
        const auto res = store_compare_publish(store, args[3], prev_journal->id, run_fence(*loaded), pub);
        std::cout << json{{"ok", true},
                          {"result", to_publish_result_string(res)},
                          {"journal_head", pub.journal_record.id},
                          {"event_sequence", pub.run_record.event_sequence()},
                          {"state", to_state_string(pub.run_record.continuation().state)}}
                         .dump()
                  << "\n";
        return 0;
    }
    if (cmd == "publish-finish") {
        if (args.size() != 5) throw std::invalid_argument("publish-finish expects <backend> <target> <owner> <run_id>");
        auto loaded       = store_load(store, args[3], args[4]);
        auto prev_journal = store_latest(store, args[3], args[4]);
        if (!loaded || !prev_journal) {
            const auto start_pub = build_start_publication(args[3], args[4]);
            // Initial publish uses the initial fence (1); older binaries ignore it.
            const auto start_res = store_compare_publish(store, args[3], "", 1, start_pub);
            if (start_res != ProgramTransitionPublishResult::Published &&
                start_res != ProgramTransitionPublishResult::AlreadyPresent) {
                throw std::runtime_error("publish-finish initial start returned " +
                                         to_publish_result_string(start_res));
            }
            loaded       = store_load(store, args[3], args[4]);
            prev_journal = store_latest(store, args[3], args[4]);
            if (!loaded || !prev_journal) {
                throw std::runtime_error("publish-finish: started run could not be loaded");
            }
        }
        const auto pub = build_finish_publication(*loaded, *prev_journal);
        const auto res = store_compare_publish(store, args[3], prev_journal->id, run_fence(*loaded), pub);
        std::cout << json{{"ok", true},
                          {"result", to_publish_result_string(res)},
                          {"journal_head", pub.journal_record.id},
                          {"event_sequence", pub.run_record.event_sequence()},
                          {"state", to_state_string(pub.run_record.continuation().state)}}
                         .dump()
                  << "\n";
        return 0;
    }
    if (cmd == "load-run") {
        if (args.size() != 5) throw std::invalid_argument("load-run expects <backend> <target> <owner> <run_id>");
        const auto loaded = store_load(store, args[3], args[4]);
        if (!loaded) {
            std::cout << json{{"ok", true}, {"found", false}}.dump() << "\n";
            return 0;
        }
        std::cout << json{{"ok", true},
                          {"found", true},
                          {"run_id", loaded->run_id()},
                          {"journal_head", loaded->journal_head()},
                          {"event_sequence", loaded->event_sequence()},
                          {"state", to_state_string(loaded->continuation().state)},
                          {"has_terminal", loaded->terminal_result().has_value()}}
                         .dump()
                  << "\n";
        return 0;
    }
#if NEOGRAPH_COMPAT_PROBE_ROLE_NEW
    if (cmd == "reencode") {
        if (args.size() != 5) throw std::invalid_argument("reencode expects <backend> <target> <owner> <max_units>");
        ProgramTransitionLegacyReencodeOptions opts;
        opts.max_units = parse_non_negative_u64(args[4], "max_units");
        const auto res = store.reencode_finished_legacy_sync(args[3], opts);
        std::cout << json{{"ok", true},
                          {"status", to_reencode_status_string(res.status)},
                          {"reencoded_runs", res.reencoded_runs},
                          {"reencoded_lineages", res.reencoded_lineages},
                          {"reencoded_relations", res.reencoded_relations},
                          {"skipped_live_runs", res.skipped_live_runs},
                          {"remaining_units", res.remaining_units},
                          {"detail", res.detail}}
                         .dump()
                  << "\n";
        return 0;
    }
#endif
    throw std::invalid_argument("Unknown store command: " + std::string(cmd));
}

template <typename CpStore>
int run_checkpoint_command(std::string_view cmd, const std::vector<std::string>& args, CpStore& store) {
    if (cmd == "checkpoint-roundtrip") {
        if (args.size() != 6) {
            throw std::invalid_argument("checkpoint-roundtrip expects <backend> <target> <thread_id> <cp_id> <step>");
        }
        const std::int64_t step = std::stoll(args[5]);
        const json expected_cv = json{
            {"channels", json{{"v", json{{"version", 1}, {"value", step}}}}},
            {"global_version", 1},
        };
        Checkpoint cp;
        cp.id               = args[4];
        cp.thread_id        = args[3];
        cp.channel_values   = expected_cv;
        cp.channel_versions = json{{"v", 1}};
        cp.current_node     = "graph_node";
        cp.next_nodes       = {"__end__"};
        cp.interrupt_phase  = CheckpointPhase::Completed;
        cp.metadata         = json::object();
        cp.step             = step;
        cp.timestamp        = 1700000000000LL + step;
        store.save(cp);

        const auto by_id  = store.load_by_id(args[4]);
        const auto latest = store.load_latest(args[3]);
        if (!by_id || !latest || by_id->id != args[4] || latest->id != args[4] || by_id->step != step ||
            by_id->channel_values != expected_cv || latest->channel_values != expected_cv) {
            throw std::runtime_error("checkpoint-roundtrip verification mismatch");
        }
        std::cout << json{{"ok", true}, {"id", by_id->id}, {"step", by_id->step}, {"value", by_id->channel_values}}.dump()
                  << "\n";
        return 0;
    }
    if (cmd == "checkpoint-load") {
        if (args.size() != 5) {
            throw std::invalid_argument("checkpoint-load expects <backend> <target> <thread_id> <cp_id>");
        }
        const auto by_id  = store.load_by_id(args[4]);
        const auto latest = store.load_latest(args[3]);
        if (!by_id || !latest) {
            std::cout << json{{"ok", true}, {"found", false}}.dump() << "\n";
            return 0;
        }
        std::cout << json{{"ok", true},
                          {"found", true},
                          {"id", by_id->id},
                          {"latest_id", latest->id},
                          {"step", by_id->step},
                          {"value", by_id->channel_values}}
                         .dump()
                  << "\n";
        return 0;
    }
    throw std::invalid_argument("Unknown checkpoint command: " + std::string(cmd));
}

}  // namespace

int main(int argc, char** argv) {
    try {
        std::vector<std::string> args;
        args.reserve(static_cast<std::size_t>(argc));
        for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
        if (args.empty()) {
            throw std::invalid_argument("Expected subcommand");
        }
        const std::string& cmd = args[0];

#if NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES
        if (cmd == "pg-create-db" || cmd == "pg-drop-db") {
            if (args.size() != 3) throw std::invalid_argument(cmd + " expects <admin_target> <db_name>");
            return cmd_pg_create_or_drop_db(cmd == "pg-create-db", resolve_target("postgres", args[1]), args[2]);
        }
        if (cmd == "pg-inspect-triggers") {
            if (args.size() != 2) throw std::invalid_argument("pg-inspect-triggers expects <target>");
            return cmd_pg_inspect_triggers(resolve_target("postgres", args[1]));
        }
#endif

        if (args.size() < 3) {
            throw std::invalid_argument("Expected <command> <backend> <target> ...");
        }
        const std::string& backend = args[1];
        const std::string  target  = resolve_target(backend, args[2]);

        if (cmd == "checkpoint-roundtrip" || cmd == "checkpoint-load") {
            if (backend == "sqlite") {
                SqliteCheckpointStore cp_store(target);
                return run_checkpoint_command(cmd, args, cp_store);
            }
#if NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES
            if (backend == "postgres") {
                PostgresCheckpointStore cp_store(target, 2);
                return run_checkpoint_command(cmd, args, cp_store);
            }
#endif
            throw std::invalid_argument("Unsupported backend for checkpoint command: " + backend);
        }

        if (backend == "sqlite") {
            SQLiteProgramTransitionStore store(target);
            return run_store_command(cmd, args, store);
        }
#if NEOGRAPH_COMPAT_PROBE_HAVE_POSTGRES
        if (backend == "postgres") {
            PostgreSQLProgramTransitionStore store(target);
            return run_store_command(cmd, args, store);
        }
#endif
        throw std::invalid_argument("Unsupported backend: " + backend);
    } catch (const std::exception& ex) {
        std::cout << json{{"ok", false}, {"error", ex.what()}}.dump() << "\n";
        return 2;
    }
}

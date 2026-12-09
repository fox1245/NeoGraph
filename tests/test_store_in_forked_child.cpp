// A store that a child made by fork inherited from its parent. The copy refuses every operation with
// StoreOpenedInAnotherProcess before it touches the connection or takes the store's lock, and destroying it calls
// nothing that would close the parent's connection. The parent's store works before and after the fork.
//
// Each test forks; a child reports through its exit status and never returns into the test runner (fork_child.h). A
// child that hangs is ended with its test by the test's TIMEOUT property.
#include "fork_child.h"

#if defined(NEOGRAPH_TESTS_HAVE_FORK)

#include "../src/core/process_generation.h"
#include "../src/core/tool_failure.h"
#include "fixtures/unique_temp_dir.h"

#include <neograph/async/run_sync.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/configuration_failure.h>
#include <neograph/graph/sqlite_checkpoint.h>
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_POSTGRES)
#include <neograph/graph/postgres_checkpoint.h>
#endif
#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/host_admission.h>
#include <neograph/research/sqlite_evidence_ledger.h>
#include <neograph/runtime_context.h>
#include <neograph/sqlite_runtime_stores.h>
#include <neograph/store_opened_in_another_process.h>
#include <neograph/tool.h>
#include <neograph/tool_execution.h>
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE) || \
    defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_POSTGRES)
#include <neograph/program/admission.h>
#include <neograph/program/bundle.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/registry.h>
#include <neograph/program/replay.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>
#include <neograph/program/version.h>
#endif
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE)
#include "../src/program/sqlite_v3_store_shadow.h"
#include "fixtures/typed_provider.h"
#include <neograph/program/sqlite_core_tool_grant_store.h>
#include <neograph/program/sqlite_provider_call_broker.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#endif
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_POSTGRES)
#include "../src/program/postgres_v3_source.h"
#include <neograph/program/postgres_store.h>
#include <neograph/program/postgres_transition_store.h>
#include <libpq-fe.h>
#endif
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_HARNESS)
#include <neograph/mcp/harness.h>
#include <neograph/mcp/harness_program_store.h>
#include <neograph/mcp/sqlite_harness_store.h>
#include <neograph/program/contract.h>
#include <neograph/program/registry.h>
#include <neograph/program/replay.h>
#include <neograph/program/transition_store.h>
#endif

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <asio/awaitable.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <latch>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

using namespace neograph;
using test::ForkChildEnd;
using test::run_in_forked_child;

#if defined(__linux__)
namespace {
// The calls of getpid that this thread made, in the whole program (the libraries are linked into it).
thread_local std::uint64_t process_id_calls_on_this_thread = 0;
}  // namespace

// Every call of getpid in this test program is counted on the thread that makes it and answered by the system call.
extern "C" pid_t getpid() noexcept {
    ++process_id_calls_on_this_thread;
    return static_cast<pid_t>(::syscall(SYS_getpid));
}
#endif

namespace {

// One public operation of a store, called with arguments the store accepts.
struct Operation {
    std::string           name;
    std::function<void()> call;
};

// A child that called the operations of a store: 0 when each was refused with StoreOpenedInAnotherProcess, otherwise
// the first that was not: kNotRefused + its index when it returned, kOtherError + its index when it threw something
// else. A store has fewer than kStatusesPerKind operations.
constexpr int kStatusesPerKind = 50;
constexpr int kNotRefused      = 10;
constexpr int kOtherError      = kNotRefused + kStatusesPerKind;

// With `announce`, each operation's name is written to the test's error output before it is called, so that a child
// ended by the test's TIMEOUT names the operation that did not return.
int refuse_every_operation(const std::vector<Operation>& operations, bool announce = false) {
    for (std::size_t index = 0; index != operations.size(); ++index) {
        if (announce) {
            const std::string line = "the child calls " + operations[index].name + "\n";
            static_cast<void>(::write(STDERR_FILENO, line.data(), line.size()));
        }
        try {
            operations[index].call();
            return kNotRefused + static_cast<int>(index);
        } catch (const StoreOpenedInAnotherProcess&) {
        } catch (...) {
            return kOtherError + static_cast<int>(index);
        }
    }
    return 0;
}

std::string describe(const std::vector<Operation>& operations, const ForkChildEnd& end) {
    const auto name = [&operations](int index) {
        return index >= 0 && static_cast<std::size_t>(index) < operations.size() ? operations[index].name
                                                                                   : std::string("?");
    };
    if (end.exited && end.status >= kOtherError && end.status < kOtherError + kStatusesPerKind)
        return name(end.status - kOtherError) + " threw another error in the child";
    if (end.exited && end.status >= kNotRefused && end.status < kNotRefused + kStatusesPerKind)
        return name(end.status - kNotRefused) + " was not refused in the child";
    std::string text = "the child ";
    text += end.exited ? "exited with status " + std::to_string(end.status)
                       : "was ended by signal " + std::to_string(end.signal);
    return text;
}

// Closing a connection: counted through SQLite's trace hook, which the library calls from its close functions.
std::atomic<int> closes_seen{0};

int count_close(unsigned, void*, void*, void*) {
    closes_seen.fetch_add(1, std::memory_order_relaxed);
    return 0;
}

void watch_closing(sqlite3* connection) {
    if (sqlite3_trace_v2(connection, SQLITE_TRACE_CLOSE, &count_close, nullptr) != SQLITE_OK)
        throw std::runtime_error("cannot watch the store's connection");
}

// Holds a thread of the parent inside a write of the store: another connection holds the database's write lock, and
// the busy handler that SQLite calls while the write waits (with the store's lock and the connection held) waits until
// the test lets it go.
struct BusyGate {
    std::latch        inside{1};
    std::latch        release{1};
    std::atomic<bool> entered{false};
};

int wait_while_busy(void* context, int) {
    auto& gate = *static_cast<BusyGate*>(context);
    if (!gate.entered.exchange(true)) gate.inside.count_down();
    gate.release.wait();
    return 0;  // the waiting write gives up with SQLITE_BUSY
}

class WriteLock {
public:
    explicit WriteLock(const std::string& path) {
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK ||
            sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK)
            throw std::runtime_error("cannot take the database's write lock");
    }
    ~WriteLock() {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(db_);
    }
    WriteLock(const WriteLock&)            = delete;
    WriteLock& operator=(const WriteLock&) = delete;

private:
    sqlite3* db_ = nullptr;
};

std::string sha(char c) { return "sha256:" + std::string(64, c); }

// ---- The owners. Each opens one store and names its operations, a write and the read of that write. ----

class EvidenceLedgerOwner {
public:
    static constexpr const char* kName = "EvidenceLedger";
    explicit EvidenceLedgerOwner(const std::string& path)
        : store_(std::make_unique<research::SqliteEvidenceLedger>(path)) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) { store_->register_source(source("written-" + std::to_string(n))); }
    bool read_back(int n) const { return store_->source("written-" + std::to_string(n)).has_value(); }

    std::vector<Operation> operations() {
        return {
            {"register_source", [this] { store_->register_source(source("source-1")); }},
            {"source", [this] { static_cast<void>(store_->source("source-1")); }},
            {"create_task", [this] { store_->create_task(task()); }},
            {"task", [this] { static_cast<void>(store_->task("owner-a", "extract-1")); }},
            {"tasks", [this] { static_cast<void>(store_->tasks("owner-a", true)); }},
            {"acquire_lease",
             [this] {
                 if (auto lease = store_->acquire_lease({"extract-1", "lease-1", "worker-1", "owner-a", 1'000}))
                     lease_ = *lease;
             }},
            {"renew_lease", [this] { static_cast<void>(store_->renew_lease(lease_, 1'001)); }},
            {"expire_leases", [this] { static_cast<void>(store_->expire_leases("owner-a", 1'002)); }},
            {"publish", [this] { static_cast<void>(store_->publish(lease_, artifact(), 1'003)); }},
            {"artifacts_for_claim",
             [this] { static_cast<void>(store_->artifacts_for_claim("owner-a", "claim-1")); }},
            {"source_lifecycle",
             [this] { static_cast<void>(store_->source_lifecycle("owner-a", "source-1", 1'004)); }},
            {"resolve_claim", [this] { static_cast<void>(store_->resolve_claim("owner-a", "claim-1")); }},
        };
    }

private:
    static research::SourceIdentity source(const std::string& id) {
        research::SourceIdentity source;
        source.source_id         = id;
        source.canonical_locator = "doi:10.1000/" + id;
        source.version           = "v1";
        source.content_hash      = "sha256:" + id;
        source.metadata          = json::object();
        return source;
    }
    static research::ResearchTaskSpec task() {
        research::ResearchTaskSpec task;
        task.task_id           = "extract-1";
        task.objective_id      = "objective-1";
        task.source_id         = "source-1";
        task.claim_id          = "claim-1";
        task.owner_scope       = "owner-a";
        task.scope             = "methods";
        task.lease_duration_ms = 100;
        task.requirements      = json::object();
        return task;
    }
    research::EvidenceArtifact artifact() const {
        research::EvidenceArtifact artifact;
        artifact.artifact_id         = "artifact-1";
        artifact.task_id             = lease_.task_id;
        artifact.source_id           = "source-1";
        artifact.claim_id            = "claim-1";
        artifact.owner_scope         = lease_.owner_scope;
        artifact.source_version      = "v1";
        artifact.source_content_hash = "sha256:source-1";
        artifact.polarity            = research::EvidencePolarity::Supports;
        artifact.evidence_locator    = "page-1";
        artifact.observation         = "observed";
        artifact.searched_scope      = "pages 1-2";
        artifact.conditions          = json::object();
        artifact.applicability       = json::object();
        artifact.uncertainty         = json::object();
        artifact.confidence          = 0.5;
        artifact.worker_id           = lease_.worker_id;
        artifact.model_id            = "model";
        artifact.tool_id             = "tool";
        artifact.program_version_id  = "program-v1";
        artifact.program_run_id      = "run-1";
        artifact.provenance          = json::object();
        return artifact;
    }

    std::unique_ptr<research::SqliteEvidenceLedger> store_;
    research::ResearchTaskLease                     lease_;
};

RuntimeHistoryRecord history_record(const std::string& feed_id) {
    RuntimeHistoryRecordData data;
    data.feed_id    = feed_id;
    data.sequence   = 1;
    data.message_id = "message_1";
    data.trust      = RuntimeTrustClass::UntrustedInput;
    data.message.role = sp::Role::User;
    data.message.parts.emplace_back(sp::Text{"message"});
    return RuntimeHistoryRecord::create(std::move(data));
}

class ContextStoreOwner {
public:
    static constexpr const char* kName = "ContextStore";
    explicit ContextStoreOwner(const std::string& path)
        : store_(std::make_unique<SQLiteContextStore>(path)), record_(history_record(kFeed.feed_id)),
          artifact_(make_artifact()) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        const ContextStoreFeed feed{kFeed.owner_id, "written_" + std::to_string(n)};
        if (store_->append_history(feed, history_record(feed.feed_id), {}) != ContextStoreAppendResult::Appended)
            throw std::runtime_error("the history record was not appended");
    }
    bool read_back(int n) const {
        return store_->history_head({kFeed.owner_id, "written_" + std::to_string(n)}).sequence == 1;
    }

    std::vector<Operation> operations() {
        return {
            {"append_history", [this] { static_cast<void>(store_->append_history(kFeed, record_, {})); }},
            {"history_head", [this] { static_cast<void>(store_->history_head(kFeed)); }},
            {"history_record_by_message_id",
             [this] { static_cast<void>(store_->history_record_by_message_id(kFeed, "message_1")); }},
            {"snapshot_history", [this] { range_ = store_->snapshot_history(kFeed, 1, 1); }},
            {"hydrate_history", [this] { static_cast<void>(store_->hydrate_history(range_)); }},
            {"hydrate_records", [this] { static_cast<void>(store_->hydrate_records(range_)); }},
            {"put_artifact", [this] { static_cast<void>(store_->put_artifact(kFeed.owner_id, artifact_)); }},
            {"get_artifact",
             [this] { static_cast<void>(store_->get_artifact(kFeed.owner_id, artifact_.id())); }},
        };
    }

private:
    static ContextArtifact make_artifact() {
        ContextArtifactData data;
        data.kind          = ContextArtifactKind::RequiredSkill;
        data.producer_id   = "skill-resolver.v1";
        data.source_digest = sha('a');
        data.media_type    = "text/markdown";
        data.placement     = ContextPlacement::BeforeLatestUser;
        data.priority      = 100;
        data.required      = true;
        data.content       = json{{"name", "skill"}, {"text", "text"}};
        return ContextArtifact::create(std::move(data));
    }

    inline static const ContextStoreFeed kFeed{"owner_a", "feed"};
    std::unique_ptr<SQLiteContextStore> store_;
    RuntimeHistoryRecord                record_;
    ContextArtifact                     artifact_;
    ContextHistoryRange                 range_;
};

class HookJournalOwner {
public:
    static constexpr const char* kName = "HookJournal";
    explicit HookJournalOwner(const std::string& path)
        // In milliseconds, as the journal stores the deadline: enqueueing the same call again compares them.
        : store_(std::make_unique<SQLiteHookJournal>(path)),
          now_(std::chrono::time_point_cast<std::chrono::milliseconds>(std::chrono::system_clock::now())),
          event_(event(0)), call_(invocation(event_)) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        const auto written = event(n);
        const auto call    = invocation(written);
        written_.insert_or_assign(n, call.id());
        static_cast<void>(store_->enqueue(call, written, 1, deadline()));
    }
    bool read_back(int n) const {
        const auto found = written_.find(n);
        return found != written_.end() && store_->get(found->second).has_value();
    }

    std::vector<Operation> operations() {
        return {
            {"enqueue", [this] { static_cast<void>(store_->enqueue(call_, event_, 2, deadline())); }},
            {"publish", [this] { static_cast<void>(store_->publish(call_.id())); }},
            {"claim",
             [this] {
                 if (const auto lease = store_->claim(call_.id(), "worker", now_, std::chrono::seconds(1)))
                     fence_ = lease->fencing_token;
             }},
            {"settle", [this] { static_cast<void>(store_->settle(call_.id(), fence_, receipt(), now_)); }},
            {"reconcile",
             [this] {
                 static_cast<void>(store_->reconcile(call_.id(), HookExecutionState::ReconciliationRequired,
                                                     sha('f'), fence_, receipt()));
             }},
            {"pending", [this] { static_cast<void>(store_->pending()); }},
            {"reconciliation_required", [this] { static_cast<void>(store_->reconciliation_required()); }},
            {"get", [this] { static_cast<void>(store_->get(call_.id())); }},
        };
    }

private:
    static RuntimeEvent event(int n) {
        return RuntimeEvent::create({{}, 1, HookPhase::BeforeToolExecution, "event", "owner", "run", json{{"n", n}}});
    }
    static HookInvocation invocation(const RuntimeEvent& event) {
        return HookInvocation::create({{}, sha('a'), event.id(), "audit", HookPhase::BeforeToolExecution,
                                       HookDelivery::BlockingMandatory, HookFailureMode::FailClosed,
                                       HookIdempotency::Idempotent, ToolEffectClass::ReadOnly, {}, {},
                                       json::object()});
    }
    std::chrono::system_clock::time_point deadline() const { return now_ + std::chrono::hours(1); }
    HookExecutionReceipt receipt() const {
        return HookExecutionReceipt::create(
            {call_.id(), 1, HookExecutionState::Succeeded, {"effect", true, true, {}}, {}});
    }

    std::unique_ptr<SQLiteHookJournal>      store_;
    std::chrono::system_clock::time_point   now_;
    RuntimeEvent                            event_;
    HookInvocation                          call_;
    std::uint64_t                           fence_ = 0;
    std::map<int, std::string>              written_;
};

class ReceiptStoreOwner {
public:
    static constexpr const char* kName = "ProviderDispatchReceiptStore";
    explicit ReceiptStoreOwner(const std::string& path)
        : store_(std::make_unique<SQLiteProviderDispatchReceiptStore>(path)),
          receipt_(ProviderDispatchReceipt::create(
              {"dispatch", sha('a'), sha('b'), sha('c'), "model", ProviderMode::Collect})),
          outcome_(ProviderDispatchOutcomeReceipt::create(
              {"dispatch", receipt_.id(), ProviderDispatchState::Succeeded, sha('d'), {}})) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        if (store_->persist(owner(n), receipt_) != ProviderDispatchReceiptPutResult::Stored)
            throw std::runtime_error("the receipt was not stored");
    }
    bool read_back(int n) const {
        return store_->state(owner(n), "dispatch") == ProviderDispatchState::AdmittedPending;
    }

    std::vector<Operation> operations() {
        return {
            {"persist", [this] { static_cast<void>(store_->persist(receipt_)); }},
            {"persist with an owner", [this] { static_cast<void>(store_->persist("owner_a", receipt_)); }},
            {"state", [this] { static_cast<void>(store_->state("dispatch")); }},
            {"state with an owner", [this] { static_cast<void>(store_->state("owner_a", "dispatch")); }},
            {"settle", [this] { static_cast<void>(store_->settle("owner_a", outcome_)); }},
            {"outcome", [this] { static_cast<void>(store_->outcome("owner_a", "dispatch")); }},
        };
    }

private:
    static std::string owner(int n) { return "written_" + std::to_string(n); }

    std::unique_ptr<SQLiteProviderDispatchReceiptStore> store_;
    ProviderDispatchReceipt                              receipt_;
    ProviderDispatchOutcomeReceipt                       outcome_;
};

// A tool that completes on the calling thread.
class WriteTool final : public Tool {
public:
    ChatTool    get_definition() const override { return {"write", "", json::object()}; }
    std::string get_name() const override { return "write"; }
    std::string execute(const json&) override {
        ++runs;
        return "written";
    }
    asio::awaitable<std::string> execute_async(const json& arguments) override { co_return execute(arguments); }
    std::atomic<int> runs{0};
};

// The policy of a tool that writes, as a broker needs it: native asynchronous execution, no retry within a slot.
std::shared_ptr<ToolExecutionController> write_tool_controller() {
    auto                policies = std::make_shared<ToolExecutionPolicyRegistry>();
    ToolExecutionPolicy policy;
    policy.implementation = ToolExecutionImplementation::NativeAsync;
    policy.effect         = ToolEffectClass::ExternalWrite;
    policy.idempotency    = ToolIdempotency::NonIdempotent;
    policies->upsert("write", policy);
    return std::make_shared<ToolExecutionController>(
        ToolExecutionControllerConfig{policies, std::make_shared<ResourceArbiter>(), nullptr});
}

class ToolEffectBrokerOwner {
public:
    static constexpr const char* kName = "ToolEffectBroker";
    explicit ToolEffectBrokerOwner(const std::string& path)
        : store_(std::make_unique<SQLiteToolEffectBroker>(
              path, std::vector<SQLiteToolExecutableBinding>{{&tool_, "write-executable:v1"}})),
          controller_(make_controller()) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        const auto result = execute("written-" + std::to_string(n));
        if (result.status != ToolTerminalStatus::Succeeded) throw std::runtime_error(result.error);
    }
    bool read_back(int n) {
        const int  runs   = tool_.runs.load();
        const auto result = execute("written-" + std::to_string(n));
        return result.status == ToolTerminalStatus::Succeeded && tool_.runs.load() == runs;
    }

    std::vector<Operation> operations() {
        return {{"execute", [this] { static_cast<void>(execute("run-1")); }}};
    }

private:
    static std::shared_ptr<ToolExecutionController> make_controller() { return write_tool_controller(); }
    ToolExecutionResult execute(const std::string& run) {
        ToolEffectIdentity identity;
        identity.owner_scope  = "tenant";
        identity.run_id       = run;
        identity.thread_id    = "thread";
        identity.task_id      = "s1:act";
        identity.operation_id = "operation";
        identity.grant_id     = "grant";
        identity.tool_call_id = "call-1";
        ToolExecutionContext context;
        context.controller = controller_;
        return async::run_sync(store_->execute(std::move(identity), tool_, json::object(), std::move(context)));
    }

    WriteTool                                tool_;
    std::unique_ptr<SQLiteToolEffectBroker>  store_;
    std::shared_ptr<ToolExecutionController> controller_;
};

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE) || \
    defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_POSTGRES)
namespace fork_program_world {

inline std::string digest_n(std::uint64_t n) {
    char hex[17]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(n));
    return "sha256:" + std::string(48, '0') + std::string(hex);
}

struct ProgramCatalogFixture {
    program::RegistrySnapshot registry;
    program::ProgramBundle    bundle;
    program::AdmissionProfile profile;
    program::PolicySnapshot   policy;
    program::ProgramVersion   version;
};

inline ProgramCatalogFixture make_catalog_fixture(std::string owner_scope, std::uint64_t seq) {
    program::RegistrySnapshotBuilder reg_builder;
    reg_builder.add_reducer(
        program::ExecutableManifest{{program::ExecutableKind::Reducer, "fork-reducer", "1.0.0", digest_n(1000 + seq)},
                                    program::EffectMode::Brokered,
                                    "attestation:fork",
                                    {},
                                    {}},
        [](const json&, const json& incoming) { return json(incoming); });
    auto reg = std::move(reg_builder).build();

    const json definition = {{"schema_version", program::SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                             {"nodes", json{{"main", json{{"type", "fork-reducer"}}}}}};
    program::ProgramBundleData bdata;
    bdata.source_kind                   = program::SourceKind::CppBuilder;
    bdata.source_hash                   = digest_n(2000 + seq);
    bdata.canonical_program_hash        = digest_n(3000 + seq);
    bdata.compiler_build_id             = "fork-compiler/v1";
    bdata.program_schema_version        = 1;
    bdata.registry_snapshot_fingerprint = reg.fingerprint();
    bdata.module_dependency_merkle_root = digest_n(4000 + seq);
    bdata.input_contract                = {1, json{{"type", "object"}}};
    bdata.output_contract               = {1, json{{"type", "object"}}};
    bdata.orchestration_plan            = {1, json{{"entry", "main"}}};
    bdata.sealed_core_definitions       = {{"main", program::sealed_core_definition_hash(definition), definition}};
    bdata.core_plan_identities          = {{"main", digest_n(5000 + seq)}};
    bdata.executable_registry_identities = reg.identities();
    bdata.declared_budget_requirements  = {{"steps", 0, 10}};
    program::ProgramBundle bundle(std::move(bdata));

    program::AdmissionProfileBuilder prof_builder;
    prof_builder.id("fork-profile-" + std::to_string(seq))
        .semantic_version("1.0.0")
        .registry(reg)
        .mode(program::AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(program::SourceKind::CppBuilder)
        .allow_effect_mode(program::EffectMode::Brokered);
    auto profile = std::move(prof_builder).build();

    program::PolicySnapshotBuilder pol_builder;
    pol_builder.id("fork-policy-" + std::to_string(seq))
        .semantic_version("1.0.0")
        .owner_scope(std::move(owner_scope))
        .admission_profile(profile)
        .budget_ceiling({1000, 100, 100, 1, 10, 100, 1, 1, 1});
    auto policy = std::move(pol_builder).build();

    program::ProgramVersion version(program::ProgramVersionData(
        bundle.id(), profile, policy, {}, policy.owner_scope(),
        program::CoreMaterializationReceipt{
            "fork-compiler/v1", reg.fingerprint(), bundle.core_plan_identities(), {}}));
    return {std::move(reg), std::move(bundle), std::move(profile), std::move(policy), std::move(version)};
}

inline program::ProgramTransitionPublication make_publication(std::string_view owner_scope,
                                                                const std::string& run_id,
                                                                std::int64_t ts) {
    const program::RunBudget granted{1000, 100, 100, 1, 1, 10, 1, 1, 1};
    auto                     journal = program::ProgramJournalRecord::create(
        {{}, run_id, sha('1'), sha('2'), 1, {"root", program::ContinuationState::Running, 1}, granted, {},
         std::nullopt, ts});
    program::RunInvocation inv;
    inv.owner_scope        = std::string(owner_scope);
    inv.agent_id           = "agent-a";
    inv.program_version_id = sha('1');
    inv.run_id             = run_id;
    inv.budget             = granted;
    inv.input              = json{{"input", 1}};
    inv.message_sequence   = 1;
    inv.idempotency_key    = "idem-" + run_id;
    inv.correlation_id     = "trace-" + run_id;

    program::ProgramRunRecordData data;
    data.owner_scope         = std::string(owner_scope);
    data.run_id              = run_id;
    data.program_version_id  = sha('1');
    data.bundle_id           = sha('2');
    data.binding_fingerprint = sha('3');
    data.invocation          = std::move(inv);
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = ts;
    data.updated_at_ms       = ts;

    program::ProgramEvent ev;
    ev.sequence           = 1;
    ev.timestamp_ms       = ts;
    ev.run_id             = run_id;
    ev.program_version_id = sha('1');
    ev.bundle_id          = sha('2');
    ev.operation_id       = "root";
    ev.core_generation_id = sha('4');
    ev.core_run_id        = program::program_root_core_thread_id(run_id, sha('4'));
    ev.trace_id           = "trace-" + run_id;
    ev.kind               = program::ProgramEventKind::Started;
    ev.payload            = program::ProgramStartedEvent{granted};
    ev.attempt            = 1;
    return {program::ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {program::ProgramEvent::create(std::move(ev))},
            {}};
}

inline program::ProgramChildRecord make_child(std::string id,
                                              std::string parent_run_id,
                                              program::ProgramChildState state = program::ProgramChildState::Publishing) {
    const program::RunBudget child_grant{100, 10, 10, 1, 1, 1, 0, 0, 0};
    return program::ProgramChildRecord{
        std::move(id), sha('7'), "link-receipt",
        program::ProgramPersistedInvocation{json{{"child", true}}, child_grant, "child-trace",
                                            std::move(parent_run_id), 1},
        state};
}

inline program::ProgramExecutionLease make_lease(const program::ProgramTransitionPublication& publication) {
    const auto& run     = publication.run_record;
    const auto& started = publication.events.front();
    return program::ProgramExecutionLease(program::ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(),
        "main", started.core_generation_id, started.core_run_id, sha('9'), run.updated_at_ms(),
        run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

}  // namespace fork_program_world
#endif

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE)
class ProgramStoreOwner {
public:
    static constexpr const char* kName  = "ProgramStore";
    static constexpr const char* kOwner = "owner-a";

    explicit ProgramStoreOwner(const std::string& path)
        : store_(std::make_unique<program::SQLiteProgramStore>(path)),
          initial_(fork_program_world::make_catalog_fixture(kOwner, 0)) {
        store_->publish_admitted_sync(initial_.bundle, initial_.version);
        if (store_->compare_activate_sync(kOwner, 0, initial_.version.id(),
                                          initial_.policy.fingerprint()) !=
            program::ProgramActivationResult::Activated) {
            throw std::runtime_error("the initial program version was not activated");
        }
    }

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        const auto next = fork_program_world::make_catalog_fixture(kOwner, static_cast<std::uint64_t>(10 + n));
        store_->publish_admitted_sync(next.bundle, next.version);
    }
    bool read_back(int n) const {
        const auto next = fork_program_world::make_catalog_fixture(kOwner, static_cast<std::uint64_t>(10 + n));
        return store_->get_version_sync(kOwner, next.version.id()).has_value();
    }

    std::vector<Operation> operations() {
        const std::string& bid   = initial_.bundle.id();
        const std::string& vid   = initial_.version.id();
        const std::string  phash = initial_.policy.fingerprint();
        return {
            {"publish_admitted_sync",
             [this] { store_->publish_admitted_sync(initial_.bundle, initial_.version); }},
            {"get_bundle_sync(id)", [this, bid] { static_cast<void>(store_->get_bundle_sync(bid)); }},
            {"get_version_sync(id)", [this, vid] { static_cast<void>(store_->get_version_sync(vid)); }},
            {"get_bundle_sync(owner,id)",
             [this, bid] { static_cast<void>(store_->get_bundle_sync(kOwner, bid)); }},
            {"get_version_sync(owner,id)",
             [this, vid] { static_cast<void>(store_->get_version_sync(kOwner, vid)); }},
            {"get_activation_sync", [this] { static_cast<void>(store_->get_activation_sync(kOwner)); }},
            {"get_active_binding_sync", [this] { static_cast<void>(store_->get_active_binding_sync(kOwner)); }},
            {"compare_activate_sync",
             [this, vid, phash] {
                 static_cast<void>(store_->compare_activate_sync(kOwner, 1, vid, phash));
             }},
            {"list_versions_sync", [this] { static_cast<void>(store_->list_versions_sync(kOwner)); }},
            {"collect_garbage_sync",
             [this, vid] { static_cast<void>(store_->collect_garbage_sync(kOwner, {vid})); }},
            {"publish_admitted",
             [this] { async::run_sync(store_->publish_admitted(initial_.bundle, initial_.version)); }},
            {"get_bundle(id)", [this, bid] { static_cast<void>(async::run_sync(store_->get_bundle(bid))); }},
            {"get_version(id)", [this, vid] { static_cast<void>(async::run_sync(store_->get_version(vid))); }},
            {"get_bundle(owner,id)",
             [this, bid] { static_cast<void>(async::run_sync(store_->get_bundle(kOwner, bid))); }},
            {"get_version(owner,id)",
             [this, vid] { static_cast<void>(async::run_sync(store_->get_version(kOwner, vid))); }},
            {"get_activation", [this] { static_cast<void>(async::run_sync(store_->get_activation(kOwner))); }},
            {"get_active_binding",
             [this] { static_cast<void>(async::run_sync(store_->get_active_binding(kOwner))); }},
            {"compare_activate",
             [this, vid, phash] {
                 static_cast<void>(async::run_sync(store_->compare_activate(kOwner, 1, vid, phash)));
             }},
            {"list_versions", [this] { static_cast<void>(async::run_sync(store_->list_versions(kOwner))); }},
            {"collect_garbage",
             [this, vid] { static_cast<void>(async::run_sync(store_->collect_garbage(kOwner, {vid}))); }},
        };
    }

private:
    std::unique_ptr<program::SQLiteProgramStore> store_;
    fork_program_world::ProgramCatalogFixture    initial_;
};

class CoreToolGrantStoreOwner {
public:
    static constexpr const char* kName = "CoreToolGrantStore";
    explicit CoreToolGrantStoreOwner(const std::string& path)
        : store_(std::make_unique<program::SQLiteProgramCoreToolGrantStore>(path)), record_(record("run-1")) {}

    sqlite3* connection() const { return store_->connection_for_testing(); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        if (store_->admit_sync(record(written(n))) != program::ProgramCoreToolGrantAdmission::Admitted)
            throw std::runtime_error("the grant was not admitted");
    }
    bool read_back(int n) const {
        const auto run   = written(n);
        const auto found = record(run);
        return store_->load_sync(context(found)).has_value();
    }

    std::vector<Operation> operations() {
        return {
            {"admit_sync", [this] { static_cast<void>(store_->admit_sync(record_)); }},
            {"load_sync", [this] { static_cast<void>(store_->load_sync(context(record_))); }},
            {"revoke_sync", [this] { static_cast<void>(store_->revoke_sync(context(record_))); }},
            {"admit", [this] { static_cast<void>(async::run_sync(store_->admit(record_))); }},
            {"load",
             [this] {
                 const auto view = context(record_);
                 static_cast<void>(async::run_sync(store_->load(view)));
             }},
            {"revoke",
             [this] {
                 const auto view = context(record_);
                 static_cast<void>(async::run_sync(store_->revoke(view)));
             }},
        };
    }

private:
    static std::string written(int n) { return "written-" + std::to_string(n); }
    static program::ProgramCoreToolGrantRecord record(const std::string& run) {
        return {"tenant", "program-v1", run, "operation-1", 1, "binding:v1", "grant-" + run};
    }
    static program::ProgramCoreToolGrantContext context(const program::ProgramCoreToolGrantRecord& record) {
        return {record.owner_scope, record.program_version_id, record.run_id, record.operation_id, record.attempt,
                record.binding_fingerprint};
    }

    std::unique_ptr<program::SQLiteProgramCoreToolGrantStore> store_;
    program::ProgramCoreToolGrantRecord                       record_;
};

class ProgramTransitionStoreOwner {
public:
    static constexpr const char* kName  = "ProgramTransitionStore";
    static constexpr const char* kOwner = "owner-a";
    static constexpr const char* kRun   = "run-1";

    explicit ProgramTransitionStoreOwner(const std::string& path)
        : store_(std::make_unique<program::SQLiteProgramTransitionStore>(path, wal_queued_options())) {
        if (store_->compare_publish_sync(kOwner, {}, 1, publication(kRun, 100)) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("the first program run was not published");
        }
        static_cast<void>(store_->load_sync(kOwner, kRun));
    }

    sqlite3* connection() const {
        return program::detail::SqliteStoreShadowAccess::database_handle(*store_);
    }
    sqlite3* reader_connection() const {
        return program::detail::SqliteStoreShadowAccess::reader_database_handle(*store_);
    }
    void destroy() { store_.reset(); }

    void write(int n) {
        if (async::run_sync(store_->compare_publish(kOwner, {}, 1, publication(written(n), 200 + n))) !=
            program::ProgramTransitionPublishResult::Published) {
            throw std::runtime_error("the program run was not published");
        }
    }
    bool read_back(int n) const { return store_->load_sync(kOwner, written(n)).has_value(); }

    std::vector<Operation> operations() {
        return {
            {"own_head_hint", [this] { static_cast<void>(store_->own_head_hint(kOwner, kRun)); }},
            {"load_run_publication_head_sync",
             [this] { static_cast<void>(store_->load_run_publication_head_sync(kOwner, kRun)); }},
            {"load_command_publication_head_sync",
             [this] { static_cast<void>(store_->load_command_publication_head_sync(kOwner, kRun)); }},
            {"load_sync", [this] { static_cast<void>(store_->load_sync(kOwner, kRun)); }},
            {"latest_sync", [this] { static_cast<void>(store_->latest_sync(kOwner, kRun)); }},
            {"load_events_sync", [this] { static_cast<void>(store_->load_events_sync(kOwner, kRun, 0)); }},
            {"load_lineage_sync", [this] { static_cast<void>(store_->load_lineage_sync(kOwner, "lin-1")); }},
            {"load_run_lineage_sync", [this] { static_cast<void>(store_->load_run_lineage_sync(kOwner, kRun)); }},
            {"load_child_relation_head_sync",
             [this] { static_cast<void>(store_->load_child_relation_head_sync(kOwner, kRun)); }},
            {"load_child_relations_sync",
             [this] { static_cast<void>(store_->load_child_relations_sync(kOwner, kRun, false)); }},
            {"insert_child_relation_sync",
             [this] {
                 static_cast<void>(store_->insert_child_relation_sync(kOwner, kRun, 1, child("child-1")));
             }},
            {"compare_publish_sync",
             [this] { static_cast<void>(store_->compare_publish_sync(kOwner, {}, 1, publication(kRun, 300))); }},
            {"compare_publish_batch_sync",
             [this] {
                 std::vector<program::ProgramPublicationCall> calls;
                 calls.push_back(program::ProgramPublicationCall{kOwner, {}, 1, publication("run-batch", 301),
                                                                 std::nullopt, std::nullopt});
                 for (auto& m : store_->compare_publish_batch_sync(std::move(calls))) {
                     if (m.error) std::rethrow_exception(m.error);
                 }
             }},
            {"load (awaitable)", [this] { static_cast<void>(async::run_sync(store_->load(kOwner, kRun))); }},
            {"compare_publish (awaitable)",
             [this] {
                 static_cast<void>(async::run_sync(store_->compare_publish(kOwner, {}, 1, publication(kRun, 302))));
             }},
        };
    }

    static program::SQLiteProgramTransitionStore::Options wal_queued_options() {
        program::SQLiteProgramTransitionStore::Options opts;
        opts.journal_mode = program::SQLiteProgramTransitionStore::JournalMode::Wal;
        opts.commit_queue = program::SQLiteProgramTransitionStore::Options::CommitQueueOptions{8, 1024 * 1024};
        return opts;
    }

    static std::string written(int n) { return "written-" + std::to_string(n); }

    static program::ProgramTransitionPublication publication(const std::string& run_id, std::int64_t ts) {
        const program::RunBudget granted{1000, 100, 100, 1, 1, 10, 1, 1, 1};
        auto                     journal = program::ProgramJournalRecord::create(
            {{}, run_id, sha('1'), sha('2'), 1, {"root", program::ContinuationState::Running, 1}, granted, {},
             std::nullopt, ts});
        program::RunInvocation inv;
        inv.owner_scope        = kOwner;
        inv.agent_id           = "agent-a";
        inv.program_version_id = sha('1');
        inv.run_id             = run_id;
        inv.budget             = granted;
        inv.input              = json{{"input", 1}};
        inv.message_sequence   = 1;
        inv.idempotency_key    = "idem-" + run_id;
        inv.correlation_id     = "trace-" + run_id;

        program::ProgramRunRecordData data;
        data.owner_scope         = kOwner;
        data.run_id              = run_id;
        data.program_version_id  = sha('1');
        data.bundle_id           = sha('2');
        data.binding_fingerprint = sha('3');
        data.invocation          = std::move(inv);
        data.continuation        = journal.continuation;
        data.remaining_budget    = granted;
        data.journal_head        = journal.id;
        data.event_sequence      = 1;
        data.created_at_ms       = ts;
        data.updated_at_ms       = ts;

        program::ProgramEvent ev;
        ev.sequence           = 1;
        ev.timestamp_ms       = ts;
        ev.run_id             = run_id;
        ev.program_version_id = sha('1');
        ev.bundle_id          = sha('2');
        ev.operation_id       = "root";
        ev.core_generation_id = sha('4');
        ev.core_run_id        = program::program_root_core_thread_id(run_id, sha('4'));
        ev.trace_id           = "trace-" + run_id;
        ev.kind               = program::ProgramEventKind::Started;
        ev.payload            = program::ProgramStartedEvent{granted};
        ev.attempt            = 1;
        return {program::ProgramRunRecord::create(std::move(data)),
                std::move(journal),
                {program::ProgramEvent::create(std::move(ev))},
                {}};
    }

    static program::ProgramChildRecord child(std::string id) {
        const program::RunBudget child_grant{100, 10, 10, 1, 1, 1, 0, 0, 0};
        return program::ProgramChildRecord{
            std::move(id), sha('7'), "link-receipt",
            program::ProgramPersistedInvocation{json{{"child", true}}, child_grant, "child-trace", kRun, 1},
            program::ProgramChildState::Publishing};
    }

    std::unique_ptr<program::SQLiteProgramTransitionStore> store_;
};
#endif

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_HARNESS)
// The Harness record store and the Program transition store it hands out share one implementation object (one
// connection, one lock). The fixture below is the smallest one that persists an adapter artifact, publishes a run and
// binds a transition store; its builders follow those of test_harness_program_store.cpp.
namespace harness_world {
using namespace neograph::mcp;
using namespace neograph::program;

constexpr const char* kRun = "run-one";

std::string digest(char value) { return "sha256:" + std::string(64, value); }

RunBudget budget() { return {1000, 100, 100, 1, 10, 100, 1, 1, 1}; }

RegistrySnapshot registry() {
    RegistrySnapshotBuilder builder;
    builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "persist-reducer", "1.0.0", digest('8')},
                           EffectMode::Brokered,
                           "attestation:test",
                           {},
                           {}},
        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

ProgramBundle bundle(const RegistrySnapshot& registry) {
    const json definition = {{"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                             {"nodes", json{{"main", json{{"type", "persist-node"}}}}}};
    ProgramBundleData data;
    data.source_kind                   = SourceKind::CppBuilder;
    data.source_hash                   = digest('1');
    data.canonical_program_hash        = digest('2');
    data.compiler_build_id             = "persist-compiler/v1";
    data.program_schema_version        = 1;
    data.registry_snapshot_fingerprint = registry.fingerprint();
    data.module_dependency_merkle_root = digest('3');
    data.input_contract                = {1, json{{"type", "object"}}};
    data.output_contract               = {1, json{{"type", "object"}}};
    data.orchestration_plan            = {1, json{{"entry", "main"}}};
    data.sealed_core_definitions = {{"main", sealed_core_definition_hash(definition), definition}};
    data.core_plan_identities    = {{"main", digest('4')}};
    data.executable_registry_identities = registry.identities();
    data.declared_budget_requirements   = {{"steps", 0, 10}};
    return ProgramBundle(std::move(data));
}

AdmissionProfile profile(const RegistrySnapshot& registry) {
    AdmissionProfileBuilder builder;
    builder.id("persist-profile")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    return std::move(builder).build();
}

PolicySnapshot policy(const AdmissionProfile& profile) {
    PolicySnapshotBuilder builder;
    builder.id("persist-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant-persist")
        .admission_profile(profile)
        .budget_ceiling({1000, 100, 100, 1, 10, 100, 1, 1, 1});
    return std::move(builder).build();
}

// A frozen contract: the store keeps contract runs of an artifact whose projection carries one.
ContractManifest frozen_contract(const std::string& owner_scope) {
    ContractManifestSpec spec;
    spec.manifest_id        = "contract-demo";
    spec.owner_scope        = owner_scope;
    spec.scope              = "program-runtime";
    spec.assumptions        = {"core-is-the-only-executor"};
    spec.requirements       = {{"compile", "Compile the declared program"},
                               {"execute", "Execute the admitted program"}};
    spec.non_goals          = {"generic-bytecode-vm"};
    spec.acceptance         = {{"compile-ok", "Compiler accepts the source", true, json{{"status", "ok"}}},
                               {"execute-ok", "Independent run returns the expected value", true,
                                json{{"value", 42}}}};
    spec.fixed_test_vectors = {{"happy-path", json{{"input", 40}}, json{{"value", 42}}}};
    spec.independent_oracles = {"oracle-smoke"};
    spec.risk_register      = {{"side-effect", "Core can publish an external effect", "Use the effect outbox", true}};
    spec.permissions        = {"program-read"};
    spec.retry_policy       = ContractRetryPolicy{2, 100, 1000};
    return ContractManifest::propose(std::move(spec))
        .review(ContractReview{"reviewer", "scope and gates checked", true})
        .freeze();
}

struct Fixture {
    RegistrySnapshot registry_value = registry();
    ProgramBundle    bundle_value   = bundle(registry_value);
    AdmissionProfile profile_value  = profile(registry_value);
    PolicySnapshot   policy_value   = policy(profile_value);
    ProgramVersion   version_value  = ProgramVersion(
        ProgramVersionData(bundle_value.id(),
                           profile_value,
                           policy_value,
                           {},
                           policy_value.owner_scope(),
                           CoreMaterializationReceipt{"persist-compiler/v1",
                                                     registry_value.fingerprint(),
                                                     bundle_value.core_plan_identities(),
                                                     {}}));
    ContractManifest             contract_value = frozen_contract(policy_value.owner_scope());
    HarnessProgramArtifactRecord artifact       = HarnessProgramArtifactRecord::create(
        "artifact-one", policy_value.owner_scope(), bundle_value, version_value,
        HarnessInvocationTemplate{json{{"request", "hello"}}, budget()},
        json{{"status", "queued"},
             {"contract_manifest", json::parse(contract_value.serialize_canonical())},
             {"contract_manifest_hash", contract_value.content_hash()}});
};

ProgramEvent event(const Fixture&      fixture,
                   std::string         run_id,
                   std::uint64_t       sequence,
                   ProgramEventKind    kind,
                   ProgramEventPayload payload,
                   std::int64_t        timestamp) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = timestamp;
    value.run_id             = std::move(run_id);
    value.program_version_id = fixture.version_value.id();
    value.bundle_id          = fixture.bundle_value.id();
    value.operation_id       = "root";
    value.core_generation_id = digest('5');
    value.core_run_id        = program_root_core_thread_id(value.run_id, digest('5'));
    value.trace_id           = "trace-one";
    value.attempt            = 1;
    value.kind               = kind;
    value.payload            = std::move(payload);
    return ProgramEvent::create(std::move(value));
}

ProgramTransitionPublication initial_publication(const Fixture& fixture, std::string run_id) {
    const auto           granted   = budget();
    const std::int64_t   timestamp = 10;
    auto                 journal   = ProgramJournalRecord::create({{},
                                                                   run_id,
                                                                   fixture.version_value.id(),
                                                                   fixture.bundle_value.id(),
                                                                   1,
                                                                   {"root", ContinuationState::Running, 1},
                                                                   granted,
                                                                   {},
                                                                   std::nullopt,
                                                                   timestamp});
    ProgramRunRecordData data;
    data.owner_scope         = fixture.policy_value.owner_scope();
    data.run_id              = run_id;
    data.program_version_id  = fixture.version_value.id();
    data.bundle_id           = fixture.bundle_value.id();
    data.binding_fingerprint = digest('6');
    auto invocation          = bind_harness_invocation(fixture.artifact.invocation_template(),
                                                       fixture.artifact.owner_scope(),
                                                       fixture.version_value.id(), run_id, "trace-one");
    invocation.budget        = granted;
    data.invocation          = std::move(invocation);
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = timestamp;
    data.updated_at_ms       = timestamp;
    return {ProgramRunRecord::create(std::move(data)),
            journal,
            {event(fixture, run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, timestamp)},
            {}};
}

ProgramExecutionLease execution_lease(const ProgramTransitionPublication& publication) {
    const auto& run     = publication.run_record;
    const auto& started = publication.events.front();
    return ProgramExecutionLease(ProgramExecutionLeaseData{
        run.owner_scope(), run.run_id(), run.continuation().attempt, run.program_version_id(), run.bundle_id(),
        "main", started.core_generation_id, started.core_run_id, digest('9'), run.updated_at_ms(),
        run.updated_at_ms() + static_cast<std::int64_t>(run.remaining_budget().wall_time_ms)});
}

RunBudget child_grant() { return {100, 10, 10, 1, 1, 1, 0, 0, 0}; }

ProgramChildRecord child_record(std::string id, ProgramChildState state = ProgramChildState::Publishing) {
    return ProgramChildRecord{
        std::move(id), digest('7'), "link-receipt",
        ProgramPersistedInvocation{json{{"child", true}}, child_grant(), "child-trace", kRun, 1}, state};
}

// One record store with its adapter artifact persisted, one Program run published, and the transition store bound to
// the artifact: the objects a Harness host holds. Destroying it releases every reference to the shared
// implementation object.
class World {
public:
    explicit World(const std::string& path)
        : store_(std::make_shared<SqliteHarnessRecordStore>(path)), publication_(initial_publication(fixture_, kRun)) {
        HarnessBoundedProgramStore bounded(store_, fixture_.artifact.artifact_id(), owner(),
                                           fixture_.artifact.invocation_template(),
                                           fixture_.artifact.projection());
        bounded.publish_admitted_sync(fixture_.bundle_value, fixture_.version_value);
        transitions_ = std::dynamic_pointer_cast<SyncProgramTransitionStore>(
            require_harness_program_adapter_store(store_)->bind_program_transitions(fixture_.artifact));
        if (!transitions_) throw std::runtime_error("the bound transition store is not synchronous");
        if (transitions_->compare_publish_sync(owner(), {}, 1, publication_) !=
            ProgramTransitionPublishResult::Published)
            throw std::runtime_error("the first run was not published");
    }

    SqliteHarnessRecordStore&   store() const { return *store_; }
    SyncProgramTransitionStore& transitions() const { return *transitions_; }
    const Fixture&              fixture() const { return fixture_; }
    std::string                 owner() const { return fixture_.artifact.owner_scope(); }
    const ProgramRunRecord&     run_record() const { return publication_.run_record; }

private:
    Fixture                                    fixture_;
    std::shared_ptr<SqliteHarnessRecordStore>  store_;
    ProgramTransitionPublication               publication_;
    std::shared_ptr<SyncProgramTransitionStore> transitions_;
};

// The record store: its own operations and the ones that bind and resolve Program runs.
class RecordStoreOwner {
public:
    static constexpr const char* kName = "HarnessRecordStore";
    explicit RecordStoreOwner(const std::string& path) : world_(std::make_unique<World>(path)) {}

    sqlite3* connection() const { return world_->store().connection_for_testing(); }
    void     destroy() { world_.reset(); }

    void write(int n) {
        const auto id = "written-" + std::to_string(n);
        world_->store().save_artifact(id, json{{"artifact_id", id}});
    }
    bool read_back(int n) const {
        return world_->store().load_artifact("written-" + std::to_string(n)).has_value();
    }

    std::vector<Operation> operations() {
        return {
            {"save_artifact",
             [this] { world_->store().save_artifact("artifact-x", json{{"artifact_id", "artifact-x"}}); }},
            {"load_artifact", [this] { static_cast<void>(world_->store().load_artifact("artifact-x")); }},
            {"save_run", [this] { world_->store().save_run("run-x", run_json()); }},
            {"load_run", [this] { static_cast<void>(world_->store().load_run("run-x")); }},
            {"append_event", [this] { world_->store().append_event(event_json()); }},
            {"list_events", [this] { static_cast<void>(world_->store().list_events("run-x")); }},
            {"cleanup_retained",
             [this] { static_cast<void>(world_->store().cleanup_retained(HarnessRetentionPolicy{})); }},
            {"bind_program_transitions",
             [this] { static_cast<void>(world_->store().bind_program_transitions(world_->fixture().artifact)); }},
            {"save_contract_run",
             [this] {
                 world_->store().save_contract_run(world_->fixture().artifact, world_->run_record(),
                                                   ContractRun(world_->fixture().contract_value));
             }},
            {"load_contract_run",
             [this] {
                 static_cast<void>(
                     world_->store().load_contract_run(world_->fixture().artifact, world_->run_record()));
             }},
            {"resolve_program_run",
             [this] { static_cast<void>(world_->store().resolve_program_run(world_->owner(), kRun)); }},
        };
    }

private:
    static json run_json() {
        return json{{"run_id", "run-x"},         {"artifact_id", "artifact-x"}, {"revision_digest", "revision"},
                    {"protocol_version", "v1"},  {"profile", "default"},        {"status", "completed"}};
    }
    static json event_json() {
        return json{{"run_id", "run-x"},         {"artifact_id", "artifact-x"}, {"revision_digest", "revision"},
                    {"protocol_version", "v1"},  {"profile", "default"},        {"event_type", "completed"},
                    {"payload", json{{"ok", true}}}};
    }

    std::unique_ptr<World> world_;
};

// The Program transition store the record store hands out, over the same implementation object.
class TransitionStoreOwner {
public:
    static constexpr const char* kName = "HarnessProgramTransitionStore";
    explicit TransitionStoreOwner(const std::string& path) : world_(std::make_unique<World>(path)) {}

    sqlite3* connection() const { return world_->store().connection_for_testing(); }
    void     destroy() { world_.reset(); }

    void write(int n) {
        if (world_->transitions().compare_publish_sync(world_->owner(), {}, 1, publication(n)) !=
            ProgramTransitionPublishResult::Published)
            throw std::runtime_error("the run was not published");
    }
    bool read_back(int n) const {
        return world_->transitions().load_sync(world_->owner(), "written-" + std::to_string(n)).has_value();
    }

    std::vector<Operation> operations() {
        return {
            {"load_sync", [this] { static_cast<void>(transitions().load_sync(owner(), kRun)); }},
            {"latest_sync", [this] { static_cast<void>(transitions().latest_sync(owner(), kRun)); }},
            {"load_run_publication_head_sync",
             [this] { static_cast<void>(transitions().load_run_publication_head_sync(owner(), kRun)); }},
            {"load_events_sync", [this] { static_cast<void>(transitions().load_events_sync(owner(), kRun, 0)); }},
            {"load_effects_sync",
             [this] { static_cast<void>(transitions().load_effects_sync(owner(), kRun, 0)); }},
            {"load_javascript_commands_sync",
             [this] { static_cast<void>(transitions().load_javascript_commands_sync(owner(), kRun, 0)); }},
            {"load_context_publications_sync",
             [this] { static_cast<void>(transitions().load_context_publications_sync(owner(), kRun, 0)); }},
            {"load_hook_outbox_entries_sync",
             [this] { static_cast<void>(transitions().load_hook_outbox_entries_sync(owner(), kRun)); }},
            {"verify_stored_history_sync", [this] { transitions().verify_stored_history_sync(owner(), kRun); }},
            {"load_migration_plan_sync",
             [this] { static_cast<void>(transitions().load_migration_plan_sync(owner(), kRun)); }},
            {"load_lineage_sync",
             [this] { static_cast<void>(transitions().load_lineage_sync(owner(), "lineage-one")); }},
            {"load_run_lineage_sync",
             [this] { static_cast<void>(transitions().load_run_lineage_sync(owner(), kRun)); }},
            {"load_lineage_head_sync",
             [this] { static_cast<void>(transitions().load_lineage_head_sync(owner(), "lineage-one", "head-one")); }},
            {"load_generation_sync",
             [this] { static_cast<void>(transitions().load_generation_sync(owner(), "lineage-one", 1)); }},
            {"load_generation_initial_publication_sync",
             [this] {
                 static_cast<void>(transitions().load_generation_initial_publication_sync(owner(), "lineage-one", 1));
             }},
            {"load_graph_migration_capsule_sync",
             [this] {
                 static_cast<void>(transitions().load_graph_migration_capsule_sync(owner(), kRun, "head-one"));
             }},
            {"load_execution_lease_sync",
             [this] { static_cast<void>(transitions().load_execution_lease_sync(owner(), kRun)); }},
            {"load_child_relation_head_sync",
             [this] { static_cast<void>(transitions().load_child_relation_head_sync(owner(), kRun)); }},
            {"load_child_relation_sync",
             [this] { static_cast<void>(transitions().load_child_relation_sync(owner(), kRun, "child-one")); }},
            {"load_child_relations_sync",
             [this] { static_cast<void>(transitions().load_child_relations_sync(owner(), kRun, false)); }},
            {"insert_child_relation_sync",
             [this] {
                 static_cast<void>(transitions().insert_child_relation_sync(owner(), kRun, 1, child_record("child-one")));
             }},
            {"update_child_relation_sync",
             [this] {
                 static_cast<void>(transitions().update_child_relation_sync(
                     owner(), kRun, 1, std::nullopt, child_record("child-one", ProgramChildState::Dispatched)));
             }},
            {"compare_publish_sync",
             [this] {
                 static_cast<void>(transitions().compare_publish_sync(owner(), {}, 1, publication_of(kRun)));
             }},
            {"compare_publish_execution_sync",
             [this] {
                 static_cast<void>(transitions().compare_publish_execution_sync(
                     owner(), {}, 1, publication_of("run-exec"), std::nullopt, std::nullopt));
             }},
            {"compare_publish_takeover_sync",
             [this] {
                 static_cast<void>(transitions().compare_publish_takeover_sync(owner(), "absent-run", digest('1'), 1));
             }},
            {"compare_publish_takeover_execution_sync",
             [this] {
                 static_cast<void>(transitions().compare_publish_takeover_execution_sync(
                     owner(), "absent-run", digest('1'), 1, execution_lease(publication_of(kRun))));
             }},
            {"compare_publish_batch_sync",
             [this] {
                 std::vector<ProgramPublicationCall> calls;
                 calls.push_back(ProgramPublicationCall{owner(), {}, 1, publication_of("run-batch"), std::nullopt,
                                                        std::nullopt});
                 for (auto& member : transitions().compare_publish_batch_sync(std::move(calls)))
                     if (member.error) std::rethrow_exception(member.error);
             }},
            {"load (awaitable)",
             [this] { static_cast<void>(async::run_sync(transitions().load(owner(), kRun))); }},
            {"compare_publish (awaitable)",
             [this] {
                 static_cast<void>(async::run_sync(transitions().compare_publish(owner(), {}, 1, publication_of(kRun))));
             }},
        };
    }

private:
    SyncProgramTransitionStore& transitions() const { return world_->transitions(); }
    std::string                 owner() const { return world_->owner(); }
    ProgramTransitionPublication publication_of(std::string run) const {
        return initial_publication(world_->fixture(), std::move(run));
    }
    ProgramTransitionPublication publication(int n) const { return publication_of("written-" + std::to_string(n)); }

    std::unique_ptr<World> world_;
};

}  // namespace harness_world
#endif

// ---- The checkpoint stores. ----

constexpr const char* kCheckpointThread = "thread";
constexpr const char* kFenceOwner       = "owner";
constexpr const char* kFenceRun         = "run";

graph::Checkpoint checkpoint_of(const std::string& thread_id, int step) {
    graph::Checkpoint checkpoint;
    checkpoint.id              = graph::Checkpoint::generate_id();
    checkpoint.thread_id       = thread_id;
    checkpoint.current_node    = "node";
    checkpoint.next_nodes      = {"__end__"};
    checkpoint.interrupt_phase = graph::CheckpointPhase::Completed;
    checkpoint.step            = step;
    checkpoint.timestamp       = static_cast<std::int64_t>(step) * 100 + 1;
    checkpoint.channel_values  = json{{"channels", json{{"value", json{{"value", step}, {"version", step + 1}}}}},
                                     {"global_version", static_cast<std::uint64_t>(step + 1)}};
    return checkpoint;
}

graph::PendingWrite pending_write(const std::string& task_id) {
    graph::PendingWrite write;
    write.task_id   = task_id;
    write.task_path = task_id;
    write.node_name = "node";
    write.writes    = json::array({json{{"channel", "log"}, {"value", json::array({1})}}});
    write.command   = nullptr;
    write.sends     = json::array();
    write.step      = 1;
    write.timestamp = 200;
    return write;
}

graph::CheckpointWriteFence write_fence() { return graph::CheckpointWriteFence{kFenceOwner, kFenceRun, 1}; }

graph::ManagedBudgetLeaseScope lease_scope() {
    graph::ManagedBudgetLeaseScope scope;
    scope.owner_scope      = kFenceOwner;
    scope.thread_id        = "budget-thread";
    scope.graph_identity   = "graph";
    scope.original_ceiling = 100;
    return scope;
}

bool holds_write(const std::vector<graph::PendingWrite>& writes, const std::string& task_id) {
    for (const auto& write : writes)
        if (write.task_id == task_id) return true;
    return false;
}

// The synchronous operations of a checkpoint store that run in a process with arguments any store accepts.
template <class Store>
std::vector<Operation> synchronous_checkpoint_operations(Store& store, const graph::Checkpoint& parent) {
    return {
        {"save", [&store] { store.save(checkpoint_of(kCheckpointThread, 1)); }},
        {"save with a fence", [&store] { store.save(checkpoint_of(kCheckpointThread, 2), write_fence()); }},
        {"load_latest", [&store] { static_cast<void>(store.load_latest(kCheckpointThread)); }},
        {"load_by_id", [&store, &parent] { static_cast<void>(store.load_by_id(parent.id)); }},
        {"list", [&store] { static_cast<void>(store.list(kCheckpointThread, 10)); }},
        {"delete_thread", [&store] { store.delete_thread("deleted"); }},
        {"delete_thread with a fence", [&store] { store.delete_thread("deleted", write_fence()); }},
        {"put_writes", [&store, &parent] { store.put_writes(kCheckpointThread, parent.id, pending_write("sync")); }},
        {"put_writes with a fence",
         [&store, &parent] {
             store.put_writes(kCheckpointThread, parent.id, pending_write("sync-fenced"), write_fence());
         }},
        {"get_writes", [&store, &parent] { static_cast<void>(store.get_writes(kCheckpointThread, parent.id)); }},
        {"clear_writes", [&store] { store.clear_writes(kCheckpointThread, "cleared"); }},
        {"clear_writes with a fence", [&store] { store.clear_writes(kCheckpointThread, "cleared", write_fence()); }},
        {"commit_step", [&store] { store.commit_step(checkpoint_of(kCheckpointThread, 3)); }},
        {"commit_step with a fence",
         [&store] { store.commit_step(checkpoint_of(kCheckpointThread, 4), {}, {}, write_fence()); }},
        {"raise_fence", [&store] { static_cast<void>(store.raise_fence(kFenceOwner, kFenceRun, 1)); }},
        {"load_fence", [&store] { static_cast<void>(store.load_fence(kFenceOwner, kFenceRun)); }},
        {"requires_managed_budget", [&store] { static_cast<void>(store.requires_managed_budget(kCheckpointThread)); }},
        {"blob_count", [&store] { static_cast<void>(store.blob_count()); }},
        {"set_raise_guard", [&store] { store.set_raise_guard({}); }},
        {"set_before_write_hook", [&store] { store.set_before_write_hook({}); }},
    };
}

// The asynchronous operations of a checkpoint store that run in a process with arguments any store accepts. Each is
// driven to its end on a context of its own.
template <class Store>
std::vector<Operation> asynchronous_checkpoint_operations(Store& store, const graph::Checkpoint& parent) {
    return {
        {"save_async", [&store] { async::run_sync(store.save_async(checkpoint_of(kCheckpointThread, 5))); }},
        {"save_async with a fence",
         [&store] { async::run_sync(store.save_async(checkpoint_of(kCheckpointThread, 6), write_fence())); }},
        {"load_latest_async",
         [&store] { static_cast<void>(async::run_sync(store.load_latest_async(kCheckpointThread))); }},
        {"load_by_id_async",
         [&store, &parent] { static_cast<void>(async::run_sync(store.load_by_id_async(parent.id))); }},
        {"list_async", [&store] { static_cast<void>(async::run_sync(store.list_async(kCheckpointThread, 10))); }},
        {"delete_thread_async", [&store] { async::run_sync(store.delete_thread_async("deleted")); }},
        {"delete_thread_async with a fence",
         [&store] { async::run_sync(store.delete_thread_async("deleted", write_fence())); }},
        {"put_writes_async",
         [&store, &parent] {
             async::run_sync(store.put_writes_async(kCheckpointThread, parent.id, pending_write("async")));
         }},
        {"put_writes_async with a fence",
         [&store, &parent] {
             async::run_sync(
                 store.put_writes_async(kCheckpointThread, parent.id, pending_write("async-fenced"), write_fence()));
         }},
        {"get_writes_async",
         [&store, &parent] {
             static_cast<void>(async::run_sync(store.get_writes_async(kCheckpointThread, parent.id)));
         }},
        {"clear_writes_async", [&store] { async::run_sync(store.clear_writes_async(kCheckpointThread, "cleared")); }},
        {"clear_writes_async with a fence",
         [&store] { async::run_sync(store.clear_writes_async(kCheckpointThread, "cleared", write_fence())); }},
        {"commit_step_async", [&store] { async::run_sync(store.commit_step_async(checkpoint_of(kCheckpointThread, 7))); }},
        {"commit_step_async with a fence",
         [&store] { async::run_sync(store.commit_step_async(checkpoint_of(kCheckpointThread, 8), {}, {}, write_fence())); }},
        {"raise_fence_async",
         [&store] { static_cast<void>(async::run_sync(store.raise_fence_async(kFenceOwner, kFenceRun, 1))); }},
        {"load_fence_async",
         [&store] { static_cast<void>(async::run_sync(store.load_fence_async(kFenceOwner, kFenceRun))); }},
        {"requires_managed_budget_async",
         [&store] { static_cast<void>(async::run_sync(store.requires_managed_budget_async(kCheckpointThread))); }},
    };
}

// The operations of a checkpoint store that only the copy in a child is asked for: the managed budget's, whose
// arguments only a store's earlier answers make (the copy refuses them before it looks at its arguments), and the
// test utility that drops the tables.
template <class Store>
std::vector<Operation> other_checkpoint_operations(Store& store) {
    const std::shared_ptr<graph::OwnedManagedBudgetLease> lease;
    const std::string                                     digest = "sha256:" + std::string(64, 'a');
    return {
        {"acquire_managed_budget_lease",
         [&store] { static_cast<void>(store.acquire_managed_budget_lease(lease_scope(), "", "")); }},
        {"acquire_managed_budget_lease with a fence",
         [&store] { static_cast<void>(store.acquire_managed_budget_lease(lease_scope(), "", "", write_fence())); }},
        {"begin_managed_budget_effect",
         [&store, lease, digest] { static_cast<void>(store.begin_managed_budget_effect(lease, "effect", 1, digest)); }},
        {"begin_managed_budget_effect with a fence",
         [&store, lease, digest] {
             static_cast<void>(store.begin_managed_budget_effect(lease, "effect", 1, digest, write_fence()));
         }},
        {"settle_managed_budget_effect",
         [&store, lease] { store.settle_managed_budget_effect(lease, graph::ManagedBudgetEffectReceipt{}, {}, {}); }},
        {"settle_managed_budget_effect with a fence",
         [&store, lease] {
             store.settle_managed_budget_effect(lease, graph::ManagedBudgetEffectReceipt{}, {}, {}, write_fence());
         }},
        {"publish_managed_budget_checkpoint",
         [&store, lease] { store.publish_managed_budget_checkpoint(lease, checkpoint_of("budget-thread", 1)); }},
        {"publish_managed_budget_checkpoint with a fence",
         [&store, lease] {
             store.publish_managed_budget_checkpoint(lease, checkpoint_of("budget-thread", 1), write_fence());
         }},
        {"release_managed_budget_lease", [&store, lease] { store.release_managed_budget_lease(lease); }},
        {"release_managed_budget_lease with a fence",
         [&store, lease] { store.release_managed_budget_lease(lease, write_fence()); }},
        {"acquire_managed_budget_lease_async",
         [&store] {
             static_cast<void>(async::run_sync(store.acquire_managed_budget_lease_async(lease_scope(), "", "")));
         }},
        {"acquire_managed_budget_lease_async with a fence",
         [&store] {
             static_cast<void>(
                 async::run_sync(store.acquire_managed_budget_lease_async(lease_scope(), "", "", write_fence())));
         }},
        {"begin_managed_budget_effect_async",
         [&store, lease, digest] {
             static_cast<void>(async::run_sync(store.begin_managed_budget_effect_async(lease, "effect", 1, digest)));
         }},
        {"begin_managed_budget_effect_async with a fence",
         [&store, lease, digest] {
             static_cast<void>(
                 async::run_sync(store.begin_managed_budget_effect_async(lease, "effect", 1, digest, write_fence())));
         }},
        {"settle_managed_budget_effect_async",
         [&store, lease] {
             async::run_sync(store.settle_managed_budget_effect_async(lease, graph::ManagedBudgetEffectReceipt{}, {}, {}));
         }},
        {"settle_managed_budget_effect_async with a fence",
         [&store, lease] {
             async::run_sync(store.settle_managed_budget_effect_async(lease, graph::ManagedBudgetEffectReceipt{}, {}, {},
                                                                      write_fence()));
         }},
        {"publish_managed_budget_checkpoint_async",
         [&store, lease] {
             async::run_sync(store.publish_managed_budget_checkpoint_async(lease, checkpoint_of("budget-thread", 1)));
         }},
        {"publish_managed_budget_checkpoint_async with a fence",
         [&store, lease] {
             async::run_sync(store.publish_managed_budget_checkpoint_async(lease, checkpoint_of("budget-thread", 1),
                                                                           write_fence()));
         }},
        {"release_managed_budget_lease_async",
         [&store, lease] { async::run_sync(store.release_managed_budget_lease_async(lease)); }},
        {"release_managed_budget_lease_async with a fence",
         [&store, lease] { async::run_sync(store.release_managed_budget_lease_async(lease, write_fence())); }},
        {"publish_managed_budget_fork_async",
         [&store] {
             async::run_sync(store.publish_managed_budget_fork_async(checkpoint_of("budget-thread", 1),
                                                                     checkpoint_of("budget-fork", 1)));
         }},
        {"publish_managed_budget_fork_async with a fence",
         [&store] {
             async::run_sync(store.publish_managed_budget_fork_async(checkpoint_of("budget-thread", 1),
                                                                     checkpoint_of("budget-fork", 1), write_fence()));
         }},
        {"drop_schema", [&store] { store.drop_schema(); }},
    };
}

// The SQLite checkpoint store, with the commit queue every store has by default. Its writes go through the queue, so
// the queue's thread runs in the parent before the child is made.
class CheckpointStoreOwner {
public:
    static constexpr const char* kName = "CheckpointStore";
    explicit CheckpointStoreOwner(const std::string& path)
        : store_(std::make_unique<graph::SqliteCheckpointStore>(path)), parent_(checkpoint_of(kCheckpointThread, 0)) {
        store_->save(parent_);
    }

    sqlite3* connection() const { return graph::test_access::SqliteCheckpointStoreTestAccess::connection(*store_); }
    void     destroy() { store_.reset(); }

    void write(int n) {
        async::run_sync(store_->put_writes_async(kCheckpointThread, parent_.id, pending_write(written(n))));
    }
    bool read_back(int n) const { return holds_write(store_->get_writes(kCheckpointThread, parent_.id), written(n)); }

    std::vector<Operation> operations() { return synchronous_checkpoint_operations(*store_, parent_); }

private:
    static std::string written(int n) { return "written-" + std::to_string(n); }

    std::unique_ptr<graph::SqliteCheckpointStore> store_;
    graph::Checkpoint                             parent_;
};

template <class Owner>
class StoreInForkedChild : public ::testing::Test {
protected:
    std::string path() const { return dir_.file("store.sqlite"); }

private:
    graph::test_support::UniqueTempDir dir_{"ng-fork-store-"};
};

struct OwnerNames {
    template <class Owner>
    static std::string GetName(int) {
        return Owner::kName;
    }
};

using Owners = ::testing::Types<EvidenceLedgerOwner, ContextStoreOwner, HookJournalOwner, ReceiptStoreOwner,
                                ToolEffectBrokerOwner, CheckpointStoreOwner
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE)
                                ,
                                CoreToolGrantStoreOwner, ProgramStoreOwner, ProgramTransitionStoreOwner
#endif
#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_HARNESS)
                                ,
                                harness_world::RecordStoreOwner, harness_world::TransitionStoreOwner
#endif
                                >;
TYPED_TEST_SUITE(StoreInForkedChild, Owners, OwnerNames);

// ---- A call under way when the child is made. The tool forks while the broker has written its marker and waits for
// the tool: the child returns into the broker it inherited, which then reaches its release or its settle. ----

// A tool that makes a child while it executes. In the child it completes, or it throws what the controller reports as
// a call that was not started; in the parent it completes once the child has ended.
class ForkingTool final : public Tool {
public:
    enum class InChild { Completes, IsRejected };

    ForkingTool(test::ForkPoint& point, InChild in_child) : point_(point), in_child_(in_child) {}

    ChatTool    get_definition() const override { return {"write", "", json::object()}; }
    std::string get_name() const override { return "write"; }
    std::string execute(const json&) override { throw std::logic_error("the broker runs this tool asynchronously"); }
    asio::awaitable<std::string> execute_async(const json&) override {
        ++runs;
        if (point_.fork() && in_child_ == InChild::IsRejected)
            throw HostAdmissionError(HostAdmissionFailure::CapacityExceeded, "the child's call is not admitted");
        co_return "written";
    }
    std::atomic<int> runs{0};

private:
    test::ForkPoint& point_;
    InChild          in_child_;
};

struct ForkedCall {
    ForkChildEnd                       child;
    std::optional<ToolExecutionResult> result;  // the parent's call
    std::string                        error;   // what the parent's call threw
    std::optional<ToolExecutionResult> replay;  // the same call again in the parent
    int                                runs = 0;
};

// One call through a broker whose tool forks. The child ends at the first place where the call's outcome in it is
// known: status 0 when the broker threw StoreOpenedInAnotherProcess, 1 when it returned a result, 2 when it threw
// something else.
ForkedCall call_with_a_fork_in_the_tool(const std::string& path, ForkingTool::InChild in_child) {
    constexpr int kRefused = 0;
    constexpr int kReturned = 1;
    constexpr int kThrewOther = 2;

    test::ForkPoint point;
    ForkingTool     tool(point, in_child);
    SQLiteToolEffectBroker broker(path, std::vector<SQLiteToolExecutableBinding>{{&tool, "write-executable:v1"}});
    const auto controller = write_tool_controller();
    const auto call = [&] {
        ToolEffectIdentity identity;
        identity.owner_scope  = "tenant";
        identity.run_id       = "run-1";
        identity.thread_id    = "thread";
        identity.task_id      = "s1:act";
        identity.operation_id = "operation";
        identity.grant_id     = "grant";
        identity.tool_call_id = "call-1";
        ToolExecutionContext context;
        context.controller = controller;
        return async::run_sync(broker.execute(std::move(identity), tool, json::object(), std::move(context)));
    };

    ForkedCall out;
    int        status = kThrewOther;
    try {
        out.result = call();
        status     = kReturned;
    } catch (const StoreOpenedInAnotherProcess&) {
        status = kRefused;
    } catch (const std::exception& error) {
        out.error = error.what();
    } catch (...) {
    }
    // The child has nothing more to do: it leaves here, before anything of the test framework runs in it.
    if (point.in_child()) point.end_child(status);

    out.child = point.child_end();
    if (out.result) out.replay = call();
    out.runs = tool.runs.load();
    return out;
}

void expect_the_parents_call_completed(const ForkedCall& call) {
    ASSERT_TRUE(call.result.has_value()) << call.error;
    EXPECT_EQ(call.result->status, ToolTerminalStatus::Succeeded) << call.result->error;
    EXPECT_EQ(call.result->output, "written");
    // The parent settled its own call: a replay answers from the receipt and does not run the tool again.
    ASSERT_TRUE(call.replay.has_value());
    EXPECT_EQ(call.replay->status, ToolTerminalStatus::Succeeded) << call.replay->error;
    EXPECT_EQ(call.runs, 1);
}

}  // namespace

TYPED_TEST(StoreInForkedChild, DestroyingTheCopyLeavesTheParentsConnectionOpen) {
    TypeParam owner(this->path());
    owner.write(1);
    watch_closing(owner.connection());
    const auto end = run_in_forked_child([&owner] {
        closes_seen.store(0, std::memory_order_relaxed);
        owner.destroy();
        return closes_seen.load(std::memory_order_relaxed) == 0 ? 0 : 1;
    });
    EXPECT_TRUE(end.ok()) << end << " (status 1: the child's copy closed the connection)";
    EXPECT_TRUE(owner.read_back(1));
    owner.write(2);
    EXPECT_TRUE(owner.read_back(2));
}

TYPED_TEST(StoreInForkedChild, EveryOperationOnTheCopyIsRefused) {
    TypeParam  owner(this->path());
    const auto operations = owner.operations();
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name;
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
}

TYPED_TEST(StoreInForkedChild, AnOperationIsRefusedWhileAParentThreadIsInsideTheStore) {
    TypeParam  owner(this->path());
    const auto operations = owner.operations();
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name;
    ForkChildEnd end;
    {
        WriteLock lock(this->path());
        BusyGate  gate;
        ASSERT_EQ(sqlite3_busy_handler(owner.connection(), &wait_while_busy, &gate), SQLITE_OK);
        std::thread inside([&owner] {
            try {
                owner.write(1);
            } catch (...) {
            }
        });
        gate.inside.wait();
        end = run_in_forked_child([&operations] { return refuse_every_operation(operations); });
        gate.release.count_down();
        inside.join();
    }
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    ASSERT_EQ(sqlite3_busy_timeout(owner.connection(), 5000), SQLITE_OK);
    owner.write(2);
    EXPECT_TRUE(owner.read_back(2));
}

TYPED_TEST(StoreInForkedChild, EveryOperationWorksInTheParentBeforeAndAfterAFork) {
    TypeParam  owner(this->path());
    const auto operations = owner.operations();
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name << " before";
    const auto end = run_in_forked_child([] { return 0; });
    ASSERT_TRUE(end.ok()) << end;
    for (const auto& operation : operations) EXPECT_NO_THROW(operation.call()) << operation.name << " after";
    owner.write(1);
    EXPECT_TRUE(owner.read_back(1));
}

TEST(ProcessGeneration, StaysTheSameInTheParentAcrossAFork) {
    const auto before = detail::register_process_generation();
    const auto end    = run_in_forked_child([] { return 0; });
    ASSERT_TRUE(end.ok()) << end;
    EXPECT_EQ(detail::process_generation(), before);
}

TEST(ProcessGeneration, ChangesInAForkedChild) {
    const auto parent = detail::register_process_generation();
    const auto end    = run_in_forked_child([parent] { return detail::process_generation() != parent ? 0 : 1; });
    EXPECT_TRUE(end.ok()) << end << " (status 1: the child has the parent's generation)";
}

TEST(ProcessGeneration, ChangesAgainInAChildOfTheChild) {
    const auto parent = detail::register_process_generation();
    const auto end    = run_in_forked_child([parent] {
        const auto child      = detail::process_generation();
        const auto grandchild = run_in_forked_child([parent, child] {
            const auto own = detail::process_generation();
            return own != parent && own != child ? 0 : 1;
        });
        if (!grandchild.ok()) return 2;
        return child != parent ? 0 : 3;
    });
    EXPECT_TRUE(end.ok()) << end << " (status 2: the grandchild has an earlier generation; 3: the child has)";
}

TEST(StoreOpenedInAnotherProcess, IsAConfigurationVerdict) {
    static_assert(std::is_base_of_v<graph::ConfigurationFailure, StoreOpenedInAnotherProcess>);
    const auto verdict = detail::classify_node_failure(
        std::make_exception_ptr(StoreOpenedInAnotherProcess("SQLiteContextStore")), nullptr);
    EXPECT_EQ(verdict.failure_class, graph::NodeFailureClass::ConfigError);
    EXPECT_FALSE(verdict.retryable);
    EXPECT_FALSE(verdict.routable);
}

TEST(ToolEffectBrokerInForkedChild, TheCopyThatWouldSettleTheCallIsRefused) {
    graph::test_support::UniqueTempDir dir{"ng-fork-broker-"};
    const auto call = call_with_a_fork_in_the_tool(dir.file("effects.sqlite"), ForkingTool::InChild::Completes);
    EXPECT_TRUE(call.child.ok()) << call.child
                                 << " (status 1: the child's broker settled the call; 2: it failed in another way)";
    expect_the_parents_call_completed(call);
}

TEST(ToolEffectBrokerInForkedChild, TheCopyThatWouldReleaseTheCallIsRefused) {
    graph::test_support::UniqueTempDir dir{"ng-fork-broker-"};
    const auto call = call_with_a_fork_in_the_tool(dir.file("effects.sqlite"), ForkingTool::InChild::IsRejected);
    EXPECT_TRUE(call.child.ok()) << call.child
                                 << " (status 1: the child's broker released the call; 2: it failed in another way)";
    expect_the_parents_call_completed(call);
}

// ---- The SQLite checkpoint store's asynchronous operations and its commit queue. The parent runs each operation
// first, so the checkpoint pool's threads and the queue's thread exist in the parent, and not in the child. ----

namespace {

class SqliteCheckpointStoreInForkedChild : public ::testing::Test {
protected:
    SqliteCheckpointStoreInForkedChild()
        : store_(std::make_unique<graph::SqliteCheckpointStore>(dir_.file("checkpoints.sqlite"))),
          parent_(checkpoint_of(kCheckpointThread, 0)) {
        store_->save(parent_);
    }

    std::size_t queue_threads() { return graph::test_access::SqliteCheckpointStoreTestAccess::commit_queue_threads(*store_); }

    graph::test_support::UniqueTempDir            dir_{"ng-fork-checkpoints-"};
    std::unique_ptr<graph::SqliteCheckpointStore> store_;
    graph::Checkpoint                             parent_;
};

}  // namespace

TEST_F(SqliteCheckpointStoreInForkedChild, EveryAsynchronousOperationOnTheCopyIsRefusedWithoutWaiting) {
    const auto operations = asynchronous_checkpoint_operations(*store_, parent_);
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name << " before";
    ASSERT_EQ(queue_threads(), 1u) << "the queue's thread did not start before the fork";
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    for (const auto& operation : operations) EXPECT_NO_THROW(operation.call()) << operation.name << " after";
}

TEST_F(SqliteCheckpointStoreInForkedChild, EveryOtherOperationOnTheCopyIsRefused) {
    for (const auto& operation : asynchronous_checkpoint_operations(*store_, parent_))
        ASSERT_NO_THROW(operation.call()) << operation.name << " before";
    const auto operations = other_checkpoint_operations(*store_);
    const auto end        = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
}

TEST_F(SqliteCheckpointStoreInForkedChild, AQueuedWriteOnTheCopyIsRefusedWithoutWaiting) {
    async::run_sync(store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("before")));
    ASSERT_EQ(queue_threads(), 1u) << "the queue's thread did not start before the fork";
    const std::vector<Operation> operations{
        {"put_writes_async",
         [this] { async::run_sync(store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("child"))); }},
        {"put_writes_async with a fence",
         [this] {
             async::run_sync(store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("child-fenced"),
                                                      write_fence()));
         }},
        {"commit_step_async",
         [this] { async::run_sync(store_->commit_step_async(checkpoint_of(kCheckpointThread, 1))); }},
        {"commit_step_async with a fence",
         [this] {
             async::run_sync(store_->commit_step_async(checkpoint_of(kCheckpointThread, 2), {}, {}, write_fence()));
         }},
    };
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    // Nothing of the child's writes was stored, and the parent's queue goes on.
    async::run_sync(store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("after")));
    const auto writes = store_->get_writes(kCheckpointThread, parent_.id);
    ASSERT_EQ(writes.size(), 2u);
    EXPECT_EQ(writes[0].task_id, "before");
    EXPECT_EQ(writes[1].task_id, "after");
    EXPECT_EQ(store_->list(kCheckpointThread, 10).size(), 1u) << "a step commit of the child was stored";
}

#if defined(__linux__)
// The check that tells the copy in a child from the store itself asks the system for nothing: a queued write, from
// its call to its answer on the caller's thread, makes no getpid call.
TEST_F(SqliteCheckpointStoreInForkedChild, AQueuedWriteMakesNoProcessIdCall) {
    std::uint64_t calls = 0;
    async::run_sync([this, &calls]() -> asio::awaitable<void> {
        const auto before = process_id_calls_on_this_thread;
        co_await store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("first"));
        co_await store_->put_writes_async(kCheckpointThread, parent_.id, pending_write("second"), write_fence());
        co_await store_->commit_step_async(checkpoint_of(kCheckpointThread, 1));
        co_await store_->commit_step_async(checkpoint_of(kCheckpointThread, 2), {}, {}, write_fence());
        calls = process_id_calls_on_this_thread - before;
    }());
    EXPECT_EQ(queue_threads(), 1u) << "the writes did not go through the queue";
    EXPECT_EQ(calls, 0u);
    EXPECT_EQ(store_->get_writes(kCheckpointThread, parent_.id).size(), 2u);
}
#endif

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_SQLITE)
TEST(ProgramTransitionStoreInForkedChild, DestroyingWalPoolAndQueueInChildLeavesParentWriterAndReaderOpen) {
    graph::test_support::UniqueTempDir dir{"ng-fork-program-store-"};
    ProgramTransitionStoreOwner        owner(dir.file("program.sqlite"));
    owner.write(1);
    ASSERT_TRUE(owner.read_back(1));
    ASSERT_NE(owner.reader_connection(), nullptr);
    watch_closing(owner.connection());
    watch_closing(owner.reader_connection());

    const auto ops = owner.operations();
    for (const auto& op : ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";

    const auto end = run_in_forked_child([&owner, &ops] {
        closes_seen.store(0, std::memory_order_relaxed);
        const int refused = refuse_every_operation(ops, true);
        if (refused != 0) return refused;
        owner.destroy();
        return closes_seen.load(std::memory_order_relaxed) == 0 ? 0 : 99;
    });
    EXPECT_TRUE(end.ok()) << describe(ops, end);
    EXPECT_TRUE(owner.read_back(1));
    owner.write(2);
    EXPECT_TRUE(owner.read_back(2));
}

TEST(ProgramStoreInForkedChild, MoveAssignAndValidationPathsRefuseChildWithoutClosingParent) {
    graph::test_support::UniqueTempDir dir{"ng-fork-program-store-ops-"};
    const std::string                  parent_path = dir.file("parent.sqlite");
    const std::string                  child_path  = dir.file("child.sqlite");

    std::optional<program::SQLiteProgramStore> store;
    store.emplace(parent_path);
    const auto f0 = fork_program_world::make_catalog_fixture(ProgramStoreOwner::kOwner, 0);
    const auto f1 = fork_program_world::make_catalog_fixture(ProgramStoreOwner::kOwner, 1);
    store->publish_admitted_sync(f0.bundle, f0.version);
    watch_closing(store->connection_for_testing());

    // Early-return / argument-validation paths must throw StoreOpenedInAnotherProcess before short-circuiting.
    const std::vector<Operation> validation_ops{
        {"publish_admitted_sync(mismatch)",
         [&store, &f0, &f1] { store->publish_admitted_sync(f1.bundle, f0.version); }},
        {"get_bundle_sync(empty owner)",
         [&store, &f0] { static_cast<void>(store->get_bundle_sync("", f0.bundle.id())); }},
        {"get_version_sync(empty owner)",
         [&store, &f0] { static_cast<void>(store->get_version_sync("", f0.version.id())); }},
        {"get_active_binding_sync(empty owner)",
         [&store] { static_cast<void>(store->get_active_binding_sync("")); }},
        {"compare_activate_sync(empty owner)",
         [&store, &f0] {
             static_cast<void>(store->compare_activate_sync("", 0, f0.version.id(), f0.policy.fingerprint()));
         }},
        {"list_versions_sync(empty owner)",
         [&store] { static_cast<void>(store->list_versions_sync("")); }},
        {"collect_garbage_sync(empty owner)",
         [&store] { static_cast<void>(store->collect_garbage_sync("", {})); }},
    };
    const auto val_end =
        run_in_forked_child([&validation_ops] { return refuse_every_operation(validation_ops, true); });
    EXPECT_TRUE(val_end.ok()) << describe(validation_ops, val_end);

    // Move-assigning a fresh store over an inherited store must not close the parent's sqlite3*.
    const auto move_end = run_in_forked_child([&store, &child_path, &f1] {
        closes_seen.store(0, std::memory_order_relaxed);
        program::SQLiteProgramStore replacement(child_path);
        *store = std::move(replacement);
        if (closes_seen.load(std::memory_order_relaxed) != 0) return 1;
        store->publish_admitted_sync(f1.bundle, f1.version);
        return store->get_version_sync(f1.version.id()).has_value() ? 0 : 2;
    });
    EXPECT_TRUE(move_end.ok()) << move_end;

    // Same-address std::optional reconstruction works in child without harming parent.
    const auto reinit_end = run_in_forked_child([&store, &child_path, &f1] {
        closes_seen.store(0, std::memory_order_relaxed);
        store.reset();
        if (closes_seen.load(std::memory_order_relaxed) != 0) return 1;
        store.emplace(child_path);
        return store->get_version_sync(f1.version.id()).has_value() ? 0 : 2;
    });
    EXPECT_TRUE(reinit_end.ok()) << reinit_end;

    EXPECT_TRUE(store->get_version_sync(f0.version.id()).has_value());
    EXPECT_FALSE(store->get_version_sync(f1.version.id()).has_value());
    store->publish_admitted_sync(f1.bundle, f1.version);
    EXPECT_TRUE(store->get_version_sync(f1.version.id()).has_value());
}

namespace {

std::string provider_dispatch_id(const program::ProgramCoreProviderCallContext& ctx,
                                 const graph::ProviderCallIdentity&             id) {
    return program::SQLiteProgramProviderCallJournal::logical_call_id(ctx, id);
}

class ForkingProvider final : public Provider {
public:
    enum class ChildAction { ReturnCompletion, ThrowRuntimeError, ThrowNullOutcomeError, ThrowPartialOutcomeError };

    ForkingProvider(test::ForkPoint& point, ChildAction action) : point_(point), action_(action) {}

    std::string      get_name() const override { return "fork-provider"; }
    std::string_view family() const noexcept override { return "openai.chat"; }

    PreparedProviderRequest prepare(ProviderRequest req) override {
        return prepare_local(
            client_, std::move(req),
            [this](const PreparedProviderRequest&, const neograph::test::LocalProvider::EventCallback&)
                -> asio::awaitable<sp::runtime::Result> {
                ++calls;
                if (point_.fork()) {
                    switch (action_) {
                    case ChildAction::ReturnCompletion: co_return neograph::test::success("child-completion");
                    case ChildAction::ThrowRuntimeError: throw std::runtime_error("child transport failed");
                    case ChildAction::ThrowNullOutcomeError:
                        throw ProviderOutcomeError("child observer lost outcome", sp::runtime::Result{}, {});
                    case ChildAction::ThrowPartialOutcomeError:
                        throw ProviderOutcomeError("child observer failed after outcome",
                                                   neograph::test::success("child-partial"), {});
                    }
                }
                co_return neograph::test::success("parent-completion");
            });
    }

    std::atomic<int> calls{0};

private:
    test::ForkPoint&                     point_;
    ChildAction                          action_;
    std::shared_ptr<sp::runtime::Client> client_ = neograph::test::client();
};

}  // namespace

TEST(ProviderCallJournalInForkedChild, DestructionOrdersAndOperationsRefuseChildWithoutClosingParent) {
    graph::test_support::UniqueTempDir dir{"ng-fork-provider-journal-"};
    const std::string                  path = dir.file("journal.sqlite");

    auto journal = std::make_unique<program::SQLiteProgramProviderCallJournal>(path);
    watch_closing(journal->connection_for_testing());

    const program::ProgramCoreProviderCallContext ctx{"owner-a", "version-1", "run-1", "root", 1};
    const graph::ProviderCallIdentity             id_ok{"owner-a", "run-1", "thread-1", "t1", "node-a", 0};
    const graph::ProviderCallIdentity             id_uncertain{"owner-a", "run-1", "thread-1", "t1", "node-b", 0};
    const std::string                             binding_id = sha('a');

    auto failing_provider = std::make_shared<neograph::test::LocalProvider>(
        [](auto, const auto&, const auto&) -> asio::awaitable<sp::runtime::Result> {
            throw std::runtime_error("parent transport down");
        },
        "fork-provider");
    auto broker = std::make_shared<program::ProgramCoreProviderCallBinding>(journal->bind(ctx, binding_id));
    ASSERT_THROW(static_cast<void>(async::run_sync(
                     broker->broker->invoke(id_uncertain, failing_provider, neograph::test::request("model", "hi")))),
                 program::ProgramProviderDispatchUncertainError);

    const std::string uncertain_dispatch = provider_dispatch_id(ctx, id_uncertain);
    const std::string evidence           = sha('e');
    const auto        reconciled_outcome = neograph::test::success("reconciled");
    journal->reconcile_success("owner-a", uncertain_dispatch, evidence, reconciled_outcome);

    const std::vector<Operation> valid_ops{
        {"bind", [&journal, &ctx, &binding_id] { static_cast<void>(journal->bind(ctx, binding_id)); }},
        {"bind_priced",
         [&journal, &ctx, &binding_id] { static_cast<void>(journal->bind_priced(ctx, binding_id)); }},
        {"inspect",
         [&journal, &uncertain_dispatch] {
             static_cast<void>(journal->inspect("owner-a", uncertain_dispatch));
         }},
        {"restarts",
         [&journal, &uncertain_dispatch] {
             static_cast<void>(journal->restarts("owner-a", uncertain_dispatch));
         }},
        {"policy_changes",
         [&journal, &uncertain_dispatch] {
             static_cast<void>(journal->policy_changes("owner-a", uncertain_dispatch));
         }},
        {"reconcile_success",
         [&journal, &uncertain_dispatch, &evidence, &reconciled_outcome] {
             journal->reconcile_success("owner-a", uncertain_dispatch, evidence, reconciled_outcome);
         }},
        {"broker->invoke",
         [&broker, &id_uncertain, &failing_provider] {
             static_cast<void>(async::run_sync(
                 broker->broker->invoke(id_uncertain, failing_provider, neograph::test::request("model", "hi"))));
         }},
    };
    for (const auto& op : valid_ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";

    const auto ops_end = run_in_forked_child([&valid_ops] { return refuse_every_operation(valid_ops, true); });
    EXPECT_TRUE(ops_end.ok()) << describe(valid_ops, ops_end);

    // Invalid arguments must also refuse with StoreOpenedInAnotherProcess before argument validation.
    const std::vector<Operation> invalid_ops{
        {"bind_priced(invalid context)",
         [&journal] {
             program::ProgramCoreProviderCallContext empty;
             static_cast<void>(journal->bind_priced(empty, "not-sha"));
         }},
        {"reconcile_success(invalid args)",
         [&journal] { journal->reconcile_success("", "", "bad", sp::runtime::Result{}); }},
        {"broker->invoke(null provider)",
         [&broker, &id_ok] {
             static_cast<void>(async::run_sync(
                 broker->broker->invoke(id_ok, nullptr, neograph::test::request("model", "hi"))));
         }},
    };
    const auto inv_end = run_in_forked_child([&invalid_ops] { return refuse_every_operation(invalid_ops, true); });
    EXPECT_TRUE(inv_end.ok()) << describe(invalid_ops, inv_end);

    // Order 1: destroy broker first, then journal.
    const auto dtor_broker_first = run_in_forked_child([&broker, &journal] {
        closes_seen.store(0, std::memory_order_relaxed);
        broker.reset();
        journal.reset();
        return closes_seen.load(std::memory_order_relaxed) == 0 ? 0 : 1;
    });
    EXPECT_TRUE(dtor_broker_first.ok()) << dtor_broker_first;

    // Order 2: destroy journal first, then broker.
    const auto dtor_journal_first = run_in_forked_child([&broker, &journal] {
        closes_seen.store(0, std::memory_order_relaxed);
        journal.reset();
        broker.reset();
        return closes_seen.load(std::memory_order_relaxed) == 0 ? 0 : 1;
    });
    EXPECT_TRUE(dtor_journal_first.ok()) << dtor_journal_first;

    // Contended journal mutex across fork: child must refuse without deadlocking or closing parent's db.
    {
        WriteLock lock(path);
        BusyGate  gate;
        ASSERT_EQ(sqlite3_busy_handler(journal->connection_for_testing(), &wait_while_busy, &gate), SQLITE_OK);
        const graph::ProviderCallIdentity id_busy{"owner-a", "run-1", "thread-1", "t1", "node-busy", 0};
        auto                              ok_provider = std::make_shared<neograph::test::LocalProvider>(
            [](auto, const auto&, const auto&) -> asio::awaitable<sp::runtime::Result> {
                co_return neograph::test::success("ok");
            },
            "fork-provider");
        std::thread inside([&broker, &id_busy, &ok_provider] {
            try {
                static_cast<void>(async::run_sync(
                    broker->broker->invoke(id_busy, ok_provider, neograph::test::request("model", "hi"))));
            } catch (...) {
            }
        });
        gate.inside.wait();
        const auto contended_end =
            run_in_forked_child([&valid_ops] { return refuse_every_operation(valid_ops, true); });
        gate.release.count_down();
        inside.join();
        EXPECT_TRUE(contended_end.ok()) << describe(valid_ops, contended_end);
        ASSERT_EQ(sqlite3_busy_timeout(journal->connection_for_testing(), 5000), SQLITE_OK);
    }

    EXPECT_TRUE(journal->inspect("owner-a", uncertain_dispatch).has_value());
}

TEST(ProviderCallJournalInForkedChild, MidDispatchForkRefusesSettlementAcrossAllProviderOutcomes) {
    graph::test_support::UniqueTempDir dir{"ng-fork-provider-mid-"};
    for (const auto action : {ForkingProvider::ChildAction::ReturnCompletion,
                              ForkingProvider::ChildAction::ThrowRuntimeError,
                              ForkingProvider::ChildAction::ThrowNullOutcomeError,
                              ForkingProvider::ChildAction::ThrowPartialOutcomeError}) {
        const std::string                        tag     = std::to_string(static_cast<int>(action));
        const std::string                        run_id  = "run-" + tag;
        const std::string                        db_path = dir.file("journal-" + tag + ".sqlite");
        program::SQLiteProgramProviderCallJournal journal(db_path);
        watch_closing(journal.connection_for_testing());

        test::ForkPoint                        point;
        auto                                   provider = std::make_shared<ForkingProvider>(point, action);
        const program::ProgramCoreProviderCallContext ctx{"owner-a", "version-1", run_id, "root", 1};
        const graph::ProviderCallIdentity      id{"owner-a", run_id, "thread-1", "t1", "node-a", 0};
        auto                                   bound = journal.bind(ctx, sha('a'));

        int                 child_status = 2;
        sp::runtime::Result parent_outcome;
        std::string         parent_error;
        try {
            parent_outcome = async::run_sync(
                bound.broker->invoke(id, provider, neograph::test::request("model", "hello")));
            child_status = 1;
        } catch (const StoreOpenedInAnotherProcess&) {
            child_status = 0;
        } catch (const std::exception& error) {
            child_status = 3;
            parent_error = error.what();
        } catch (...) {
            child_status = 4;
        }
        if (point.in_child()) point.end_child(child_status);

        std::string diag;
        if (parent_outcome) {
            if (const auto* f = std::get_if<sp::Failure>(parent_outcome.get()))
                diag = " failure_kind=" + std::to_string(static_cast<int>(f->error.kind)) + " reason=" +
                       f->error.reason;
            else
                diag = " completion";
        }
        ASSERT_TRUE(point.child_end().ok())
            << "action=" << tag << " child_status=" << child_status << " calls=" << provider->calls.load()
            << " err=" << parent_error << diag << ": " << point.child_end();
        ASSERT_TRUE(parent_outcome != nullptr) << "action=" << tag << ": " << parent_error;
        EXPECT_EQ(neograph::test::text(parent_outcome), "parent-completion");

        const auto record = journal.inspect("owner-a", provider_dispatch_id(ctx, id));
        ASSERT_TRUE(record.has_value());
        EXPECT_EQ(record->state, program::SQLiteProgramProviderCallJournal::State::Succeeded);

        // Parent replay returns the stored outcome without invoking provider again.
        const auto replayed = async::run_sync(
            bound.broker->invoke(id, provider, neograph::test::request("model", "hello")));
        EXPECT_EQ(neograph::test::text(replayed), "parent-completion");
        EXPECT_EQ(provider->calls.load(), 1);
    }
}
#endif

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_POSTGRES)
// ---- The PostgreSQL checkpoint store. Its tests run only with the test database's URL. ----

namespace {

class PostgresCheckpointStoreInForkedChild : public ::testing::Test {
protected:
    void SetUp() override {
        const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!url || !*url) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
        // One connection, so the parent's next operation uses the very session the child's copy holds.
        store_ = std::make_unique<graph::PostgresCheckpointStore>(url, 1);
        store_->drop_schema();
        parent_ = checkpoint_of(kCheckpointThread, 0);
        store_->save(parent_);
    }
    void TearDown() override {
        if (store_) store_->drop_schema();
    }

    std::unique_ptr<graph::PostgresCheckpointStore> store_;
    graph::Checkpoint                               parent_;
};

}  // namespace

TEST_F(PostgresCheckpointStoreInForkedChild, DestroyingTheCopyLeavesTheParentsSessionOpen) {
    const auto reconnects = store_->reconnect_count();
    const auto end        = run_in_forked_child([this] {
        store_.reset();
        return 0;
    });
    ASSERT_TRUE(end.ok()) << end;
    // The parent's session answers: no connection of the pool was replaced after the child had gone.
    EXPECT_TRUE(store_->load_by_id(parent_.id).has_value());
    EXPECT_EQ(store_->reconnect_count(), reconnects) << "the child's copy ended the parent's session";
    store_->save(checkpoint_of(kCheckpointThread, 1));
    EXPECT_EQ(store_->list(kCheckpointThread, 10).size(), 2u);
    EXPECT_EQ(store_->reconnect_count(), reconnects);
}

TEST_F(PostgresCheckpointStoreInForkedChild, EverySynchronousOperationOnTheCopyIsRefused) {
    const auto operations = synchronous_checkpoint_operations(*store_, parent_);
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name << " before";
    const auto reconnects = store_->reconnect_count();
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    for (const auto& operation : operations) EXPECT_NO_THROW(operation.call()) << operation.name << " after";
    EXPECT_EQ(store_->reconnect_count(), reconnects);
}

TEST_F(PostgresCheckpointStoreInForkedChild, EveryAsynchronousOperationOnTheCopyIsRefusedWithoutWaiting) {
    const auto operations = asynchronous_checkpoint_operations(*store_, parent_);
    for (const auto& operation : operations) ASSERT_NO_THROW(operation.call()) << operation.name << " before";
    const auto reconnects = store_->reconnect_count();
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    for (const auto& operation : operations) EXPECT_NO_THROW(operation.call()) << operation.name << " after";
    EXPECT_EQ(store_->reconnect_count(), reconnects);
}

TEST_F(PostgresCheckpointStoreInForkedChild, EveryOtherOperationOnTheCopyIsRefused) {
    const auto operations = other_checkpoint_operations(*store_);
    const auto end = run_in_forked_child([&operations] { return refuse_every_operation(operations, true); });
    EXPECT_TRUE(end.ok()) << describe(operations, end);
    EXPECT_TRUE(store_->load_by_id(parent_.id).has_value());
}

TEST_F(PostgresCheckpointStoreInForkedChild, ReconstructingAtSameAddressInChildWorks) {
    const char* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    ASSERT_NE(url, nullptr);
    std::optional<graph::PostgresCheckpointStore> holder;
    holder.emplace(url, 1);
    ASSERT_TRUE(holder->load_by_id(parent_.id).has_value());
    const auto end = run_in_forked_child([&holder, url, id = parent_.id] {
        holder.reset();
        holder.emplace(url, 1);
        return holder->load_by_id(id).has_value() ? 0 : 1;
    });
    EXPECT_TRUE(end.ok()) << end;
    EXPECT_TRUE(holder->load_by_id(parent_.id).has_value());
}
#endif

#if defined(NEOGRAPH_STORE_FORK_TESTS_HAVE_PROGRAM_POSTGRES)
namespace {

inline void assert_and_exec_pg(const char* url, const std::string& sql) {
    std::unique_ptr<PGconn, decltype(&PQfinish)> conn(PQconnectdb(url), PQfinish);
    if (!conn || PQstatus(conn.get()) != CONNECTION_OK)
        throw std::runtime_error("PostgreSQL connection failed: " +
                                 std::string(conn ? PQerrorMessage(conn.get()) : ""));
    std::unique_ptr<PGresult, decltype(&PQclear)> db(PQexec(conn.get(), "SELECT current_database()"), PQclear);
    if (!db || PQresultStatus(db.get()) != PGRES_TUPLES_OK || PQntuples(db.get()) != 1 ||
        std::string(PQgetvalue(db.get(), 0, 0)) != "neograph_test")
        throw std::runtime_error("PostgreSQL Program fork tests require the disposable neograph_test database");
    std::unique_ptr<PGresult, decltype(&PQclear)> set_gen(
        PQexec(conn.get(), "SELECT pg_catalog.set_config('neograph.writer_generation', '1', false)"), PQclear);
    if (!set_gen || (PQresultStatus(set_gen.get()) != PGRES_TUPLES_OK &&
                     PQresultStatus(set_gen.get()) != PGRES_COMMAND_OK))
        throw std::runtime_error("PostgreSQL writer_generation setup failed");
    std::unique_ptr<PGresult, decltype(&PQclear)> res(PQexec(conn.get(), sql.c_str()), PQclear);
    const auto st = res ? PQresultStatus(res.get()) : PGRES_FATAL_ERROR;
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK)
        throw std::runtime_error("PostgreSQL reset SQL failed: " + std::string(PQerrorMessage(conn.get())));
}

inline void reset_pg_program_store_tables(const char* url) {
    assert_and_exec_pg(url, R"SQL(
DROP TABLE IF EXISTS neograph_program_activations;
DROP TABLE IF EXISTS neograph_program_versions;
DROP TABLE IF EXISTS neograph_program_bundles;
)SQL");
}

inline void reset_pg_transition_store_tables(const char* url) {
    {
        std::unique_ptr<PGconn, decltype(&PQfinish)> conn(PQconnectdb(url), PQfinish);
        if (!conn || PQstatus(conn.get()) != CONNECTION_OK)
            throw std::runtime_error("PostgreSQL connection failed: " +
                                     std::string(conn ? PQerrorMessage(conn.get()) : ""));
        std::unique_ptr<PGresult, decltype(&PQclear)> db(PQexec(conn.get(), "SELECT current_database()"), PQclear);
        if (!db || PQresultStatus(db.get()) != PGRES_TUPLES_OK || PQntuples(db.get()) != 1 ||
            std::string(PQgetvalue(db.get(), 0, 0)) != "neograph_test")
            throw std::runtime_error("PostgreSQL Program fork tests require the disposable neograph_test database");
        program::detail::postgres_v3::drop_v3_tables(conn.get());
    }
    assert_and_exec_pg(url, R"SQL(
DROP TABLE IF EXISTS neograph_program_transition_cas_guard_v1;
DROP TABLE IF EXISTS neograph_program_child_relations_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_migration_v1;
DROP TABLE IF EXISTS neograph_program_child_relation_heads_v1;
DROP TABLE IF EXISTS neograph_program_execution_leases_v1;
DROP TABLE IF EXISTS neograph_program_graph_migration_capsules_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_runs_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_history_v1;
DROP TABLE IF EXISTS neograph_program_run_generation_publications_v1;
DROP TABLE IF EXISTS neograph_program_run_generations_v1;
DROP TABLE IF EXISTS neograph_program_run_lineage_heads_v1;
DROP TABLE IF EXISTS neograph_program_transition_synthesis_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_hook_outbox_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_context_log_v1;
DROP TABLE IF EXISTS neograph_program_transition_javascript_command_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_effect_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_event_log_v2;
DROP TABLE IF EXISTS neograph_program_transition_run_heads_v2;
DROP FUNCTION IF EXISTS neograph_program_v2_v3_stream_guard() CASCADE;
DROP FUNCTION IF EXISTS neograph_program_v2_write_guard() CASCADE;
)SQL");
}

class PostgreSQLProgramStoreInForkedChild : public ::testing::Test {
protected:
    static constexpr const char* kOwner = "owner-a";

    void SetUp() override {
        const char* env = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!env || !*env) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
        url_ = env;
        reset_pg_program_store_tables(url_.c_str());
        store_ = std::make_unique<program::PostgreSQLProgramStore>(url_);
        store_->publish_admitted_sync(initial_.bundle, initial_.version);
        ASSERT_EQ(store_->compare_activate_sync(kOwner, 0, initial_.version.id(),
                                                initial_.policy.fingerprint()),
                  program::ProgramActivationResult::Activated);
    }
    void TearDown() override {
        store_.reset();
        if (!url_.empty()) reset_pg_program_store_tables(url_.c_str());
    }

    std::string                                        url_;
    fork_program_world::ProgramCatalogFixture          initial_ = fork_program_world::make_catalog_fixture(kOwner, 0);
    std::unique_ptr<program::PostgreSQLProgramStore>   store_;
};

class PostgreSQLProgramTransitionStoreInForkedChild : public ::testing::Test {
protected:
    static constexpr const char* kOwner = "owner-a";
    static constexpr const char* kRun   = "run-1";

    void SetUp() override {
        const char* env = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
        if (!env || !*env) GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set";
        url_ = env;
        reset_pg_transition_store_tables(url_.c_str());
        store_ = std::make_unique<program::PostgreSQLProgramTransitionStore>(url_);
        ASSERT_EQ(store_->compare_publish_sync(kOwner, {}, 1, fork_program_world::make_publication(kOwner, kRun, 100)),
                  program::ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(store_->load_sync(kOwner, kRun).has_value());
    }
    void TearDown() override {
        store_.reset();
        if (!url_.empty()) reset_pg_transition_store_tables(url_.c_str());
    }

    std::string                                                 url_;
    std::unique_ptr<program::PostgreSQLProgramTransitionStore>  store_;
};

}  // namespace

TEST_F(PostgreSQLProgramStoreInForkedChild, DestroyingOrMovingCopyLeavesParentConnectionUsable) {
    const auto f1 = fork_program_world::make_catalog_fixture(kOwner, 1);

    const auto dtor_end = run_in_forked_child([this] {
        store_.reset();
        return 0;
    });
    ASSERT_TRUE(dtor_end.ok()) << dtor_end;
    EXPECT_TRUE(store_->get_version_sync(kOwner, initial_.version.id()).has_value());

    const auto move_end = run_in_forked_child([this, &f1] {
        program::PostgreSQLProgramStore replacement(url_);
        *store_ = std::move(replacement);
        if (!store_->get_version_sync(kOwner, initial_.version.id()).has_value()) return 1;
        store_->publish_admitted_sync(f1.bundle, f1.version);
        return store_->get_version_sync(kOwner, f1.version.id()).has_value() ? 0 : 2;
    });
    ASSERT_TRUE(move_end.ok()) << move_end;

    // Parent reads child's durable row and writes via its own surviving connection.
    EXPECT_TRUE(store_->get_version_sync(kOwner, f1.version.id()).has_value());
    const auto f2 = fork_program_world::make_catalog_fixture(kOwner, 2);
    store_->publish_admitted_sync(f2.bundle, f2.version);
    EXPECT_TRUE(store_->get_version_sync(kOwner, f2.version.id()).has_value());
}

TEST_F(PostgreSQLProgramStoreInForkedChild, EverySynchronousAwaitableAndValidationOpIsRefusedInChild) {
    const std::string& bid   = initial_.bundle.id();
    const std::string& vid   = initial_.version.id();
    const std::string  phash = initial_.policy.fingerprint();

    EXPECT_FALSE(store_->completes_at_once());

    const std::vector<Operation> sync_ops{
        {"publish_admitted_sync", [this] { store_->publish_admitted_sync(initial_.bundle, initial_.version); }},
        {"get_bundle_sync(id)", [this, bid] { static_cast<void>(store_->get_bundle_sync(bid)); }},
        {"get_version_sync(id)", [this, vid] { static_cast<void>(store_->get_version_sync(vid)); }},
        {"get_bundle_sync(owner,id)",
         [this, bid] { static_cast<void>(store_->get_bundle_sync(kOwner, bid)); }},
        {"get_version_sync(owner,id)",
         [this, vid] { static_cast<void>(store_->get_version_sync(kOwner, vid)); }},
        {"get_activation_sync", [this] { static_cast<void>(store_->get_activation_sync(kOwner)); }},
        {"get_active_binding_sync", [this] { static_cast<void>(store_->get_active_binding_sync(kOwner)); }},
        {"compare_activate_sync",
         [this, vid, phash] { static_cast<void>(store_->compare_activate_sync(kOwner, 1, vid, phash)); }},
        {"list_versions_sync", [this] { static_cast<void>(store_->list_versions_sync(kOwner)); }},
        {"collect_garbage_sync", [this, vid] { static_cast<void>(store_->collect_garbage_sync(kOwner, {vid})); }},
    };
    const std::vector<Operation> async_ops{
        {"publish_admitted", [this] { async::run_sync(store_->publish_admitted(initial_.bundle, initial_.version)); }},
        {"get_bundle(id)", [this, bid] { static_cast<void>(async::run_sync(store_->get_bundle(bid))); }},
        {"get_version(id)", [this, vid] { static_cast<void>(async::run_sync(store_->get_version(vid))); }},
        {"get_bundle(owner,id)",
         [this, bid] { static_cast<void>(async::run_sync(store_->get_bundle(kOwner, bid))); }},
        {"get_version(owner,id)",
         [this, vid] { static_cast<void>(async::run_sync(store_->get_version(kOwner, vid))); }},
        {"get_activation", [this] { static_cast<void>(async::run_sync(store_->get_activation(kOwner))); }},
        {"get_active_binding", [this] { static_cast<void>(async::run_sync(store_->get_active_binding(kOwner))); }},
        {"compare_activate",
         [this, vid, phash] {
             static_cast<void>(async::run_sync(store_->compare_activate(kOwner, 1, vid, phash)));
         }},
        {"list_versions", [this] { static_cast<void>(async::run_sync(store_->list_versions(kOwner))); }},
        {"collect_garbage",
         [this, vid] { static_cast<void>(async::run_sync(store_->collect_garbage(kOwner, {vid}))); }},
    };
    const auto f1 = fork_program_world::make_catalog_fixture(kOwner, 1);
    const std::vector<Operation> validation_ops{
        {"publish_admitted_sync(mismatch)",
         [this, &f1] { store_->publish_admitted_sync(f1.bundle, initial_.version); }},
        {"get_bundle_sync(empty owner)", [this, bid] { static_cast<void>(store_->get_bundle_sync("", bid)); }},
        {"get_version_sync(empty owner)", [this, vid] { static_cast<void>(store_->get_version_sync("", vid)); }},
        {"get_active_binding_sync(empty owner)", [this] { static_cast<void>(store_->get_active_binding_sync("")); }},
        {"compare_activate_sync(empty owner)",
         [this, vid, phash] { static_cast<void>(store_->compare_activate_sync("", 0, vid, phash)); }},
        {"list_versions_sync(empty owner)", [this] { static_cast<void>(store_->list_versions_sync("")); }},
        {"collect_garbage_sync(empty owner)", [this] { static_cast<void>(store_->collect_garbage_sync("", {})); }},
    };

    for (const auto& op : sync_ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";
    for (const auto& op : async_ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";

    const auto sync_end = run_in_forked_child([&] {
        if (!store_->completes_at_once()) return 90;
        return refuse_every_operation(sync_ops, true);
    });
    EXPECT_TRUE(sync_end.ok()) << describe(sync_ops, sync_end);

    const auto async_end = run_in_forked_child([&] { return refuse_every_operation(async_ops, true); });
    EXPECT_TRUE(async_end.ok()) << describe(async_ops, async_end);

    const auto val_end = run_in_forked_child([&] { return refuse_every_operation(validation_ops, true); });
    EXPECT_TRUE(val_end.ok()) << describe(validation_ops, val_end);

    for (const auto& op : sync_ops) EXPECT_NO_THROW(op.call()) << op.name << " after fork";
    for (const auto& op : async_ops) EXPECT_NO_THROW(op.call()) << op.name << " after fork";
}

TEST_F(PostgreSQLProgramStoreInForkedChild, ReconstructingAtSameAddressInChildWorks) {
    std::optional<program::PostgreSQLProgramStore> holder;
    holder.emplace(url_);
    ASSERT_TRUE(holder->get_version_sync(kOwner, initial_.version.id()).has_value());
    const auto f1  = fork_program_world::make_catalog_fixture(kOwner, 1);
    const auto end = run_in_forked_child([&holder, url = url_, id0 = initial_.version.id(), &f1] {
        holder.reset();
        holder.emplace(url);
        if (!holder->get_version_sync(kOwner, id0).has_value()) return 1;
        holder->publish_admitted_sync(f1.bundle, f1.version);
        return holder->get_version_sync(kOwner, f1.version.id()).has_value() ? 0 : 2;
    });
    EXPECT_TRUE(end.ok()) << end;
    EXPECT_TRUE(store_->get_version_sync(kOwner, f1.version.id()).has_value());
    EXPECT_TRUE(holder->get_version_sync(kOwner, initial_.version.id()).has_value());
}

TEST_F(PostgreSQLProgramTransitionStoreInForkedChild, DestroyingOrMovingCopyLeavesParentBackendPidsIntact) {
    const auto pids_before = store_->connection_backend_pids();
    ASSERT_FALSE(pids_before.empty());

    const auto dtor_end = run_in_forked_child([this] {
        store_.reset();
        return 0;
    });
    ASSERT_TRUE(dtor_end.ok()) << dtor_end;
    EXPECT_EQ(store_->connection_backend_pids(), pids_before);
    EXPECT_TRUE(store_->load_sync(kOwner, kRun).has_value());

    const auto move_end = run_in_forked_child([this] {
        program::PostgreSQLProgramTransitionStore replacement(url_);
        *store_ = std::move(replacement);
        if (replacement.own_head_hint(kOwner, kRun).has_value() || !replacement.process_coordination_key().empty())
            return 3;
        if (!store_->load_sync(kOwner, kRun).has_value()) return 1;
        return store_->compare_publish_sync(kOwner, {}, 1,
                                            fork_program_world::make_publication(kOwner, "run-child-moved", 200)) ==
                       program::ProgramTransitionPublishResult::Published
                   ? 0
                   : 2;
    });
    ASSERT_TRUE(move_end.ok()) << move_end;

    EXPECT_EQ(store_->connection_backend_pids(), pids_before);
    EXPECT_TRUE(store_->load_sync(kOwner, "run-child-moved").has_value());
    EXPECT_EQ(store_->compare_publish_sync(kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-parent", 201)),
              program::ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store_->connection_backend_pids(), pids_before);
}

TEST_F(PostgreSQLProgramTransitionStoreInForkedChild, EverySynchronousAwaitableAndAccessOpIsRefusedAndNoexceptIsSafe) {
    const auto pids_before        = store_->connection_backend_pids();
    const auto coord_key_before   = store_->process_coordination_key();
    const auto pub_krun           = fork_program_world::make_publication(kOwner, kRun, 100);
    const auto lease_krun         = fork_program_world::make_lease(pub_krun);

    EXPECT_FALSE(store_->completes_at_once());

    const std::vector<Operation> sync_ops{
        {"own_head_hint", [this] { static_cast<void>(store_->own_head_hint(kOwner, kRun)); }},
        {"load_run_publication_head_sync",
         [this] { static_cast<void>(store_->load_run_publication_head_sync(kOwner, kRun)); }},
        {"load_command_publication_head_sync",
         [this] { static_cast<void>(store_->load_command_publication_head_sync(kOwner, kRun)); }},
        {"load_sync", [this] { static_cast<void>(store_->load_sync(kOwner, kRun)); }},
        {"latest_sync", [this] { static_cast<void>(store_->latest_sync(kOwner, kRun)); }},
        {"load_events_sync", [this] { static_cast<void>(store_->load_events_sync(kOwner, kRun, 0)); }},
        {"load_effects_sync", [this] { static_cast<void>(store_->load_effects_sync(kOwner, kRun, 0)); }},
        {"load_javascript_commands_sync",
         [this] { static_cast<void>(store_->load_javascript_commands_sync(kOwner, kRun, 0)); }},
        {"load_context_publications_sync",
         [this] { static_cast<void>(store_->load_context_publications_sync(kOwner, kRun, 0)); }},
        {"load_child_syntheses_sync", [this] { static_cast<void>(store_->load_child_syntheses_sync(kOwner, kRun)); }},
        {"load_hook_outbox_entries_sync",
         [this] { static_cast<void>(store_->load_hook_outbox_entries_sync(kOwner, kRun)); }},
        {"verify_stored_history_sync", [this] { store_->verify_stored_history_sync(kOwner, kRun); }},
        {"load_migration_plan_sync", [this] { static_cast<void>(store_->load_migration_plan_sync(kOwner, kRun)); }},
        {"load_lineage_sync", [this] { static_cast<void>(store_->load_lineage_sync(kOwner, "lin-1")); }},
        {"load_run_lineage_sync", [this] { static_cast<void>(store_->load_run_lineage_sync(kOwner, kRun)); }},
        {"load_lineage_head_sync",
         [this] { static_cast<void>(store_->load_lineage_head_sync(kOwner, "lin-1", "head-1")); }},
        {"load_generation_sync", [this] { static_cast<void>(store_->load_generation_sync(kOwner, "lin-1", 1)); }},
        {"load_generation_initial_publication_sync",
         [this] { static_cast<void>(store_->load_generation_initial_publication_sync(kOwner, "lin-1", 1)); }},
        {"load_graph_migration_capsule_sync",
         [this] { static_cast<void>(store_->load_graph_migration_capsule_sync(kOwner, kRun, "head-1")); }},
        {"load_execution_lease_sync", [this] { static_cast<void>(store_->load_execution_lease_sync(kOwner, kRun)); }},
        {"load_child_relation_head_sync",
         [this] { static_cast<void>(store_->load_child_relation_head_sync(kOwner, kRun)); }},
        {"load_child_relation_sync",
         [this] { static_cast<void>(store_->load_child_relation_sync(kOwner, kRun, "child-1")); }},
        {"load_child_relations_sync",
         [this] { static_cast<void>(store_->load_child_relations_sync(kOwner, kRun, false)); }},
        {"insert_child_relation_sync",
         [this] {
             static_cast<void>(store_->insert_child_relation_sync(
                 kOwner, kRun, 1, fork_program_world::make_child("child-1", kRun)));
         }},
        {"update_child_relation_sync",
         [this] {
             static_cast<void>(store_->update_child_relation_sync(
                 kOwner, kRun, 1, std::nullopt,
                 fork_program_world::make_child("child-1", kRun, program::ProgramChildState::Dispatched)));
         }},
        {"compare_publish_sync",
         [this, &pub_krun] { static_cast<void>(store_->compare_publish_sync(kOwner, {}, 1, pub_krun)); }},
        {"compare_publish_execution_sync",
         [this] {
             static_cast<void>(store_->compare_publish_execution_sync(
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-exec", 102),
                 std::nullopt, std::nullopt));
         }},
        {"compare_publish_takeover_sync",
         [this] { static_cast<void>(store_->compare_publish_takeover_sync(kOwner, "absent-run", sha('1'), 1)); }},
        {"compare_publish_takeover_execution_sync",
         [this, &lease_krun] {
             static_cast<void>(
                 store_->compare_publish_takeover_execution_sync(kOwner, "absent-run", sha('1'), 1, lease_krun));
         }},
        {"collect_garbage_sync", [this] { static_cast<void>(store_->collect_garbage_sync(kOwner, {})); }},
        {"reencode_finished_legacy_sync",
         [this] { static_cast<void>(store_->reencode_finished_legacy_sync(kOwner, {})); }},
        {"compare_publish_batch_sync(1)",
         [this] {
             std::vector<program::ProgramPublicationCall> calls;
             calls.push_back(program::ProgramPublicationCall{
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-batch-1", 103),
                 std::nullopt, std::nullopt});
             static_cast<void>(store_->compare_publish_batch_sync(std::move(calls)));
         }},
        {"compare_publish_batch_sync(2)",
         [this] {
             std::vector<program::ProgramPublicationCall> calls;
             calls.push_back(program::ProgramPublicationCall{
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-batch-a", 104),
                 std::nullopt, std::nullopt});
             calls.push_back(program::ProgramPublicationCall{
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-batch-b", 105),
                 std::nullopt, std::nullopt});
             static_cast<void>(store_->compare_publish_batch_sync(std::move(calls)));
         }},
        {"connection_backend_pids", [this] { static_cast<void>(store_->connection_backend_pids()); }},
        {"set_publication_test_hooks", [this] { store_->set_publication_test_hooks({}); }},
    };

    const std::vector<Operation> async_ops{
        {"load_run_publication_head",
         [this] { static_cast<void>(async::run_sync(store_->load_run_publication_head(kOwner, kRun))); }},
        {"load_command_publication_head",
         [this] { static_cast<void>(async::run_sync(store_->load_command_publication_head(kOwner, kRun))); }},
        {"load", [this] { static_cast<void>(async::run_sync(store_->load(kOwner, kRun))); }},
        {"latest", [this] { static_cast<void>(async::run_sync(store_->latest(kOwner, kRun))); }},
        {"load_events", [this] { static_cast<void>(async::run_sync(store_->load_events(kOwner, kRun, 0))); }},
        {"load_effects", [this] { static_cast<void>(async::run_sync(store_->load_effects(kOwner, kRun, 0))); }},
        {"load_javascript_commands",
         [this] { static_cast<void>(async::run_sync(store_->load_javascript_commands(kOwner, kRun, 0))); }},
        {"load_context_publications",
         [this] { static_cast<void>(async::run_sync(store_->load_context_publications(kOwner, kRun, 0))); }},
        {"load_child_syntheses",
         [this] { static_cast<void>(async::run_sync(store_->load_child_syntheses(kOwner, kRun))); }},
        {"load_hook_outbox_entries",
         [this] { static_cast<void>(async::run_sync(store_->load_hook_outbox_entries(kOwner, kRun))); }},
        {"verify_stored_history", [this] { async::run_sync(store_->verify_stored_history(kOwner, kRun)); }},
        {"load_migration_plan",
         [this] { static_cast<void>(async::run_sync(store_->load_migration_plan(kOwner, kRun))); }},
        {"load_lineage", [this] { static_cast<void>(async::run_sync(store_->load_lineage(kOwner, "lin-1"))); }},
        {"load_run_lineage", [this] { static_cast<void>(async::run_sync(store_->load_run_lineage(kOwner, kRun))); }},
        {"load_lineage_head",
         [this] { static_cast<void>(async::run_sync(store_->load_lineage_head(kOwner, "lin-1", "head-1"))); }},
        {"load_generation",
         [this] { static_cast<void>(async::run_sync(store_->load_generation(kOwner, "lin-1", 1))); }},
        {"load_generation_initial_publication",
         [this] {
             static_cast<void>(async::run_sync(store_->load_generation_initial_publication(kOwner, "lin-1", 1)));
         }},
        {"load_graph_migration_capsule",
         [this] {
             static_cast<void>(async::run_sync(store_->load_graph_migration_capsule(kOwner, kRun, "head-1")));
         }},
        {"load_execution_lease",
         [this] { static_cast<void>(async::run_sync(store_->load_execution_lease(kOwner, kRun))); }},
        {"load_child_relation_head",
         [this] { static_cast<void>(async::run_sync(store_->load_child_relation_head(kOwner, kRun))); }},
        {"load_child_relation",
         [this] { static_cast<void>(async::run_sync(store_->load_child_relation(kOwner, kRun, "child-1"))); }},
        {"load_child_relations",
         [this] { static_cast<void>(async::run_sync(store_->load_child_relations(kOwner, kRun, false))); }},
        {"insert_child_relation",
         [this] {
             static_cast<void>(async::run_sync(store_->insert_child_relation(
                 kOwner, kRun, 1, fork_program_world::make_child("child-1", kRun))));
         }},
        {"update_child_relation",
         [this] {
             static_cast<void>(async::run_sync(store_->update_child_relation(
                 kOwner, kRun, 1, std::nullopt,
                 fork_program_world::make_child("child-1", kRun, program::ProgramChildState::Dispatched))));
         }},
        {"compare_publish",
         [this, &pub_krun] {
             static_cast<void>(async::run_sync(store_->compare_publish(kOwner, {}, 1, pub_krun)));
         }},
        {"compare_publish_execution",
         [this] {
             static_cast<void>(async::run_sync(store_->compare_publish_execution(
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-exec-a", 106),
                 std::nullopt, std::nullopt)));
         }},
        {"compare_publish_takeover",
         [this] {
             static_cast<void>(async::run_sync(store_->compare_publish_takeover(kOwner, "absent-run", sha('1'), 1)));
         }},
        {"compare_publish_takeover_execution",
         [this, &lease_krun] {
             static_cast<void>(async::run_sync(
                 store_->compare_publish_takeover_execution(kOwner, "absent-run", sha('1'), 1, lease_krun)));
         }},
    };

    const std::vector<Operation> early_return_ops{
        {"load_context_publications_sync(empty)",
         [this] { static_cast<void>(store_->load_context_publications_sync("", "", 0)); }},
        {"load_hook_outbox_entries_sync(empty)",
         [this] { static_cast<void>(store_->load_hook_outbox_entries_sync("", "")); }},
        {"verify_stored_history_sync(empty)", [this] { store_->verify_stored_history_sync("", ""); }},
        {"load_lineage_sync(empty)", [this] { static_cast<void>(store_->load_lineage_sync("", "")); }},
        {"load_run_lineage_sync(empty)", [this] { static_cast<void>(store_->load_run_lineage_sync("", "")); }},
        {"load_lineage_head_sync(empty)", [this] { static_cast<void>(store_->load_lineage_head_sync("", "", "")); }},
        {"load_generation_sync(empty)", [this] { static_cast<void>(store_->load_generation_sync("", "", 0)); }},
        {"load_generation_initial_publication_sync(empty)",
         [this] { static_cast<void>(store_->load_generation_initial_publication_sync("", "", 0)); }},
        {"load_graph_migration_capsule_sync(empty)",
         [this] { static_cast<void>(store_->load_graph_migration_capsule_sync("", "", "")); }},
        {"load_execution_lease_sync(empty)", [this] { static_cast<void>(store_->load_execution_lease_sync("", "")); }},
        {"load_child_relation_head_sync(empty)",
         [this] { static_cast<void>(store_->load_child_relation_head_sync("", "")); }},
        {"load_child_relation_sync(empty)", [this] { static_cast<void>(store_->load_child_relation_sync("", "", "")); }},
        {"load_child_relations_sync(empty)",
         [this] { static_cast<void>(store_->load_child_relations_sync("", "", false)); }},
        {"insert_child_relation_sync(empty)",
         [this] {
             static_cast<void>(store_->insert_child_relation_sync(
                 "", "", 1, fork_program_world::make_child("child-1", kRun)));
         }},
        {"update_child_relation_sync(empty)",
         [this] {
             static_cast<void>(store_->update_child_relation_sync(
                 "", "", 1, std::nullopt, fork_program_world::make_child("child-1", kRun)));
         }},
        {"compare_publish_batch_sync(empty)",
         [this] { static_cast<void>(store_->compare_publish_batch_sync({})); }},
        {"compare_publish_batch_sync(duplicate)",
         [this] {
             std::vector<program::ProgramPublicationCall> calls;
             calls.push_back(program::ProgramPublicationCall{
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, kRun, 107), std::nullopt, std::nullopt});
             calls.push_back(program::ProgramPublicationCall{
                 kOwner, {}, 1, fork_program_world::make_publication(kOwner, kRun, 108), std::nullopt, std::nullopt});
             static_cast<void>(store_->compare_publish_batch_sync(std::move(calls)));
         }},
    };

    for (const auto& op : sync_ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";
    for (const auto& op : async_ops) ASSERT_NO_THROW(op.call()) << op.name << " before fork";

    const auto sync_end = run_in_forked_child([&] {
        if (!store_->completes_at_once()) return 90;
        if (program::detail::PostgresStoreTestAccess::supports_runtime_batching(*store_)) return 91;
        if (store_->process_coordination_key() != coord_key_before) return 92;
        store_->forget_own_head(kOwner, kRun);
        if (store_->late_lock_count() != 0 || store_->statements_sent() != 0 ||
            store_->pipeline_syncs_sent() != 0)
            return 93;
        return refuse_every_operation(sync_ops, true);
    });
    EXPECT_TRUE(sync_end.ok()) << describe(sync_ops, sync_end);

    const auto async_end = run_in_forked_child([&] { return refuse_every_operation(async_ops, true); });
    EXPECT_TRUE(async_end.ok()) << describe(async_ops, async_end);

    const auto early_end = run_in_forked_child([&] { return refuse_every_operation(early_return_ops, true); });
    EXPECT_TRUE(early_end.ok()) << describe(early_return_ops, early_end);

    EXPECT_EQ(store_->connection_backend_pids(), pids_before);
    EXPECT_GT(store_->statements_sent(), 0u);
    for (const auto& op : sync_ops) EXPECT_NO_THROW(op.call()) << op.name << " after fork";
    for (const auto& op : async_ops) EXPECT_NO_THROW(op.call()) << op.name << " after fork";
}

TEST_F(PostgreSQLProgramTransitionStoreInForkedChild, InheritedStoreInUseAcrossForkRefusesAndDestroysWithoutBlocking) {
    const auto pids_before = store_->connection_backend_pids();
    std::latch inside{1};
    std::latch release{1};

    auto hooks          = std::make_shared<program::detail::PublicationTestHooks>();
    hooks->before_write = [&] {
        inside.count_down();
        release.wait();
    };
    store_->set_publication_test_hooks(hooks);

    std::thread writer([this] {
        try {
            static_cast<void>(store_->compare_publish_sync(
                kOwner, {}, 1, fork_program_world::make_publication(kOwner, "run-contended", 200)));
        } catch (...) {
        }
    });
    inside.wait();

    // Slot 0 is currently in_use by `writer`: child's destructor MUST skip Impl::~Impl()'s pool_cv.wait,
    // noexcept getters MUST NOT lock pool_mutex, and reads/writes MUST immediately throw.
    const auto end = run_in_forked_child([this] {
        store_->forget_own_head(kOwner, kRun);
        if (store_->statements_sent() != 0 || store_->pipeline_syncs_sent() != 0 || store_->late_lock_count() != 0)
            return 1;
        if (program::detail::PostgresStoreTestAccess::connection_handle(*store_) != nullptr ||
            program::detail::PostgresStoreTestAccess::open_pool_connections(*store_) != 0 ||
            program::detail::PostgresStoreTestAccess::recorded_session_pid(*store_) != 0)
            return 6;
        try {
            static_cast<void>(store_->compare_publish_batch_sync({}));
            return 7;
        } catch (const StoreOpenedInAnotherProcess&) {
        } catch (...) {
            return 8;
        }
        try {
            static_cast<void>(store_->load_sync(kOwner, kRun));
            return 2;
        } catch (const StoreOpenedInAnotherProcess&) {
        } catch (...) {
            return 3;
        }
        try {
            static_cast<void>(async::run_sync(store_->load(kOwner, kRun)));
            return 4;
        } catch (const StoreOpenedInAnotherProcess&) {
        } catch (...) {
            return 5;
        }
        store_.reset();
        return 0;
    });

    release.count_down();
    writer.join();
    store_->set_publication_test_hooks({});

    EXPECT_TRUE(end.ok()) << end;
    EXPECT_EQ(store_->connection_backend_pids(), pids_before);
    EXPECT_TRUE(store_->load_sync(kOwner, "run-contended").has_value());
}

TEST_F(PostgreSQLProgramTransitionStoreInForkedChild, ReconstructingAtSameAddressInChildWorks) {
    std::optional<program::PostgreSQLProgramTransitionStore> holder;
    holder.emplace(url_);
    ASSERT_TRUE(holder->load_sync(kOwner, kRun).has_value());
    const auto end = run_in_forked_child([&holder, url = url_] {
        holder.reset();
        holder.emplace(url);
        if (!holder->load_sync(kOwner, kRun).has_value()) return 1;
        return holder->compare_publish_sync(kOwner, {}, 1,
                                            fork_program_world::make_publication(kOwner, "run-reinit", 205)) ==
                       program::ProgramTransitionPublishResult::Published
                   ? 0
                   : 2;
    });
    EXPECT_TRUE(end.ok()) << end;
    EXPECT_TRUE(store_->load_sync(kOwner, "run-reinit").has_value());
    EXPECT_TRUE(holder->load_sync(kOwner, kRun).has_value());
}
#endif

#endif

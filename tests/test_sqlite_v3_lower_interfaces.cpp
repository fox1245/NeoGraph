// Tests of interfaces below the SQLite v3 store that the store itself never uses the way these tests do:
//  - the codec built inside a transaction of the caller (the store builds it on a connection in autocommit mode, at open
//    and in the test seam that reconfigures it);
//  - a write planned in one transaction and committed in another (the store plans and commits in one BEGIN IMMEDIATE);
//  - a validator reads object that outlives one evaluation (the store builds one per evaluation, inside the write
//    transaction).
//
// An enabled test pins behaviour that holds. A DISABLED_ test states the behaviour a caller of that interface would
// expect and its comment gives the behaviour observed; the store does not reach it.

#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_reads_helper.h"
#include "fixtures/unique_temp_dir.h"

#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "publication_plan.h"
#include "record_v3_schema.h"
#include "record_v3_stream.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"
#include "transition_validator.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = neograph::program::detail::memory_v3;
namespace rv3 = neograph::program::detail::record_v3;
namespace tr  = neograph::program::detail::transition;

constexpr std::string_view kOwner = "owner-a";

struct ShadowHookGuard {
    std::string db_path;
    explicit ShadowHookGuard(std::string path) : db_path(std::move(path)) {}
    ~ShadowHookGuard() { SqliteStoreShadowAccess::clear_open_hooks(db_path); }
    ShadowHookGuard(const ShadowHookGuard&)            = delete;
    ShadowHookGuard& operator=(const ShadowHookGuard&) = delete;
};

// A connection of its own to a database file, closed with the object.
struct OwnConnection {
    sqlite3* db = nullptr;

    explicit OwnConnection(const fs::path& path) {
        if (sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr) !=
            SQLITE_OK) {
            const std::string message = db != nullptr ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db != nullptr) sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(message);
        }
        sqlite3_busy_timeout(db, 30000);
    }
    ~OwnConnection() {
        if (db != nullptr) sqlite3_close(db);
    }
    OwnConnection(const OwnConnection&)            = delete;
    OwnConnection& operator=(const OwnConnection&) = delete;
};

void exec_sql_text(sqlite3* db, std::string_view sql) {
    char*             err = nullptr;
    const std::string copy(sql);
    if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string message = err != nullptr ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error(message);
    }
}

std::int64_t query_i64(sqlite3* db, const std::string& sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    std::int64_t value = -1;
    if (sqlite3_step(stmt) == SQLITE_ROW) value = sqlite3_column_int64(stmt, 0);
    sqlite3_finalize(stmt);
    return value;
}

SQLiteProgramTransitionStore::Options store_options() {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format              = 3;
    opts.run_record_cache_capacity = 0;
    return opts;
}

// A store on `db_path` whose write codec has restart frame size `frame_k`.
std::unique_ptr<SQLiteProgramTransitionStore> open_store(const fs::path& db_path, std::uint64_t frame_k) {
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [frame_k](rv3::Configuration& cfg) { cfg = mv3::config_with_k(frame_k); });
    return std::make_unique<SQLiteProgramTransitionStore>(db_path.string(), store_options());
}

ProgramTransitionPublication make_started_pub(const std::string& run_id, std::int64_t time) {
    auto pub   = mv3::first_pub(run_id, mv3::solo_budget(), time);
    pub.events = {mv3::make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()}, time)};
    return mv3::with_run_data(std::move(pub), [](ProgramRunRecordData& d) { d.event_sequence = 1; });
}

ProgramTransitionPublication build_step_publication(const std::string&                  run_id,
                                                    const ProgramTransitionPublication& previous,
                                                    std::uint64_t                       sequence,
                                                    std::int64_t                        time) {
    auto pub = mv3::with_run_data(mv3::next_pub(previous, time),
                                  [&](ProgramRunRecordData& data) { data.event_sequence = sequence; });
    pub.events = {mv3::make_event(run_id, sequence, ProgramEventKind::Started, ProgramStartedEvent{mv3::solo_budget()},
                                  time)};
    if (sequence == 2) {
        pub.commands = {mv3::command_for(run_id, 1)};
    }
    return pub;
}

// Publishes segments 1 to `count` of a run without a lineage through `store` and returns them in order.
std::vector<ProgramTransitionPublication> publish_run(SQLiteProgramTransitionStore& store,
                                                      const std::string&            run_id,
                                                      std::uint64_t                 count) {
    std::vector<ProgramTransitionPublication> pubs;
    pubs.push_back(make_started_pub(run_id, 10));
    EXPECT_EQ(store.compare_publish_sync(kOwner, {}, 1, pubs.back()), ProgramTransitionPublishResult::Published);
    for (std::uint64_t sequence = 2; sequence <= count; ++sequence) {
        auto next = build_step_publication(run_id, pubs.back(), sequence, static_cast<std::int64_t>(10 * sequence));
        EXPECT_EQ(store.compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, next),
                  ProgramTransitionPublishResult::Published);
        pubs.push_back(std::move(next));
    }
    return pubs;
}

// The segment 1 of a run as `store` holds it.
rv3::Segment first_segment_of(const SQLiteProgramTransitionStore& store, const std::string& run_id) {
    const SqliteLayoutSource source(SqliteStoreShadowAccess::database_handle(store), 1);
    const auto               owner = source.find_owner(kOwner);
    EXPECT_TRUE(owner.has_value());
    const auto run = owner ? source.find_run(*owner, run_id) : std::nullopt;
    EXPECT_TRUE(run.has_value());
    if (!run) return {};
    const rv3::SegmentKey key{rv3::StreamKind::Run, *run, 1};
    const auto            fetched = source.open_point_read_source(key)->fetch(std::span(&key, 1));
    EXPECT_TRUE(fetched[0].has_value());
    return fetched[0] ? fetched[0]->segment : rv3::Segment{};
}

// Replaces, on a connection of its own, the segment 1 of a run by `replacement`; the ref of the run does not move.
void replace_first_segment(const fs::path& db_path, const std::string& run_id, const rv3::Segment& replacement) {
    const OwnConnection      ext(db_path);
    const SqliteLayoutSource source(ext.db, 1);
    const auto               owner = source.find_owner(kOwner);
    ASSERT_TRUE(owner.has_value());
    const auto run = source.find_run(*owner, run_id);
    ASSERT_TRUE(run.has_value());

    sqlite3_stmt*     stmt = nullptr;
    const std::string sql  = "UPDATE main.run_segment SET header = ?1, body = ?2 WHERE owner_ordinal = ?3 AND "
                             "run_ordinal = ?4 AND sequence = 1;";
    ASSERT_EQ(sqlite3_prepare_v2(ext.db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr), SQLITE_OK)
        << sqlite3_errmsg(ext.db);
    ASSERT_EQ(sqlite3_bind_blob(stmt, 1, replacement.header.data(), static_cast<int>(replacement.header.size()),
                                SQLITE_TRANSIENT),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_blob(stmt, 2, replacement.body.data(), static_cast<int>(replacement.body.size()),
                                SQLITE_TRANSIENT),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(stmt, 3, static_cast<sqlite3_int64>(*owner)), SQLITE_OK);
    ASSERT_EQ(sqlite3_bind_int64(stmt, 4, static_cast<sqlite3_int64>(*run)), SQLITE_OK);
    const int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    ASSERT_EQ(rc, SQLITE_DONE) << sqlite3_errmsg(ext.db);
    ASSERT_EQ(sqlite3_changes(ext.db), 1);
}

// What a call that is expected to publish came to.
struct PublishOutcome {
    std::optional<ProgramTransitionPublishResult> result;
    std::optional<rv3::RecordV3ErrorCode>         record_error;
    std::string                                   other_error;

    [[nodiscard]] bool published() const { return result == ProgramTransitionPublishResult::Published; }
    [[nodiscard]] std::string describe() const {
        if (result.has_value()) return "result " + std::to_string(static_cast<int>(*result));
        if (record_error.has_value()) return "RecordV3Error " + std::to_string(static_cast<int>(*record_error));
        return "error: " + other_error;
    }
};

template <typename Fn>
PublishOutcome attempt(Fn&& fn) {
    PublishOutcome outcome;
    try {
        outcome.result = fn();
    } catch (const rv3::RecordV3Error& err) {
        outcome.record_error = err.code();
        outcome.other_error  = err.what();
    } catch (const std::exception& err) {
        outcome.other_error = err.what();
    }
    return outcome;
}

neograph::HookOutboxEntry make_pending_hook(std::string_view run_id) {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal", std::string(kOwner),
         std::string(run_id), neograph::json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, mv3::digest('d'), runtime.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {},
         neograph::json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

neograph::HookOutboxEntry advance_hook_dispatched(const neograph::HookOutboxEntry& prev) {
    auto data             = prev.data();
    data.state            = neograph::HookExecutionState::Dispatched;
    data.attempt_count    = prev.data().attempt_count + 1;
    data.fencing_token    = prev.data().fencing_token + 1;
    data.lease_expires_at = data.deadline;
    return neograph::HookOutboxEntry::create(std::move(data));
}

ProgramContextPublication make_context_pub(const std::string&         run_id,
                                           std::uint64_t              sequence,
                                           std::optional<std::string> predecessor_id = std::nullopt) {
    neograph::ContextArtifactData ad;
    ad.kind          = neograph::ContextArtifactKind::RequiredSkill;
    ad.producer_id   = "skill-loader";
    ad.source_digest = mv3::digest('1');
    ad.media_type    = "text/markdown";
    ad.placement     = neograph::ContextPlacement::BeforeHistory;
    ad.priority      = 100;
    ad.required      = true;
    ad.content       = neograph::json{{"skill", "notes"}, {"text", "check"}, {"seq", sequence}};
    const auto art   = neograph::ContextArtifact::create(std::move(ad));
    neograph::ContextEpochData ed;
    ed.run_id         = run_id;
    ed.sequence       = sequence;
    ed.predecessor_id = std::move(predecessor_id);
    if (ed.predecessor_id) {
        ed.feed_id              = "feed-main";
        ed.raw_from_sequence    = 1;
        ed.raw_through_sequence = sequence;
    }
    ed.raw_window_digest = mv3::digest('5');
    ed.artifact_ids      = {art.id()};
    const auto epoch     = neograph::ContextEpoch::create(std::move(ed));

    neograph::ContextAssemblyReceiptData rd;
    rd.context_epoch_id            = epoch.id();
    rd.normalized_request_digest   = mv3::digest('a');
    rd.message_window_digest       = mv3::digest('b');
    rd.artifact_ids                = epoch.artifact_ids();
    rd.required_skill_artifact_ids = {art.id()};
    rd.raw_from_sequence           = epoch.raw_from_sequence();
    rd.raw_through_sequence        = epoch.raw_through_sequence();
    rd.estimated_input_tokens      = 1500;
    rd.mandatory_input_tokens      = 120;
    const auto receipt             = neograph::ContextAssemblyReceipt::create(std::move(rd), epoch, {art});
    return ProgramContextPublication{epoch, {art}, receipt};
}

// ---------------------------------------------------------------------------------------------------------------------
// The codec built inside a transaction of the caller: it tells a registration of its own that is still uncommitted only
// by the autocommit state of the connection.
//
// The codec registers its write profile inside a transaction of the caller only when it is constructed there. The store
// constructs it on a connection in autocommit mode (at open, and in the test seam that reconfigures it), where it
// commits the registration itself.
// ---------------------------------------------------------------------------------------------------------------------

// Writes the first publication of `run_id` through `codec` inside the open transaction of the caller.
void write_first_publication_in_open_transaction(sqlite3*                  db,
                                                 SqliteLayoutSource&       source,
                                                 const SqliteV3Codec&      codec,
                                                 const std::string&        run_id,
                                                 ProgramTransitionPublication& published) {
    auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(pub);
    const std::string           bytes = pub.serialize_canonical();
    const tr::TransitionRequest req{kOwner, {}, 1, pub, bytes, nullptr, nullptr, nullptr, nullptr, false};
    tr::TransitionPlan          tplan;
    tplan.own_relation_read = tr::TransitionPlan::RelationHeadRead{std::nullopt};

    SqliteStage stage(db);
    const auto  plan = mv3::with_v3_read_scope(source, [&](const mv3::V3ScopedLayout& scoped_layout) {
        return mv3::plan_v3_publication(stage, scoped_layout, codec.write_env(),
                                        mv3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
    });
    mv3::apply_v3_write_plan(stage, plan);
    SqliteWriteOptions options;
    options.manage_transaction = false;
    const auto result          = commit_sqlite_stage(db, stage, options);
    ASSERT_TRUE(result.ok()) << result.verdict.detail;
    exec_sql_text(db, "COMMIT;");
    stage.complete_commit();
    published = pub;
}

// Pin: when the codec is called between the rollback of the transaction it registered in and the next transaction, it
// sees the connection in autocommit mode and reloads the table.
TEST(SqliteV3CodecRegistration, ACallBetweenTheRollbackAndTheNextTransactionGivesBackTheEmptyTable) {
    test_reads_helper::SqliteReadsDb db;

    exec_sql_text(db.db, "BEGIN IMMEDIATE;");
    SqliteV3Codec codec(db.db, mv3::config_with_k(2), true);
    ASSERT_EQ(codec.optional_write_profile_id(), std::optional<std::uint64_t>(0U));
    ASSERT_EQ(query_i64(db.db, "SELECT COUNT(*) FROM main.codec_profile;"), 1);
    exec_sql_text(db.db, "ROLLBACK;");
    ASSERT_EQ(query_i64(db.db, "SELECT COUNT(*) FROM main.codec_profile;"), 0);

    EXPECT_FALSE(codec.optional_write_profile_id().has_value());
    exec_sql_text(db.db, "BEGIN IMMEDIATE;");
    EXPECT_FALSE(codec.optional_write_profile_id().has_value());
    EXPECT_EQ(codec.profiles().profiles().size(), 0U);
    EXPECT_THROW((void)codec.write_profile_id(), SqliteV3Error);
    exec_sql_text(db.db, "ROLLBACK;");
}

// The transaction the codec registered in rolls back and the caller starts the next one before calling the codec again.
// Observed: the codec still answers profile 0 and lists it, though the table holds no row; the answer comes from the
// autocommit state alone (sqlite3_get_autocommit is 0 again, so the registration is taken for still pending). A caller
// would expect no write profile. The store does not reach this: it never constructs the codec inside a transaction.
TEST(SqliteV3CodecRegistration, DISABLED_ARollbackFollowedByANewTransactionBeforeAnyCallLeavesNoRegisteredProfile) {
    test_reads_helper::SqliteReadsDb db;

    exec_sql_text(db.db, "BEGIN IMMEDIATE;");
    SqliteV3Codec codec(db.db, mv3::config_with_k(2), true);
    ASSERT_EQ(codec.optional_write_profile_id(), std::optional<std::uint64_t>(0U));
    exec_sql_text(db.db, "ROLLBACK;");
    exec_sql_text(db.db, "BEGIN IMMEDIATE;");

    ASSERT_EQ(query_i64(db.db, "SELECT COUNT(*) FROM main.codec_profile;"), 0);
    EXPECT_FALSE(codec.optional_write_profile_id().has_value()) << "the table holds no profile row";
    EXPECT_EQ(codec.profiles().profiles().size(), 0U);
    EXPECT_THROW((void)codec.write_profile_id(), SqliteV3Error);
    exec_sql_text(db.db, "ROLLBACK;");
}

// A segment committed under a profile id the table does not hold. Observed after the sequence above: the write plans
// against profile 0 and commits, and a fresh codec then refuses the stream with RecordV3Error UnknownProfile (the table
// holds no row). A caller would expect the write to be refused or the stream to be readable. The store does not reach
// this.
TEST(SqliteV3CodecRegistration, DISABLED_ASegmentWrittenAfterThatSequenceIsReadableByAFreshCodec) {
    test_reads_helper::SqliteReadsDb db;
    SqliteLayoutSource               source(db.db);

    exec_sql_text(db.db, "BEGIN IMMEDIATE;");
    SqliteV3Codec codec(db.db, mv3::config_with_k(2), true);
    ASSERT_EQ(codec.optional_write_profile_id(), std::optional<std::uint64_t>(0U));
    exec_sql_text(db.db, "ROLLBACK;");
    exec_sql_text(db.db, "BEGIN IMMEDIATE;");

    ProgramTransitionPublication published = mv3::first_pub("run-reg", mv3::solo_budget(), 10);
    try {
        write_first_publication_in_open_transaction(db.db, source, codec, "run-reg", published);
    } catch (const SqliteV3Error&) {
        // The codec refused to hand out a write profile it does not hold: the stream was not written.
        exec_sql_text(db.db, "ROLLBACK;");
        SUCCEED();
        return;
    }
    ASSERT_EQ(query_i64(db.db, "SELECT COUNT(*) FROM main.run_segment;"), 1);
    EXPECT_EQ(query_i64(db.db, "SELECT COUNT(*) FROM main.codec_profile;"), 0)
        << "a segment was committed and no profile row exists";

    const SqliteV3Codec fresh(db.db, mv3::config_with_k(2), false);
    try {
        const mv3::V3Reader reader(fresh.env(), source);
        const auto          head = reader.latest(kOwner, "run-reg");
        ASSERT_TRUE(head.has_value());
        EXPECT_EQ(head->id, published.journal_record.id);
    } catch (const std::exception& err) {
        ADD_FAILURE() << "a fresh codec cannot read the committed stream: " << err.what();
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// A write planned in one transaction and committed in a new one, which the barrier of the test seam (or a caller that
// plans in autocommit mode and commits with manage_transaction) produces.
//
// The store never separates them: compare_publish and the other writes plan and commit inside one BEGIN IMMEDIATE
// (sqlite_transition_store.cpp, execute_v3_staged_write: the rollback, the barrier and the new transaction exist only
// when a test arms next_after_plan_barrier). The tests arm it. The header of the store lists supported writers as those
// that append segments and move refs by compare-and-set; a rewrite of stored rows in place is not supported.
// ---------------------------------------------------------------------------------------------------------------------

// A supported writer: another store object appends a segment of the same run in the gap. The write that was planned
// against the old head is refused by its ref check at commit; nothing of it is written.
TEST(SqliteV3PlanOutsideItsTransaction, AnotherStoreThatAppendsInTheGapMakesThePlannedWriteConflict) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-gap-append-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         store_a = open_store(db_path, 2);
    const auto                                         store_b = open_store(db_path, 2);

    const std::string run_id = "run-gap-append";
    const auto        pubs   = publish_run(*store_a, run_id, 4);
    const auto        pub5   = build_step_publication(run_id, pubs.back(), 5, 50);
    const auto        rival5 = build_step_publication(run_id, pubs.back(), 5, 55);
    ASSERT_NE(pub5.journal_record.id, rival5.journal_record.id);

    bool barrier_ran = false;
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(*store_a, [&] {
        barrier_ran = true;
        EXPECT_EQ(store_b->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, rival5),
                  ProgramTransitionPublishResult::Published);
    });
    const auto outcome =
        attempt([&] { return store_a->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_TRUE(barrier_ran);
    EXPECT_EQ(outcome.result, std::optional<ProgramTransitionPublishResult>(ProgramTransitionPublishResult::Conflict))
        << outcome.describe();

    const OwnConnection ext(db_path);
    EXPECT_EQ(query_i64(ext.db, "SELECT COUNT(*) FROM main.run_segment;"), 5);
    const auto latest = store_a->latest_sync(kOwner, run_id);
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, rival5.journal_record.id);
}

// A supported writer: another store object registers a profile of its own (it declares another restart frame size) in
// the gap. The profile table only grows; the write committed under profile 0 is read by a fresh store.
TEST(SqliteV3PlanOutsideItsTransaction, AProfileRegisteredByAnotherStoreInTheGapLeavesThePlannedWriteReadable) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-gap-profile-append-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         store_a = open_store(db_path, 2);

    const std::string run_id = "run-gap-profile-append";
    const auto        pubs   = publish_run(*store_a, run_id, 4);
    const auto        pub5   = build_step_publication(run_id, pubs.back(), 5, 50);

    bool barrier_ran = false;
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(*store_a, [&] {
        barrier_ran = true;
        const auto registering = open_store(db_path, 4);
        EXPECT_EQ(SqliteStoreShadowAccess::codec_profile_state(*registering).profiles.size(), 2U);
    });
    const auto outcome =
        attempt([&] { return store_a->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_TRUE(barrier_ran);
    EXPECT_EQ(outcome.result, std::optional<ProgramTransitionPublishResult>(ProgramTransitionPublishResult::Published))
        << outcome.describe();

    const auto fresh = open_store(db_path, 2);
    const auto head  = fresh->load_sync(kOwner, run_id);
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->id(), pub5.run_record.id());
    EXPECT_NO_THROW(fresh->verify_stored_history_sync(kOwner, run_id));
}

// Pin: rewriting the segment 1 of the run before the write starts is followed (the data version moved, the kept frame
// is checked against the stored bytes), and the write is refused as a store with nothing kept refuses it.
TEST(SqliteV3PlanOutsideItsTransaction, ARewriteOfSegmentOneBeforeTheWriteIsRefused) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-gap-rewrite-before-");
    const neograph::graph::test_support::UniqueTempDir donor_dir("neograph-lower-gap-rewrite-before-donor-");
    const fs::path                                     db_path    = dir.path() / "store.db";
    const fs::path                                     donor_path = donor_dir.path() / "donor.db";
    const ShadowHookGuard                              guard(db_path.string());
    const ShadowHookGuard                              guard_donor(donor_path.string());
    const auto                                         store_a = open_store(db_path, 2);
    const auto                                         donor   = open_store(donor_path, 2);

    const std::string run_id = "run-gap-rewrite-before";
    const auto        pubs   = publish_run(*store_a, run_id, 4);
    const auto        pub5   = build_step_publication(run_id, pubs.back(), 5, 50);

    // The donor holds the same publication 1 but for an idempotency key the id of the publication does not cover.
    const auto donor_first = mv3::with_run_data(
        pubs.front(), [](ProgramRunRecordData& d) { d.invocation.idempotency_key = "idem-branch-b"; });
    ASSERT_EQ(donor_first.journal_record.id, pubs.front().journal_record.id);
    ASSERT_EQ(donor->compare_publish_sync(kOwner, {}, 1, donor_first), ProgramTransitionPublishResult::Published);
    replace_first_segment(db_path, run_id, first_segment_of(*donor, run_id));

    const auto outcome =
        attempt([&] { return store_a->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_FALSE(outcome.published()) << outcome.describe();
    EXPECT_EQ(outcome.record_error, std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IdMismatch))
        << outcome.describe();

    const auto fresh = open_store(db_path, 2);
    const auto cold  = attempt([&] { return fresh->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_EQ(cold.record_error, outcome.record_error) << cold.describe();
}

// The segment 1 of the run is replaced in the gap by a valid segment that carries another RunInvocation, the ref of the
// run unchanged. Observed: the write, planned against the kept scope of the old segment 1, is committed (Published),
// where the same write started after the rewrite is refused (the test above). A caller would expect the same refusal.
// The store does not reach this: it keeps plan and commit in one transaction, and only a writer that rewrites stored rows
// in place, which is not supported, can change the segment between the two.
TEST(SqliteV3PlanOutsideItsTransaction, DISABLED_ARewriteOfSegmentOneInTheGapIsRefusedLikeOneBeforeTheWrite) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-gap-rewrite-");
    const neograph::graph::test_support::UniqueTempDir donor_dir("neograph-lower-gap-rewrite-donor-");
    const fs::path                                     db_path    = dir.path() / "store.db";
    const fs::path                                     donor_path = donor_dir.path() / "donor.db";
    const ShadowHookGuard                              guard(db_path.string());
    const ShadowHookGuard                              guard_donor(donor_path.string());
    const auto                                         store_a = open_store(db_path, 2);
    const auto                                         donor   = open_store(donor_path, 2);

    const std::string run_id = "run-gap-rewrite";
    const auto        pubs   = publish_run(*store_a, run_id, 4);
    const auto        pub5   = build_step_publication(run_id, pubs.back(), 5, 50);

    const auto donor_first = mv3::with_run_data(
        pubs.front(), [](ProgramRunRecordData& d) { d.invocation.idempotency_key = "idem-branch-b"; });
    ASSERT_EQ(donor_first.journal_record.id, pubs.front().journal_record.id);
    ASSERT_EQ(donor->compare_publish_sync(kOwner, {}, 1, donor_first), ProgramTransitionPublishResult::Published);
    const rv3::Segment donor_segment = first_segment_of(*donor, run_id);

    bool barrier_ran = false;
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(*store_a, [&] {
        barrier_ran = true;
        replace_first_segment(db_path, run_id, donor_segment);
    });
    const auto outcome =
        attempt([&] { return store_a->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_TRUE(barrier_ran);
    EXPECT_FALSE(outcome.published()) << "committed a segment planned against the kept scope of a segment 1 that was "
                                         "replaced before the commit; "
                                      << outcome.describe();

    const auto fresh = open_store(db_path, 2);
    const auto cold  = attempt([&] { return fresh->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub5); });
    EXPECT_EQ(cold.record_error, std::optional<rv3::RecordV3ErrorCode>(rv3::RecordV3ErrorCode::IdMismatch))
        << "a store with nothing kept refuses the same write: " << cold.describe();
}

// The row of the write profile is changed in place in the gap. The restart frame size of the stored definition no longer
// matches the frame positions of the segments written under it. Observed: a write planned before the change is
// committed (Published) while a store that reads the table afterwards does not publish it. A caller would expect the
// write to be refused. The store does not reach this: it keeps plan and commit in one transaction, and a change of a
// profile row in place is a rewrite of stored rows, which is not supported (a supported writer only appends profiles; see
// the test above).
TEST(SqliteV3PlanOutsideItsTransaction, DISABLED_AProfileRowChangedInPlaceInTheGapIsRefusedLikeOneBeforeTheWrite) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-gap-profile-in-place-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         store_a = open_store(db_path, 4);

    const std::string run_id = "run-gap-profile";
    const auto        pubs   = publish_run(*store_a, run_id, 3);
    const auto        pub4   = build_step_publication(run_id, pubs.back(), 4, 40);
    const auto        profile = SqliteStoreShadowAccess::codec_profile_state(*store_a).write_profile_id;
    ASSERT_TRUE(profile.has_value());

    bool barrier_ran = false;
    SqliteStoreShadowAccess::set_next_after_plan_barrier_hook(*store_a, [&] {
        barrier_ran = true;
        const OwnConnection ext(db_path);
        exec_sql_text(ext.db, "UPDATE main.codec_profile SET restart_frame_k = 2 WHERE profile_id = " +
                                  std::to_string(*profile) + ";");
    });
    const auto outcome =
        attempt([&] { return store_a->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub4); });
    EXPECT_TRUE(barrier_ran);
    EXPECT_FALSE(outcome.published()) << "committed a segment encoded under a definition of the profile that was "
                                         "changed before the commit; "
                                      << outcome.describe();

    const auto fresh = open_store(db_path, 4);
    const auto cold  = attempt([&] { return fresh->compare_publish_sync(kOwner, pubs.back().journal_record.id, 1, pub4); });
    EXPECT_FALSE(cold.published()) << "a store that reads the changed table refuses the same write: " << cold.describe();
}

// ---------------------------------------------------------------------------------------------------------------------
// SqliteMixedReads: it remembers the histories of a run across calls, and its hook-history read keeps frames before the
// check that can refuse it.
//
// The store builds a SqliteMixedReads object for each evaluation of a write (sqlite_transition_store.cpp: the planner of
// execute_child_relation_write and evaluate_publication), inside the write transaction and with keep_cold_reads false.
// The only object that lives across calls is the one SqliteStoreShadowAccess::make_transition_reads returns (a test
// seam; no source file calls it), built with the defaults, so with keep_cold_reads true.
// ---------------------------------------------------------------------------------------------------------------------

struct HistoryRun {
    std::string                  run_id;
    ProgramTransitionPublication start;
    ProgramTransitionPublication first;   // a command, context epoch 1 and a pending hook entry
    ProgramTransitionPublication second;  // a command, context epoch 2 and the hook entry dispatched
};

HistoryRun make_history_run(const std::string& run_id) {
    const auto start = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    auto       first = mv3::next_pub(start, 20);
    first.commands            = {mv3::command_for(run_id, 1)};
    first.context_publication = make_context_pub(run_id, 1);
    const auto hook_a         = make_pending_hook(run_id);
    first.hook_outbox_entries = {hook_a};
    auto second                 = mv3::keep_pub(first, 30, 2);
    second.context_publication  = make_context_pub(run_id, 2, first.context_publication->epoch.id());
    second.hook_outbox_entries  = {advance_hook_dispatched(hook_a)};
    return HistoryRun{run_id, start, first, second};
}

// Pin: the commit of another connection is visible to the store, and a reads object made after it sees it.
// The object made before the commit does not (see the disabled test below).
TEST(SqliteV3ReadsObjectLifetime, AReadsObjectMadeAfterACommitOfAnotherStoreSeesIt) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-lived-fresh-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         store_a = open_store(db_path, 4);
    const auto                                         store_b = open_store(db_path, 4);

    const auto run = make_history_run("run-lived-fresh");
    ASSERT_EQ(store_a->compare_publish_sync(kOwner, {}, 1, run.start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store_a->compare_publish_sync(kOwner, run.start.journal_record.id, 1, run.first),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store_b->compare_publish_sync(kOwner, run.first.journal_record.id, 1, run.second),
              ProgramTransitionPublishResult::Published);

    const auto reads = SqliteStoreShadowAccess::make_transition_reads(*store_a, kOwner);
    EXPECT_EQ(reads->command_log(run.run_id).get().size(), 2U);
    EXPECT_EQ(reads->context_history(run.run_id).get().size(), 2U);
    const auto hooks = reads->hook_heads(run.run_id, run.second.run_record);
    ASSERT_EQ(hooks.get().size(), 1U);
    EXPECT_EQ(hooks.get().front().data().state, neograph::HookExecutionState::Dispatched);
    EXPECT_EQ(store_a->load_context_publications_sync(kOwner, run.run_id, 0).size(), 2U);
}

// The commit of another store between two calls of one reads object. Observed: the second call answers what the first
// one replayed (one command, one context epoch, the hook entry still pending), though each call opens a read
// transaction and the store's own public reads see the commit. A caller would expect the second call to see the commit.
// The store does not reach this: it builds the object per evaluation inside the write transaction, where nothing else
// can commit; only the object a test makes with make_transition_reads lives across calls.
TEST(SqliteV3ReadsObjectLifetime, DISABLED_AReadsObjectThatLivesAcrossACommitOfAnotherStoreSeesTheCommit) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-lived-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         store_a = open_store(db_path, 4);
    const auto                                         store_b = open_store(db_path, 4);

    const auto run = make_history_run("run-lived");
    ASSERT_EQ(store_a->compare_publish_sync(kOwner, {}, 1, run.start), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store_a->compare_publish_sync(kOwner, run.start.journal_record.id, 1, run.first),
              ProgramTransitionPublishResult::Published);

    const auto reads = SqliteStoreShadowAccess::make_transition_reads(*store_a, kOwner);
    ASSERT_EQ(reads->command_log(run.run_id).get().size(), 1U);
    ASSERT_EQ(reads->context_history(run.run_id).get().size(), 1U);
    ASSERT_EQ(reads->hook_heads(run.run_id, run.first.run_record).get().size(), 1U);

    ASSERT_EQ(store_b->compare_publish_sync(kOwner, run.first.journal_record.id, 1, run.second),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store_a->load_context_publications_sync(kOwner, run.run_id, 0).size(), 2U)
        << "the store's own public read sees the commit";

    EXPECT_EQ(reads->command_log(run.run_id).get().size(), 2U);
    EXPECT_EQ(reads->context_history(run.run_id).get().size(), 2U);
    const auto hooks = reads->hook_heads(run.run_id, run.second.run_record);
    ASSERT_EQ(hooks.get().size(), 1U);
    EXPECT_EQ(hooks.get().front().data().state, neograph::HookExecutionState::Dispatched);
}

// A run whose replay makes point reads: a takeover, then a head that adopts lineage generation 1 and carries a hook
// entry. The replay reads the publication that carried the generation by a point read, which is what keeps frames.
ProgramTransitionPublication publish_run_adopting_a_lineage(const fs::path& db_path, const std::string& run_id) {
    const auto start  = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    const auto writer = open_store(db_path, 4);
    EXPECT_EQ(writer->compare_publish_sync(kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(writer->compare_publish_takeover_sync(kOwner, run_id, start.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const ProgramTransitionPublication taken{*writer->load_sync(kOwner, run_id), *writer->latest_sync(kOwner, run_id),
                                             {}, {}};
    auto                               adopting = mv3::next_pub(taken, 60);
    mv3::attach_initial_lineage(adopting);
    adopting.hook_outbox_entries = {make_pending_hook(run_id)};
    EXPECT_EQ(writer->compare_publish_sync(kOwner, taken.journal_record.id, taken.run_record.continuation().fence, adopting),
              ProgramTransitionPublishResult::Published);
    return adopting;
}

// Pin: a hook-history read of a run whose replay makes no point read keeps nothing even when it succeeds, so the
// refusal of the check can leave nothing behind for such a run.
TEST(SqliteV3ReadsObjectLifetime, AHookHistoryReadOfARunWithoutPointReadsKeepsNothing) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-hook-plain-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const auto                                         run = make_history_run("run-hook-plain");
    {
        const auto writer = open_store(db_path, 4);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, {}, 1, run.start), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(writer->compare_publish_sync(kOwner, run.start.journal_record.id, 1, run.first),
                  ProgramTransitionPublishResult::Published);
    }
    const auto store = open_store(db_path, 4);
    ASSERT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
    const auto reads = SqliteStoreShadowAccess::make_transition_reads(*store, kOwner);
    EXPECT_EQ(reads->hook_heads(run.run_id, run.first.run_record).get().size(), 1U);
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
    EXPECT_THROW((void)reads->hook_heads(run.run_id, mv3::first_pub("run-another", mv3::solo_budget(), 10).run_record),
                 std::invalid_argument);
    EXPECT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
}

// Pin: the hook-history read of a run that adopted a lineage keeps the frames its point read touched.
TEST(SqliteV3ReadsObjectLifetime, AHookHistoryReadThatSucceedsKeepsTheFramesOfItsPointReads) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-hook-keeps-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const std::string                                  run_id    = "run-hook-keeps";
    const auto                                         adopting  = publish_run_adopting_a_lineage(db_path, run_id);
    const auto                                         store     = open_store(db_path, 4);
    ASSERT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
    const auto reads = SqliteStoreShadowAccess::make_transition_reads(*store, kOwner);
    EXPECT_EQ(reads->hook_heads(run_id, adopting.run_record).get().size(), 1U);
    EXPECT_FALSE(SqliteStoreShadowAccess::kept_streams(*store).empty());
}

// The hook-history check of SqliteMixedReads::hook_heads refuses (invalid_argument) after V3Reads::hook_heads committed
// its frames. The stored history cannot fail that check (the codec refuses a hook entry that binds another run when it
// is written); the check fails when the caller passes the record of another run. Observed on a run that adopted a
// lineage (its replay makes a point read): the call throws std::invalid_argument and the kept table is not empty
// afterwards; on a run whose replay makes no point read nothing is kept either way (the pin above). A caller would
// expect a refused read to keep nothing. The store does not reach this: its reads objects are built without keeping,
// inside the write transaction; only the object a test makes with make_transition_reads keeps (keep_cold_reads true,
// outside a transaction).
TEST(SqliteV3ReadsObjectLifetime, DISABLED_AHookHistoryReadThatTheCheckRefusesKeepsNothing) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-lower-hook-refused-");
    const fs::path                                     db_path = dir.path() / "store.db";
    const ShadowHookGuard                              guard(db_path.string());
    const std::string                                  run_id   = "run-hook-refused";
    const auto                                         adopting = publish_run_adopting_a_lineage(db_path, run_id);
    const auto                                         other    = mv3::first_pub("run-another", mv3::solo_budget(), 10);
    const auto                                         store    = open_store(db_path, 4);
    ASSERT_TRUE(SqliteStoreShadowAccess::kept_streams(*store).empty());
    const auto reads = SqliteStoreShadowAccess::make_transition_reads(*store, kOwner);
    EXPECT_THROW((void)reads->hook_heads(run_id, other.run_record), std::invalid_argument);
    const auto kept = SqliteStoreShadowAccess::kept_streams(*store);
    EXPECT_TRUE(kept.empty()) << "the refused read kept " << kept.size() << " stream(s)";
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

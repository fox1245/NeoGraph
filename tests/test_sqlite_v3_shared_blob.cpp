#include "fixtures/memory_v3_reads_fixtures.h"

#include "canonical_json.h"
#include "memory_v3_codec.h"
#include "memory_v3_layout.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_gc.h"
#include "sqlite_v3_mixed_reads.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs  = std::filesystem;
namespace mv3 = memory_v3;
namespace rv3 = record_v3;

constexpr std::string_view kOwner = "owner-a";

struct TempDir final {
    fs::path path;

    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto                        id = counter.fetch_add(1, std::memory_order_relaxed);
        const auto now = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path           = fs::temp_directory_path() /
               ("neograph-sqlite-v3-sb-" + std::to_string(static_cast<unsigned long>(::getpid())) + "-" +
                std::to_string(now) + "-" + std::to_string(id));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct RawSqliteDb final {
    sqlite3* db = nullptr;

    explicit RawSqliteDb(const fs::path& file, int flags = SQLITE_OPEN_READWRITE) {
        if (sqlite3_open_v2(file.c_str(), &db, flags, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) {
                sqlite3_close(db);
                db = nullptr;
            }
            throw std::runtime_error(msg);
        }
    }

    ~RawSqliteDb() {
        if (db) sqlite3_close(db);
    }

    RawSqliteDb(const RawSqliteDb&)            = delete;
    RawSqliteDb& operator=(const RawSqliteDb&) = delete;
};

class ScopedOpenConfigHook final {
public:
    template <typename Fn>
    ScopedOpenConfigHook(std::string_view db_path, Fn&& fn) : db_path_(db_path) {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(db_path_, std::forward<Fn>(fn));
    }

    ~ScopedOpenConfigHook() { SqliteStoreShadowAccess::clear_open_hooks(db_path_); }

    ScopedOpenConfigHook(const ScopedOpenConfigHook&)            = delete;
    ScopedOpenConfigHook& operator=(const ScopedOpenConfigHook&) = delete;

private:
    std::string db_path_;
};

void exec_sql(sqlite3* db, std::string_view sql) {
    char*             err = nullptr;
    const std::string copy(sql);
    if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error(msg);
    }
}

std::int64_t query_i64(sqlite3* db, std::string_view sql) {
    sqlite3_stmt*     stmt = nullptr;
    const std::string copy(sql);
    if (sqlite3_prepare_v2(db, copy.c_str(), static_cast<int>(copy.size()), &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    std::int64_t value = 0;
    const int    rc    = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        value = sqlite3_column_int64(stmt, 0);
    } else if (rc != SQLITE_DONE) {
        const std::string msg = sqlite3_errmsg(db);
        sqlite3_finalize(stmt);
        throw std::runtime_error(msg);
    }
    sqlite3_finalize(stmt);
    return value;
}

std::vector<std::string> query_blobs_by_owner(sqlite3* db, std::uint64_t owner_ordinal) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db,
                           "SELECT digest, body FROM main.shared_blob "
                           "WHERE owner_ordinal = ?1 ORDER BY digest ASC;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(owner_ordinal));
    std::vector<std::string> bodies;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            const std::string msg = sqlite3_errmsg(db);
            sqlite3_finalize(stmt);
            throw std::runtime_error(msg);
        }
        const auto* raw = static_cast<const char*>(sqlite3_column_blob(stmt, 1));
        const int   len = sqlite3_column_bytes(stmt, 1);
        bodies.emplace_back(raw ? raw : "", static_cast<std::size_t>(len));
    }
    sqlite3_finalize(stmt);
    return bodies;
}

SQLiteProgramTransitionStore::Options make_opts(std::int64_t write_format) {
    SQLiteProgramTransitionStore::Options opts;
    opts.write_format = write_format;
    return opts;
}

json make_large_object(std::string_view tag, std::size_t payload_bytes = 6000, char fill = 'x') {
    json nested         = json::object();
    nested["tag"]       = std::string(tag);
    nested["blob_text"] = std::string(payload_bytes, fill);
    json root           = json::object();
    root["kind"]        = "shared_context";
    root["inner"]       = std::move(nested);
    return root;
}

ProgramTransitionPublication make_run_first_pub(std::string_view   owner_scope,
                                                const std::string& run_id,
                                                const RunBudget&   budget,
                                                const json&        input_json,
                                                std::int64_t       time_ms = 10) {
    auto pub                    = mv3::first_pub(run_id, budget, time_ms);
    auto data                   = mv3::copy_run_record_data(pub.run_record);
    data.owner_scope            = std::string(owner_scope);
    data.invocation.owner_scope = std::string(owner_scope);
    data.invocation.input       = input_json;
    pub.run_record              = ProgramRunRecord::create(std::move(data));
    return pub;
}

ProgramTransitionPublication make_run_terminal_pub(const ProgramTransitionPublication& prev,
                                                   std::string_view                    owner_scope,
                                                   const json&                         input_json,
                                                   std::int64_t                        time_ms = 20) {
    auto end                  = mv3::terminal_pub(prev, time_ms);
    auto data                 = mv3::copy_run_record_data(end.run_record);
    data.owner_scope          = std::string(owner_scope);
    data.invocation.owner_scope = std::string(owner_scope);
    data.invocation.input     = input_json;
    end.run_record            = ProgramRunRecord::create(std::move(data));
    return end;
}

class EmptySqliteV2ReadBackend final : public SqliteV2ReadBackend {
public:
    std::optional<ProgramRunPublicationHead> run_publication_head(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramCommandPublicationHead> command_publication_head(std::string_view,
                                                                          std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunRecord>     run(std::string_view, std::string_view) const override { return std::nullopt; }
    std::optional<ProgramJournalRecord> latest(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramEvent> events(std::string_view, std::string_view, std::uint64_t) const override { return {}; }
    std::vector<ProgramEffectOutboxEntry> effects(std::string_view, std::string_view, std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> javascript_commands(std::string_view, std::string_view,
                                                                          std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramContextPublication> context_publications(std::string_view, std::string_view,
                                                                std::uint64_t) const override {
        return {};
    }
    std::vector<ProgramChildSynthesisRecord> child_syntheses(std::string_view, std::string_view) const override {
        return {};
    }
    std::vector<HookOutboxEntry> hook_outbox_entries(std::string_view, std::string_view) const override { return {}; }
    void                         verify_stored_history(std::string_view, std::string_view) const override {}
    std::optional<MigrationPlan> migration_plan(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> lineage(std::string_view, std::string_view) const override { return std::nullopt; }
    std::optional<std::string> run_lineage_id(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> run_lineage(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunLineage> lineage_head(std::string_view, std::string_view,
                                                  std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramRunGeneration> generation(std::string_view, std::string_view, std::uint64_t) const override {
        return std::nullopt;
    }
    std::optional<ProgramTransitionPublication> generation_initial_publication(std::string_view, std::string_view,
                                                                               std::uint64_t) const override {
        return std::nullopt;
    }
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view, std::string_view,
                                                                 std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramExecutionLease> execution_lease(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelationHead> child_relation_head(std::string_view, std::string_view) const override {
        return std::nullopt;
    }
    std::optional<ProgramChildRelation> child_relation(std::string_view, std::string_view,
                                                       std::string_view) const override {
        return std::nullopt;
    }
    std::vector<ProgramChildRelation> child_relations(std::string_view, std::string_view, bool) const override {
        return {};
    }
};

TEST(SqliteV3SharedBlob, DedupAndColdReopen) {
    TempDir           dir;
    const fs::path    db_path = dir.path / "dedup.db";
    const json        payload = make_large_object("shared-dedup", 6000, 'd');
    const std::string expected_canonical = detail::canonical_json_bytes(payload);

    {
        SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
        for (const std::string& run_id : {"run-1", "run-2", "run-3"}) {
            const auto pub = make_run_first_pub(kOwner, run_id, mv3::solo_budget(), payload);
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 1);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge;"), 3);
    }

    SQLiteProgramTransitionStore reopened(db_path.string(), make_opts(3));
    for (const std::string& run_id : {"run-1", "run-2", "run-3"}) {
        const auto loaded = reopened.load_sync(kOwner, run_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, run_id));
    }
}

TEST(SqliteV3SharedBlob, CrossOwnerIsolation) {
    TempDir        dir;
    const fs::path db_path        = dir.path / "owners.db";
    const json     shared_payload = make_large_object("cross-owner", 6000, 'o');
    const json     keep_payload   = make_large_object("owner-a-keep", 6000, 'k');

    {
        SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
        const auto                   a_drop1 = make_run_first_pub("owner-a", "run-drop", mv3::solo_budget(), shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", "", 1, a_drop1), ProgramTransitionPublishResult::Published);
        const auto a_drop2 = make_run_terminal_pub(a_drop1, "owner-a", shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", a_drop1.journal_record.id, 1, a_drop2),
                  ProgramTransitionPublishResult::Published);

        const auto a_keep = make_run_first_pub("owner-a", "run-keep", mv3::solo_budget(), keep_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-a", "", 1, a_keep), ProgramTransitionPublishResult::Published);

        const auto b_run = make_run_first_pub("owner-b", "run-b", mv3::solo_budget(), shared_payload);
        ASSERT_EQ(store.compare_publish_sync("owner-b", "", 1, b_run), ProgramTransitionPublishResult::Published);

        sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 3);

        const auto gc_res =
            store.collect_garbage_sync("owner-a", {.retire_run_ids = {"run-drop"}, .backfill_missing_edges = true});
        EXPECT_EQ(gc_res.status, ProgramTransitionGcStatus::Collected);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob WHERE owner_ordinal = 1;"), 1);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob WHERE owner_ordinal = 2;"), 1);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge WHERE owner_ordinal = 2;"), 1);

        // Corrupt owner-a's remaining shared_blob row; owner-b must stay valid and readable.
        const auto bodies_a = query_blobs_by_owner(db, 1);
        ASSERT_EQ(bodies_a.size(), 1U);
        std::string flipped = bodies_a[0];
        flipped.back() ^= 0x55;
        sqlite3_stmt* upd = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE main.shared_blob SET body = ?1 WHERE owner_ordinal = 1;", -1, &upd,
                                     nullptr),
                  SQLITE_OK);
        sqlite3_bind_blob(upd, 1, flipped.data(), static_cast<int>(flipped.size()), SQLITE_TRANSIENT);
        EXPECT_EQ(sqlite3_step(upd), SQLITE_DONE);
        sqlite3_finalize(upd);
    }

    SQLiteProgramTransitionStore reopened(db_path.string(), make_opts(3));
    const auto                   b_loaded = reopened.load_sync("owner-b", "run-b");
    ASSERT_TRUE(b_loaded.has_value());
    EXPECT_EQ(detail::canonical_json_bytes(b_loaded->invocation().input), detail::canonical_json_bytes(shared_payload));
    EXPECT_NO_THROW(reopened.verify_stored_history_sync("owner-b", "run-b"));
    EXPECT_THROW(reopened.verify_stored_history_sync("owner-a", "run-keep"), rv3::RecordV3Error);
}

TEST(SqliteV3SharedBlob, GcReclamationRestrictFkAndOrphanSweep) {
    TempDir        dir;
    const fs::path db_path        = dir.path / "gc.db";
    const json     unique_payload = make_large_object("gc-unique", 6000, 'u');
    const json     shared_payload = make_large_object("gc-shared", 6000, 's');

    SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
    const auto                   u1 = make_run_first_pub(kOwner, "run-unique", mv3::solo_budget(), unique_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, u1), ProgramTransitionPublishResult::Published);
    const auto u2 = make_run_terminal_pub(u1, kOwner, unique_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, u1.journal_record.id, 1, u2), ProgramTransitionPublishResult::Published);

    const auto s1 = make_run_first_pub(kOwner, "run-shared-1", mv3::solo_budget(), shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, s1), ProgramTransitionPublishResult::Published);
    const auto s2 = make_run_terminal_pub(s1, kOwner, shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, s1.journal_record.id, 1, s2), ProgramTransitionPublishResult::Published);

    const auto s_live = make_run_first_pub(kOwner, "run-shared-2", mv3::solo_budget(), shared_payload);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, s_live), ProgramTransitionPublishResult::Published);

    {
        RawSqliteDb raw(db_path);
        exec_sql(raw.db, "PRAGMA foreign_keys = ON;");
        sqlite3_stmt* del = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(raw.db, "DELETE FROM main.shared_blob;", -1, &del, nullptr), SQLITE_OK);
        const int rc  = sqlite3_step(del);
        const int ext = sqlite3_extended_errcode(raw.db);
        EXPECT_EQ(rc, SQLITE_CONSTRAINT);
        EXPECT_TRUE(ext == SQLITE_CONSTRAINT_FOREIGNKEY || ext == SQLITE_CONSTRAINT_TRIGGER) << ext;
        EXPECT_NE(std::string_view(sqlite3_errmsg(raw.db)).find("FOREIGN KEY"), std::string_view::npos)
            << sqlite3_errmsg(raw.db);
        sqlite3_finalize(del);
    }

    const auto gc1 = store.collect_garbage_sync(
        kOwner, {.retire_run_ids = {"run-unique", "run-shared-1"}, .backfill_missing_edges = true});
    EXPECT_EQ(gc1.status, ProgramTransitionGcStatus::Collected);
    EXPECT_GT(gc1.deleted_run_segments, 0U);

    sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge;"), 1);
    const auto live_loaded = store.load_sync(kOwner, "run-shared-2");
    ASSERT_TRUE(live_loaded.has_value());
    EXPECT_EQ(detail::canonical_json_bytes(live_loaded->invocation().input), detail::canonical_json_bytes(shared_payload));

    // Insert an unreferenced orphan shared_blob and confirm GC sweeps it even with cands.empty().
    {
        RawSqliteDb raw(db_path);
        exec_sql(raw.db,
                 "INSERT INTO main.shared_blob(owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body) "
                 "VALUES((SELECT MIN(ordinal) FROM main.owner), zeroblob(32), 0, 4, 0, X'01020304');");
    }
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 2);

    const auto gc2 = store.collect_garbage_sync(kOwner, {.retire_run_ids = {}, .backfill_missing_edges = true});
    EXPECT_EQ(gc2.status, ProgramTransitionGcStatus::NothingToCollect);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 1);
    EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, "run-shared-2"));
}

TEST(SqliteV3SharedBlob, VerifyStoredHistoryBypassesWarmCacheOnBodyTamperAndMissingEdge) {
    TempDir        dir;
    const fs::path db_path = dir.path / "verify_bypass.db";

    const json run_body_json   = make_large_object("run-body", 6000, 'a');
    const json run_edge_json   = make_large_object("run-edge", 6000, 'b');
    const json rel_tamper_json = make_large_object("rel-tamper", 6000, 'c');
    const json rel_edge_json   = make_large_object("rel-edge", 6000, 'd');
    const json small_json      = json::parse(R"({"parent":"small"})");

    SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "run-body", mv3::solo_budget(), run_body_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "run-edge", mv3::solo_budget(), run_edge_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "rel-tamper", mv3::parent_budget(), small_json)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1,
                                         make_run_first_pub(kOwner, "rel-edge", mv3::parent_budget(), small_json)),
              ProgramTransitionPublishResult::Published);

    auto make_child = [](const std::string& parent_id, const std::string& child_id, const json& input_json) {
        ProgramChildRecord child;
        child.child_run_id = child_id;
        child.link_id      = mv3::digest('7');
        child.link_receipt = "link-" + child_id;
        child.invocation   = ProgramPersistedInvocation{input_json, mv3::leaf_grant(), "trace-" + child_id, parent_id, 1};
        child.state        = ProgramChildState::Publishing;
        return child;
    };

    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "rel-tamper", 1, make_child("rel-tamper", "c-tamper", rel_tamper_json))
                  .status,
              ProgramChildRelationStatus::Applied);
    ASSERT_EQ(store.insert_child_relation_sync(kOwner, "rel-edge", 1, make_child("rel-edge", "c-edge", rel_edge_json))
                  .status,
              ProgramChildRelationStatus::Applied);

    // Warm all caches on the open store.
    ASSERT_TRUE(store.load_sync(kOwner, "run-body").has_value());
    ASSERT_TRUE(store.latest_sync(kOwner, "run-body").has_value());
    ASSERT_TRUE(store.load_sync(kOwner, "run-edge").has_value());
    ASSERT_TRUE(store.latest_sync(kOwner, "run-edge").has_value());
    ASSERT_FALSE(store.load_child_relations_sync(kOwner, "rel-tamper", false).empty());
    ASSERT_TRUE(store.load_child_relation_sync(kOwner, "rel-tamper", "c-tamper").has_value());
    ASSERT_FALSE(store.load_child_relations_sync(kOwner, "rel-edge", false).empty());
    ASSERT_TRUE(store.load_child_relation_sync(kOwner, "rel-edge", "c-edge").has_value());

    for (const std::string& rid : {"run-body", "run-edge", "rel-tamper", "rel-edge"}) {
        EXPECT_NO_THROW(store.verify_stored_history_sync(kOwner, rid));
    }

    auto find_digest_for_run = [&](std::string_view run_id, int stream_kind_code) -> std::string {
        RawSqliteDb   raw(db_path);
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(
                raw.db,
                "SELECT e.blob_digest FROM main.segment_blob_edge e "
                "JOIN main.run r ON r.owner_ordinal = e.owner_ordinal AND r.ordinal = e.src_subject_ordinal "
                "WHERE r.run_id = ?1 AND e.src_stream_kind = ?2 LIMIT 1;",
                -1, &stmt, nullptr) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(raw.db));
        }
        sqlite3_bind_text(stmt, 1, run_id.data(), static_cast<int>(run_id.size()), SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 2, stream_kind_code);
        if (sqlite3_step(stmt) != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            throw std::runtime_error("missing edge for run");
        }
        const auto* ptr = static_cast<const char*>(sqlite3_column_blob(stmt, 0));
        const int   len = sqlite3_column_bytes(stmt, 0);
        std::string out(ptr ? ptr : "", static_cast<std::size_t>(len));
        sqlite3_finalize(stmt);
        return out;
    };

    auto tamper_body = [&](const std::string& digest) {
        RawSqliteDb   raw(db_path);
        sqlite3_stmt* sel = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(raw.db, "SELECT body FROM main.shared_blob WHERE digest = ?1;", -1, &sel, nullptr),
                  SQLITE_OK);
        sqlite3_bind_blob(sel, 1, digest.data(), static_cast<int>(digest.size()), SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(sel), SQLITE_ROW);
        const auto* ptr = static_cast<const char*>(sqlite3_column_blob(sel, 0));
        const int   len = sqlite3_column_bytes(sel, 0);
        std::string body(ptr ? ptr : "", static_cast<std::size_t>(len));
        sqlite3_finalize(sel);

        ASSERT_FALSE(body.empty());
        body.back() ^= 0x55;
        sqlite3_stmt* upd = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(raw.db, "UPDATE main.shared_blob SET body = ?1 WHERE digest = ?2;", -1, &upd,
                                     nullptr),
                  SQLITE_OK);
        sqlite3_bind_blob(upd, 1, body.data(), static_cast<int>(body.size()), SQLITE_TRANSIENT);
        sqlite3_bind_blob(upd, 2, digest.data(), static_cast<int>(digest.size()), SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(upd), SQLITE_DONE);
        sqlite3_finalize(upd);
    };

    auto delete_edge = [&](const std::string& digest) {
        RawSqliteDb   raw(db_path);
        sqlite3_stmt* del = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(raw.db, "DELETE FROM main.segment_blob_edge WHERE blob_digest = ?1;", -1, &del,
                                     nullptr),
                  SQLITE_OK);
        sqlite3_bind_blob(del, 1, digest.data(), static_cast<int>(digest.size()), SQLITE_TRANSIENT);
        ASSERT_EQ(sqlite3_step(del), SQLITE_DONE);
        sqlite3_finalize(del);
    };

    tamper_body(find_digest_for_run("run-body", 1));
    EXPECT_THROW(store.verify_stored_history_sync(kOwner, "run-body"), rv3::RecordV3Error);

    delete_edge(find_digest_for_run("run-edge", 1));
    try {
        store.verify_stored_history_sync(kOwner, "run-edge");
        FAIL() << "expected StoredSegmentCorrupt on missing Run segment_blob_edge";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }

    tamper_body(find_digest_for_run("rel-tamper", 2));
    EXPECT_THROW(store.verify_stored_history_sync(kOwner, "rel-tamper"), rv3::RecordV3Error);

    delete_edge(find_digest_for_run("rel-edge", 2));
    try {
        store.verify_stored_history_sync(kOwner, "rel-edge");
        FAIL() << "expected StoredSegmentCorrupt on missing Relation segment_blob_edge";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }
}

TEST(SqliteV3SharedBlob, PreSharedBlobReadOnlyDbCompatibilityAndCorruptV2MissingTables) {
    // Case A: pure container_version = 1 DB missing shared_blob/segment_blob_edge opened read-only succeeds.
    {
        TempDir        dir;
        const fs::path db_path = dir.path / "legacy_v1_ro.db";
        {
            ScopedOpenConfigHook hook(db_path.string(), [](rv3::Configuration& cfg) {
                cfg.shared_blob_threshold_bytes = 0;
            });
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
            const auto pub = make_run_first_pub(kOwner, "run-v1", mv3::solo_budget(), json{{"k", "v1"}});
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        {
            RawSqliteDb raw(db_path);
            exec_sql(raw.db,
                     "DROP INDEX IF EXISTS main.segment_blob_edge_blob_idx;"
                     "DROP TABLE main.segment_blob_edge;"
                     "DROP TABLE main.shared_blob;"
                     "UPDATE main.codec_profile SET container_version = 1;");
        }

        RawSqliteDb              ro(db_path, SQLITE_OPEN_READONLY);
        SqliteV3Codec            codec(ro.db, rv3::schema_data().configuration, false);
        SqliteLayoutSource       source(ro.db, 1);
        EmptySqliteV2ReadBackend v2_backend;
        SqliteMixedReader        reader(ro.db, v2_backend, codec, source);

        const auto run = reader.run(kOwner, "run-v1");
        ASSERT_TRUE(run.has_value());
        EXPECT_EQ(run->invocation().input.dump(), json({{"k", "v1"}}).dump());
        EXPECT_NO_THROW(reader.verify_stored_history(kOwner, "run-v1"));
    }

    // Case B: corrupt DB missing tables whose container_version=2 segment references a shared_blob fails closed.
    {
        TempDir        dir;
        const fs::path db_path = dir.path / "corrupt_v2_missing_tables.db";
        {
            SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
            const auto pub =
                make_run_first_pub(kOwner, "run-v2-blob", mv3::solo_budget(), make_large_object("ro-missing", 6000));
            ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub), ProgramTransitionPublishResult::Published);
        }
        {
            RawSqliteDb raw(db_path);
            exec_sql(raw.db,
                     "DROP INDEX IF EXISTS main.segment_blob_edge_blob_idx;"
                     "DROP TABLE main.segment_blob_edge;"
                     "DROP TABLE main.shared_blob;");
        }

        RawSqliteDb              ro(db_path, SQLITE_OPEN_READONLY);
        SqliteV3Codec            codec(ro.db, rv3::schema_data().configuration, false);
        SqliteLayoutSource       source(ro.db, 1);
        EmptySqliteV2ReadBackend v2_backend;
        SqliteMixedReader        reader(ro.db, v2_backend, codec, source);

        EXPECT_THROW((void)reader.run(kOwner, "run-v2-blob"), std::exception);
        EXPECT_THROW(reader.verify_stored_history(kOwner, "run-v2-blob"), std::exception);
    }
}

TEST(SqliteV3SharedBlob, Slice15V2ToV3ReencodeDedup) {
    TempDir           dir;
    const fs::path    db_path       = dir.path / "reencode_dedup.db";
    const json        large_payload      = make_large_object("reencode-shared", 6000, 'r');
    const std::string expected_canonical = detail::canonical_json_bytes(large_payload);

    {
        SQLiteProgramTransitionStore v2_store(db_path.string(), make_opts(2));
        for (const std::string& run_id : {"v2-r1", "v2-r2", "v2-r3"}) {
            const auto p1 = make_run_first_pub(kOwner, run_id, mv3::solo_budget(), large_payload, 10);
            ASSERT_EQ(v2_store.compare_publish_sync(kOwner, "", 1, p1), ProgramTransitionPublishResult::Published);
            const auto p2 = make_run_terminal_pub(p1, kOwner, large_payload, 20);
            ASSERT_EQ(v2_store.compare_publish_sync(kOwner, p1.journal_record.id, 1, p2),
                      ProgramTransitionPublishResult::Published);
        }
    }

    {
        SQLiteProgramTransitionStore v3_store(db_path.string(), make_opts(3));
        const auto                   res = v3_store.reencode_finished_legacy_sync(kOwner);
        EXPECT_EQ(res.status, ProgramTransitionLegacyReencodeStatus::Completed) << res.detail;
        EXPECT_EQ(res.reencoded_runs, 3U);

        sqlite3* db = SqliteStoreShadowAccess::database_handle(v3_store);
        EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.shared_blob;"), 1);
        EXPECT_GE(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge;"), 3);
    }

    SQLiteProgramTransitionStore reopened(db_path.string(), make_opts(3));
    for (const std::string& run_id : {"v2-r1", "v2-r2", "v2-r3"}) {
        const auto loaded = reopened.load_sync(kOwner, run_id);
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(detail::canonical_json_bytes(loaded->invocation().input), expected_canonical);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, run_id));
    }
}

TEST(SqliteV3SharedBlob, VerifyV3RunSharedBlobsPeersOnlyWithoutHeadRunRecord) {
    TempDir        dir;
    const fs::path db_path = dir.path / "peers_only.db";

    SQLiteProgramTransitionStore store(db_path.string(), make_opts(3));
    const auto                   parent = mv3::first_pub("par-1", mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);

    // Spawn child-c with a 6000B shared blob exclusively on child-c's Run stream (c_row carries no large payload).
    auto c_first = mv3::first_pub("child-c", mv3::child_grant(), 20, "par-1", 1);
    {
        auto data                       = mv3::copy_run_record_data(c_first.run_record);
        data.invocation.input           = make_large_object("child-run-only-blob", 6000, 'p');
        c_first.run_record              = ProgramRunRecord::create(std::move(data));
    }
    const auto c_row               = mv3::child_record("child-c", mv3::child_grant(), "par-1", 1, ProgramChildState::Dispatched);
    c_first.child_relations        = ProgramChildRelationPart{};
    c_first.child_relations->spawn = ProgramChildRelationSpawn{"par-1", 1, c_row};
    ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, c_first), ProgramTransitionPublishResult::Published);

    // Atomic child completion lets Relation(par-1) seq 2 reference Run(child-c)'s terminal_result via seg.peers.
    auto c_done                        = mv3::terminal_pub(c_first, 30);
    auto c_completed                   = c_row;
    c_completed.state                  = ProgramChildState::Completed;
    c_completed.terminal_result        = c_done.run_record.terminal_result();
    c_done.child_relations             = ProgramChildRelationPart{};
    c_done.child_relations->completion = ProgramChildRelationCompletion{"par-1", 1, std::nullopt, c_completed};
    ASSERT_EQ(store.compare_publish_sync(kOwner, c_first.journal_record.id, 1, c_done),
              ProgramTransitionPublishResult::Published);

    sqlite3* const     db = SqliteStoreShadowAccess::database_handle(store);
    SqliteV3Codec      codec(db, rv3::schema_data().configuration, false);
    SqliteLayoutSource source(db, 1);

    // Preconditions: Relation(par-1) has a non-empty peers link to Run(child-c), and the sole shared_blob belongs to
    // Run(child-c) (not Run(par-1) or Relation(par-1)).
    EXPECT_GE(query_i64(db, "SELECT COUNT(*) FROM main.relation_segment "
                            "WHERE owner_ordinal = 1 AND peers IS NOT NULL AND length(peers) > 0;"),
              1);
    const auto child_run_ord = source.find_run(1, "child-c");
    ASSERT_TRUE(child_run_ord.has_value());
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge WHERE owner_ordinal = 1;"), 1);
    EXPECT_EQ(query_i64(db, "SELECT COUNT(*) FROM main.segment_blob_edge "
                            "WHERE owner_ordinal = 1 AND src_stream_kind = 1 AND src_subject_ordinal = " +
                                std::to_string(*child_run_ord) + ";"),
              1);

    // Passing head_run_record == nullptr for "par-1" reaches Run(child-c) strictly via Relation(par-1)'s seg.peers.
    EXPECT_NO_THROW(mv3::verify_v3_run_shared_blobs(codec.env(false), source, kOwner, "par-1", nullptr));

    const auto bodies = query_blobs_by_owner(db, 1);
    ASSERT_EQ(bodies.size(), 1U);
    const std::string original_body = bodies[0];
    std::string       tampered_body = original_body;
    tampered_body.back() ^= 0x55;

    sqlite3_stmt* upd = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE main.shared_blob SET body = ?1 WHERE owner_ordinal = 1;", -1, &upd, nullptr),
              SQLITE_OK);
    sqlite3_bind_blob(upd, 1, tampered_body.data(), static_cast<int>(tampered_body.size()), SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(upd), SQLITE_DONE);
    sqlite3_finalize(upd);

    EXPECT_THROW(mv3::verify_v3_run_shared_blobs(codec.env(false), source, kOwner, "par-1", nullptr),
                 rv3::RecordV3Error);

    sqlite3_stmt* restore = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db, "UPDATE main.shared_blob SET body = ?1 WHERE owner_ordinal = 1;", -1, &restore,
                                 nullptr),
              SQLITE_OK);
    sqlite3_bind_blob(restore, 1, original_body.data(), static_cast<int>(original_body.size()), SQLITE_TRANSIENT);
    ASSERT_EQ(sqlite3_step(restore), SQLITE_DONE);
    sqlite3_finalize(restore);
    EXPECT_NO_THROW(mv3::verify_v3_run_shared_blobs(codec.env(false), source, kOwner, "par-1", nullptr));

    exec_sql(db, "DELETE FROM main.segment_blob_edge;");
    try {
        mv3::verify_v3_run_shared_blobs(codec.env(false), source, kOwner, "par-1", nullptr);
        FAIL() << "expected StoredSegmentCorrupt when peer segment_blob_edge is deleted";
    } catch (const mv3::StoredSegmentCorrupt& err) {
        EXPECT_EQ(err.reason(), mv3::CorruptReason::NoTableRow);
    }
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

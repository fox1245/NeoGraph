#include "fixtures/unique_temp_dir.h"
#include "fixtures/wal_sync_log.h"

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <filesystem>
#include <string>
#include <vector>

namespace {

using neograph::test::durability::EventLog;
using neograph::test::durability::WalSyncLog;

struct DbHandle {
    sqlite3* db = nullptr;
    ~DbHandle() {
        if (db) sqlite3_close(db);
    }
    void open(const std::filesystem::path& path) {
        ASSERT_EQ(sqlite3_open(path.string().c_str(), &db), SQLITE_OK)
            << (db ? sqlite3_errmsg(db) : "open failed");
        exec("PRAGMA busy_timeout=5000;");
    }
    void close() {
        if (db) {
            sqlite3_close(db);
            db = nullptr;
        }
    }
    void exec(const char* sql) {
        char* err = nullptr;
        const int rc = sqlite3_exec(db, sql, nullptr, nullptr, &err);
        std::string msg = err ? err : "";
        if (err) sqlite3_free(err);
        ASSERT_EQ(rc, SQLITE_OK) << sql << ": " << msg;
    }
    std::vector<int> query_ints(const char* sql) {
        sqlite3_stmt* stmt = nullptr;
        EXPECT_EQ(sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr), SQLITE_OK)
            << sqlite3_errmsg(db);
        std::vector<int> out;
        if (!stmt) return out;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            out.push_back(sqlite3_column_int(stmt, 0));
        }
        sqlite3_finalize(stmt);
        return out;
    }
    int query_single_int(const char* sql) {
        auto vals = query_ints(sql);
        EXPECT_EQ(vals.size(), 1U) << sql;
        return vals.empty() ? -1 : vals.front();
    }
};

}  // namespace

TEST(WalSyncLogSpike, SynchronousSwitchingNormalVsFullAndPrefixRecovery) {
    neograph::graph::test_support::UniqueTempDir temp_dir("d1_spike_switch");
    const auto db_path = temp_dir.path() / "switch.db";

    EventLog events;
    WalSyncLog sync_log(&events);
    sync_log.target(db_path);

    {
        DbHandle conn;
        conn.open(db_path);
        conn.exec("PRAGMA journal_mode=WAL;");
        conn.exec("PRAGMA synchronous=FULL;");
        conn.exec("PRAGMA wal_autocheckpoint=8192;");
        conn.exec("CREATE TABLE t(k INTEGER PRIMARY KEY);");
        conn.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(1); COMMIT;");

        // Switch to NORMAL between transactions on the same connection: commits must not sync -wal.
        sync_log.reset_counts();
        events.clear();
        conn.exec("PRAGMA synchronous=NORMAL;");
        for (int k = 2; k <= 5; ++k) {
            std::string sql = "BEGIN IMMEDIATE; INSERT INTO t VALUES(" + std::to_string(k) + "); COMMIT;";
            conn.exec(sql.c_str());
        }
        EXPECT_EQ(sync_log.wal_syncs(), 0U);
        EXPECT_GT(sync_log.unsynced_wal_ops(), 0U);

        // Switching back to FULL between transactions and committing syncs -wal and makes 2..5 durable.
        conn.exec("PRAGMA synchronous=FULL;");
        conn.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(6); COMMIT;");
        EXPECT_GE(sync_log.wal_syncs(), 1U);
        EXPECT_EQ(sync_log.unsynced_wal_ops(), 0U);

        // Now add unsynced NORMAL commits 7..9 and simulate power loss before conn closes.
        sync_log.reset_counts();
        conn.exec("PRAGMA synchronous=NORMAL;");
        for (int k = 7; k <= 9; ++k) {
            std::string sql = "BEGIN IMMEDIATE; INSERT INTO t VALUES(" + std::to_string(k) + "); COMMIT;";
            conn.exec(sql.c_str());
        }
        EXPECT_EQ(sync_log.wal_syncs(), 0U);
        EXPECT_GT(sync_log.unsynced_wal_ops(), 0U);

        sync_log.enter_power_loss();
        conn.close();
    }

    sync_log.lose_unsynced();

    {
        DbHandle reopened;
        reopened.open(db_path);
        reopened.exec("PRAGMA integrity_check;");
        const auto rows = reopened.query_ints("SELECT k FROM t ORDER BY k;");
        EXPECT_EQ(rows, (std::vector<int>{1, 2, 3, 4, 5, 6}));
        reopened.close();
    }
}

TEST(WalSyncLogSpike, BarrierCandidatesWithAndWithoutActiveReader) {
    // Compare candidate (a) PRAGMA user_version = same value under FULL
    // against candidate (b) sqlite3_wal_checkpoint_v2(PASSIVE) when an active reader
    // holds a WAL snapshot.
    {
        neograph::graph::test_support::UniqueTempDir temp_dir("d1_spike_cand_a");
        const auto db_path = temp_dir.path() / "cand_a.db";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        DbHandle writer, reader;
        writer.open(db_path);
        writer.exec("PRAGMA journal_mode=WAL;");
        writer.exec("PRAGMA synchronous=FULL;");
        writer.exec("PRAGMA wal_autocheckpoint=8192;");
        writer.exec("CREATE TABLE t(k INTEGER PRIMARY KEY);");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(1); COMMIT;");

        // Active reader pins WAL snapshot at k=1 (and if checkpointed up to k=1,
        // PASSIVE cannot advance backfill past the reader's mark).
        reader.open(db_path);
        reader.exec("BEGIN; SELECT COUNT(*) FROM t;");
        int pre_log = 0, pre_ckpt = 0;
        ASSERT_EQ(sqlite3_wal_checkpoint_v2(writer.db, "main", SQLITE_CHECKPOINT_PASSIVE, &pre_log, &pre_ckpt), SQLITE_OK);

        sync_log.reset_counts();
        writer.exec("PRAGMA synchronous=NORMAL;");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(2); COMMIT;");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(3); COMMIT;");
        EXPECT_EQ(sync_log.wal_syncs(), 0U);

        // Candidate (a): rewrite PRAGMA user_version under FULL.
        sync_log.reset_counts();
        writer.exec("PRAGMA synchronous=FULL;");
        const int uv = writer.query_single_int("PRAGMA user_version;");
        const std::string set_uv = "BEGIN IMMEDIATE; PRAGMA user_version=" + std::to_string(uv) + "; COMMIT;";
        writer.exec(set_uv.c_str());

        const auto uv_wal_syncs = sync_log.wal_syncs();
        const auto uv_main_syncs = sync_log.main_syncs();
        const auto uv_unsynced = sync_log.unsynced_wal_ops();
        std::cout << "[D1 Candidate A user_version=same under blocked reader] wal_syncs="
                  << uv_wal_syncs << " main_syncs=" << uv_main_syncs
                  << " unsynced_wal_ops=" << uv_unsynced << "\n";

        EXPECT_EQ(uv_wal_syncs, 1U) << "Candidate (a) must sync WAL even behind a blocked reader!";
        EXPECT_EQ(uv_main_syncs, 0U);
        EXPECT_EQ(uv_unsynced, 0U);

        sync_log.enter_power_loss();
        reader.close();
        writer.close();
        sync_log.lose_unsynced();

        DbHandle recovered;
        recovered.open(db_path);
        EXPECT_EQ(recovered.query_ints("SELECT k FROM t ORDER BY k;"), (std::vector<int>{1, 2, 3}));
        EXPECT_EQ(recovered.query_single_int("PRAGMA user_version;"), uv);
        recovered.close();
    }

    {
        neograph::graph::test_support::UniqueTempDir temp_dir("d1_spike_cand_b");
        const auto db_path = temp_dir.path() / "cand_b.db";
        EventLog events;
        WalSyncLog sync_log(&events);
        sync_log.target(db_path);

        DbHandle writer, reader;
        writer.open(db_path);
        writer.exec("PRAGMA journal_mode=WAL;");
        writer.exec("PRAGMA synchronous=FULL;");
        writer.exec("PRAGMA wal_autocheckpoint=8192;");
        writer.exec("CREATE TABLE t(k INTEGER PRIMARY KEY);");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(1); COMMIT;");

        reader.open(db_path);
        reader.exec("BEGIN; SELECT COUNT(*) FROM t;");
        // Checkpoint up to reader's mark so mxSafeFrame == nBackfill when new frames arrive:
        int pre_log = 0, pre_ckpt = 0;
        ASSERT_EQ(sqlite3_wal_checkpoint_v2(writer.db, "main", SQLITE_CHECKPOINT_PASSIVE, &pre_log, &pre_ckpt), SQLITE_OK);

        sync_log.reset_counts();
        writer.exec("PRAGMA synchronous=NORMAL;");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(2); COMMIT;");
        writer.exec("BEGIN IMMEDIATE; INSERT INTO t VALUES(3); COMMIT;");
        EXPECT_EQ(sync_log.wal_syncs(), 0U);

        sync_log.reset_counts();
        writer.exec("PRAGMA synchronous=FULL;");
        int wal_log = 0, wal_ckpt = 0;
        const int ck_rc = sqlite3_wal_checkpoint_v2(
            writer.db, "main", SQLITE_CHECKPOINT_PASSIVE, &wal_log, &wal_ckpt);
        EXPECT_EQ(ck_rc, SQLITE_OK);
        std::cout << "[D1 Candidate B PASSIVE under blocked reader] wal_syncs="
                  << sync_log.wal_syncs() << " main_syncs=" << sync_log.main_syncs()
                  << " log=" << wal_log << " ckpt=" << wal_ckpt
                  << " unsynced_wal_ops=" << sync_log.unsynced_wal_ops() << "\n";

        sync_log.enter_power_loss();
        reader.close();
        writer.close();
        sync_log.lose_unsynced();

        DbHandle recovered;
        recovered.open(db_path);
        const auto rows = recovered.query_ints("SELECT k FROM t ORDER BY k;");
        std::cout << "[D1 Candidate B recovered rows under blocked reader]=" << rows.size() << "\n";
        recovered.close();
    }
}

#include <neograph/program/sqlite_transition_store.h>

#include "memory_v3_codec.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "sha256.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "transition_validator.h"

#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view kOwner = "owner-a";

struct TempDir {
    fs::path path;

    TempDir() {
        static std::atomic<std::uint64_t> counter{0};
        const auto id = counter.fetch_add(1, std::memory_order_relaxed);
        const auto now =
            static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
        path = fs::temp_directory_path() /
               ("neograph-sqlite-v3-test-" + std::to_string(static_cast<unsigned long>(::getpid())) +
                "-" + std::to_string(now) + "-" + std::to_string(id));
        fs::create_directories(path);
    }

    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }

    TempDir(const TempDir&)            = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct RawSqliteDb {
    sqlite3* db = nullptr;

    explicit RawSqliteDb(const fs::path& file, int flags = SQLITE_OPEN_READWRITE) {
        if (sqlite3_open_v2(file.c_str(), &db, flags, nullptr) != SQLITE_OK) {
            const std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
            if (db) sqlite3_close(db);
            db = nullptr;
            throw std::runtime_error(msg);
        }
    }

    ~RawSqliteDb() {
        if (db) sqlite3_close(db);
    }

    RawSqliteDb(const RawSqliteDb&)            = delete;
    RawSqliteDb& operator=(const RawSqliteDb&) = delete;
};

void exec_sql(sqlite3* db, std::string_view sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, std::string(sql).c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        const std::string msg = error ? error : sqlite3_errmsg(db);
        sqlite3_free(error);
        throw std::runtime_error("exec_sql failed: " + msg);
    }
}

std::string col_bytes(sqlite3_stmt* stmt, int col) {
    const auto* ptr = static_cast<const char*>(sqlite3_column_blob(stmt, col));
    const int   sz  = sqlite3_column_bytes(stmt, col);
    return std::string(ptr ? ptr : "", sz > 0 ? static_cast<std::size_t>(sz) : 0U);
}

std::optional<std::string> col_opt_bytes(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return col_bytes(stmt, col);
}

std::optional<std::uint64_t> col_opt_u64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return static_cast<std::uint64_t>(sqlite3_column_int64(stmt, col));
}

std::optional<std::int64_t> col_opt_i64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return static_cast<std::int64_t>(sqlite3_column_int64(stmt, col));
}

std::string read_file_bytes(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("Failed to open file: " + file.string());
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::array<std::uint8_t, 32> hash_file_bytes(const fs::path& file) {
    return neograph::detail::sha256_digest(read_file_bytes(file));
}

std::uint32_t read_sqlite_file_change_counter(const fs::path& file) {
    const std::string bytes = read_file_bytes(file);
    if (bytes.size() < 100U ||
        std::string_view(bytes.data(), 16) != std::string_view("SQLite format 3\0", 16)) {
        throw std::runtime_error("Invalid SQLite header in " + file.string());
    }
    return (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[24])) << 24U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[25])) << 16U) |
           (static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[26])) << 8U) |
           static_cast<std::uint32_t>(static_cast<unsigned char>(bytes[27]));
}

std::uint64_t read_connection_data_version(sqlite3* db) {
    {
        sqlite3_stmt* touch = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT id FROM store_header;", -1, &touch, nullptr) !=
            SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        const int rc = sqlite3_step(touch);
        sqlite3_finalize(touch);
        if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    }
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, "PRAGMA data_version;", -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    if (sqlite3_step(stmt) != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("PRAGMA data_version returned no row");
    }
    const auto version = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return version;
}

bool table_exists_in_master(sqlite3* db, std::string_view name) {
    sqlite3_stmt* stmt = nullptr;
    constexpr std::string_view kSql =
        "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?1;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) !=
        SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, name.data(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    const bool found = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return found;
}

std::string table_create_sql(sqlite3* db, std::string_view name) {
    sqlite3_stmt* stmt = nullptr;
    constexpr std::string_view kSql =
        "SELECT sql FROM sqlite_master WHERE type = 'table' AND name = ?1;";
    if (sqlite3_prepare_v2(db, kSql.data(), static_cast<int>(kSql.size()), &stmt, nullptr) !=
        SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    sqlite3_bind_text(stmt, 1, name.data(), static_cast<int>(name.size()), SQLITE_TRANSIENT);
    std::string out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        out = col_bytes(stmt, 0);
    }
    sqlite3_finalize(stmt);
    return out;
}

struct TableSnapshot {
    std::size_t                  row_count = 0;
    std::array<std::uint8_t, 32> digest{};
    bool operator==(const TableSnapshot&) const = default;
};

void append_u64_le(std::string& dst, std::uint64_t val) {
    for (int i = 0; i < 8; ++i) {
        dst.push_back(static_cast<char>((val >> (8 * i)) & 0xFF));
    }
}

TableSnapshot snapshot_table_contents(sqlite3* db, std::string_view table_name) {
    const std::string sql = "SELECT * FROM \"" + std::string(table_name) + "\";";
    sqlite3_stmt*     stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) !=
        SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }

    const int                col_count = sqlite3_column_count(stmt);
    std::vector<std::string> encoded_rows;
    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            sqlite3_finalize(stmt);
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        std::string row;
        for (int c = 0; c < col_count; ++c) {
            const int t = sqlite3_column_type(stmt, c);
            row.push_back(static_cast<char>(t));
            switch (t) {
                case SQLITE_NULL:
                    break;
                case SQLITE_INTEGER:
                    append_u64_le(row, static_cast<std::uint64_t>(sqlite3_column_int64(stmt, c)));
                    break;
                case SQLITE_FLOAT: {
                    const double d = sqlite3_column_double(stmt, c);
                    std::uint64_t bits = 0;
                    static_assert(sizeof(bits) == sizeof(d));
                    std::copy_n(reinterpret_cast<const char*>(&d), sizeof(d),
                                reinterpret_cast<char*>(&bits));
                    append_u64_le(row, bits);
                    break;
                }
                case SQLITE_TEXT:
                case SQLITE_BLOB: {
                    const auto bytes = col_bytes(stmt, c);
                    append_u64_le(row, bytes.size());
                    row.append(bytes);
                    break;
                }
                default:
                    sqlite3_finalize(stmt);
                    throw std::runtime_error("Unexpected SQLite column type");
            }
        }
        encoded_rows.push_back(std::move(row));
    }
    sqlite3_finalize(stmt);

    std::sort(encoded_rows.begin(), encoded_rows.end());
    std::string combined;
    append_u64_le(combined, encoded_rows.size());
    for (const auto& row : encoded_rows) {
        append_u64_le(combined, row.size());
        combined.append(row);
    }
    return {encoded_rows.size(), neograph::detail::sha256_digest(combined)};
}

std::string digest_str(char c) { return "sha256:" + std::string(64, c); }

RunBudget parent_budget() { return {100000, 1000, 1000, 4, 100, 100, 4, 3, 8}; }
RunBudget child_grant() { return {100, 10, 10, 1, 10, 10, 2, 2, 3}; }

ProgramEvent make_event(const std::string& run_id, std::uint64_t sequence, ProgramEventKind kind,
                        ProgramEventPayload payload, std::int64_t time) {
    ProgramEvent value;
    value.sequence           = sequence;
    value.timestamp_ms       = time;
    value.run_id             = run_id;
    value.program_version_id = digest_str('1');
    value.bundle_id          = digest_str('2');
    value.operation_id       = "root";
    value.core_generation_id = digest_str('4');
    value.core_run_id        = program_root_core_thread_id(run_id, digest_str('4'));
    value.trace_id           = "trace-" + run_id;
    value.kind               = kind;
    value.payload            = std::move(payload);
    value.attempt            = 1;
    return ProgramEvent::create(std::move(value));
}

ProgramTransitionPublication first_pub(const std::string& run_id, const RunBudget& granted,
                                       std::int64_t time, const std::string& parent_id = {},
                                       std::uint32_t depth = 0) {
    auto journal = ProgramJournalRecord::create({{},
                                                 run_id,
                                                 digest_str('1'),
                                                 digest_str('2'),
                                                 1,
                                                 {"root", ContinuationState::Running, 1},
                                                 granted,
                                                 {},
                                                 std::nullopt,
                                                 time});
    RunInvocation invocation;
    invocation.owner_scope        = std::string(kOwner);
    invocation.agent_id           = "agent-a";
    invocation.program_version_id = digest_str('1');
    invocation.run_id             = run_id;
    invocation.parent_run_id      = parent_id;
    invocation.budget             = granted;
    invocation.input              = json{{"input", 1}};
    invocation.message_sequence   = 1;
    invocation.idempotency_key    = "idem-" + run_id;
    invocation.correlation_id     = "trace-" + run_id;

    ProgramRunRecordData data;
    data.owner_scope         = std::string(kOwner);
    data.run_id              = run_id;
    data.program_version_id  = digest_str('1');
    data.bundle_id           = digest_str('2');
    data.binding_fingerprint = digest_str('3');
    data.invocation          = std::move(invocation);
    data.child_depth         = depth;
    data.continuation        = journal.continuation;
    data.remaining_budget    = granted;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = time;
    data.updated_at_ms       = time;
    auto run                 = ProgramRunRecord::create(std::move(data));
    return {std::move(run),
            std::move(journal),
            {make_event(run_id, 1, ProgramEventKind::Started, ProgramStartedEvent{granted}, time)},
            {}};
}

ProgramTransitionPublication next_running_pub(const ProgramTransitionPublication& previous,
                                              std::int64_t                        time) {
    const auto& prev = previous.run_record;
    auto        journal = ProgramJournalRecord::create({previous.journal_record.id,
                                                 prev.run_id(),
                                                 digest_str('1'),
                                                 digest_str('2'),
                                                 previous.journal_record.sequence + 1,
                                                 prev.continuation(),
                                                 prev.remaining_budget(),
                                                 previous.journal_record.inflight_reservation,
                                                 previous.journal_record.core_checkpoint,
                                                 time});

    ProgramRunRecordData data;
    data.owner_scope         = prev.owner_scope();
    data.run_id              = prev.run_id();
    data.program_version_id  = prev.program_version_id();
    data.bundle_id           = prev.bundle_id();
    data.binding_fingerprint = prev.binding_fingerprint();
    data.invocation          = prev.invocation();
    data.child_depth         = prev.child_depth();
    data.continuation        = journal.continuation;
    data.remaining_budget    = prev.remaining_budget();
    data.journal_head        = journal.id;
    data.event_sequence      = prev.event_sequence();
    data.effect_sequence     = prev.effect_sequence();
    data.created_at_ms       = prev.created_at_ms();
    data.updated_at_ms       = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

// The pair a segment header gives: its codec profile id and its index in the restart frame. Expected values are
// written with this type (std::pair compares only equal types before libstdc++ 14) and with parentheses (a comma
// inside braces would split a test macro's argument).
using ProfileAndIndex = std::pair<std::uint64_t, std::uint64_t>;

ProfileAndIndex read_segment_profile_and_index(sqlite3*         db,
                                                                       std::string_view sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr) !=
        SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        throw std::runtime_error("Expected segment row for SQL: " + std::string(sql));
    }
    const auto hdr = record_v3::decode_segment_header(col_bytes(stmt, 0));
    sqlite3_finalize(stmt);
    return {hdr.profile_id, hdr.index_in_frame};
}

void attach_initial_lineage(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(),
        run.id(), run.journal_head(), std::nullopt, run.created_at_ms()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation,
        std::nullopt, run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

void attach_same_generation_lineage(ProgramTransitionPublication& publication,
                                    const ProgramRunLineage&      previous) {
    const auto& run = publication.run_record;
    publication.run_generation.reset();
    publication.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        previous.owner_scope(), previous.lineage_id(), previous.root_run_id(),
        previous.active_generation(), previous.active_generation_id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget,
        publication.journal_record.inflight_reservation, previous.id(), previous.created_at_ms(),
        run.updated_at_ms()});
}

ProgramTransitionPublication interrupted_effect_pub(const ProgramTransitionPublication& start) {
    const auto& prev = start.run_record;
    const auto  kept = prev.remaining_budget();

    ProgramPendingEffectData effect_data;
    effect_data.operation_id         = "root";
    effect_data.call_id              = "effect-call";
    effect_data.effect_id            = "effect-one";
    effect_data.result_schema        = {{"type", "object"}, {"additionalProperties", true}};
    effect_data.payload              = {{"kind", "publish"}};
    effect_data.expires_at_unix_ms   = 5000;
    effect_data.effect_mode          = EffectMode::Brokered;
    effect_data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    effect_data.core_node            = "main";
    effect_data.core_interrupt_value = {{"value", "effect"}};
    ProgramPendingEffect pending(std::move(effect_data));

    CoreCheckpointIdentity cp{"main", digest_str('4'),
                              program_root_core_thread_id(prev.run_id(), digest_str('4')),
                              "checkpoint-1", 1};
    auto journal = ProgramJournalRecord::create({start.journal_record.id,
                                                 prev.run_id(),
                                                 digest_str('1'),
                                                 digest_str('2'),
                                                 start.journal_record.sequence + 1,
                                                 {"root", ContinuationState::Interrupted, 1},
                                                 kept,
                                                 {},
                                                 cp,
                                                 20});

    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = prev.run_id();
    result_data.program_version_id = digest_str('1');
    result_data.bundle_id          = digest_str('2');
    result_data.attempt            = 1;
    result_data.output             = json::object();
    result_data.remaining_budget   = kept;
    result_data.checkpoint         = cp;
    result_data.interrupt          = ProgramInterrupt{"main", pending.core_interrupt_value(),
                                                      std::nullopt, pending};

    ProgramRunRecordData data;
    data.owner_scope         = prev.owner_scope();
    data.run_id              = prev.run_id();
    data.program_version_id  = prev.program_version_id();
    data.bundle_id           = prev.bundle_id();
    data.binding_fingerprint = prev.binding_fingerprint();
    data.invocation          = prev.invocation();
    data.child_depth         = prev.child_depth();
    data.continuation        = journal.continuation;
    data.remaining_budget    = prev.remaining_budget();
    data.exact_checkpoint    = cp;
    data.pending_effect      = pending;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = prev.event_sequence() + 1;
    data.effect_sequence     = prev.effect_sequence() + 1;
    data.created_at_ms       = prev.created_at_ms();
    data.updated_at_ms       = 20;

    auto pub = ProgramTransitionPublication{
        ProgramRunRecord::create(std::move(data)),
        journal,
        {make_event(prev.run_id(), prev.event_sequence() + 1, ProgramEventKind::Terminal,
                    ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, 20)},
        {{prev.effect_sequence() + 1, std::move(pending)}}};
    return pub;
}

ProgramChildRecord make_child_record(const std::string& id, const RunBudget& grant,
                                     const std::string& parent, std::uint32_t depth,
                                     ProgramChildState state) {
    return ProgramChildRecord{
        id, digest_str('7'), "link-receipt",
        ProgramPersistedInvocation{{{"child", true}}, grant, "trace-" + id, parent, depth}, state};
}

std::vector<std::set<std::string>> read_unique_indexes(sqlite3* db, std::string_view table_name) {
    std::vector<std::string> index_names;
    {
        const std::string sql = "PRAGMA index_list(\"" + std::string(table_name) + "\");";
        sqlite3_stmt*     stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) !=
            SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const int unique = sqlite3_column_int(stmt, 2);
            if (unique != 0) {
                index_names.push_back(col_bytes(stmt, 1));
            }
        }
        sqlite3_finalize(stmt);
    }

    std::vector<std::set<std::string>> result;
    for (const auto& idx_name : index_names) {
        const std::string sql = "PRAGMA index_info(\"" + idx_name + "\");";
        sqlite3_stmt*     stmt = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), static_cast<int>(sql.size()), &stmt, nullptr) !=
            SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
        std::set<std::string> cols;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            cols.insert(col_bytes(stmt, 2));
        }
        sqlite3_finalize(stmt);
        result.push_back(std::move(cols));
    }
    return result;
}

int trace_statement_count_cb(unsigned mask, void* ctx, void*, void* sql_ptr) {
    if ((mask & SQLITE_TRACE_STMT) != 0U) {
        const auto* sql = static_cast<const char*>(sql_ptr);
        if (sql && !(sql[0] == '-' && sql[1] == '-')) {
            ++(*static_cast<int*>(ctx));
        }
    }
    return 0;
}

void expect_sqlite_v3_throw(const std::function<void()>& fn, SqliteV3ErrorReason expected) {
    try {
        fn();
        FAIL() << "Expected SqliteV3Error(" << to_string(expected) << "), but no exception thrown";
    } catch (const SqliteV3Error& err) {
        EXPECT_EQ(err.reason(), expected) << "Message: " << err.what();
    }
}

TEST(SqliteV3StoreSchema, NewFileInitializesV3TablesHeaderProfilesAndVerifiesForeignKeys) {
    EXPECT_EQ(SQLiteProgramTransitionStore::default_write_format(),
              static_cast<std::int64_t>(record_v3::schema_data().configuration.write_format));
    EXPECT_EQ(SQLiteProgramTransitionStore::Options{}.write_format,
              SQLiteProgramTransitionStore::default_write_format());

    TempDir dir;
    const fs::path db_path = dir.path / "new-store.db";

    // Invalid Options::write_format values fail before touching disk.
    for (const std::int64_t invalid_fmt : {0, 1, 4, 99}) {
        SQLiteProgramTransitionStore::Options opts;
        opts.write_format = invalid_fmt;
        expect_sqlite_v3_throw(
            [&] { SQLiteProgramTransitionStore bad(db_path.string(), opts); },
            SqliteV3ErrorReason::InvalidWriteFormat);
        EXPECT_FALSE(fs::exists(db_path));
    }

    // Open a clean store and verify SQLite catalogue, PRAGMA foreign_keys, store_header, and codec_profile.
    {
        SQLiteProgramTransitionStore store(db_path.string());
        sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
        ASSERT_NE(db, nullptr);

        // PRAGMA foreign_keys reads back as 1 on the active connection.
        {
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db, "PRAGMA foreign_keys;", -1, &stmt, nullptr), SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(stmt, 0), 1);
            sqlite3_finalize(stmt);
        }

        // Excluded tables must not exist.
        for (const auto excluded : schema::kExcludedTables) {
            EXPECT_FALSE(table_exists_in_master(db, excluded)) << "Unexpected table " << excluded;
        }

        // All declared v3 tables exist with declared columns, PK, STRICT, WITHOUT ROWID, and FKs.
        for (const auto& tbl : schema::kTables) {
            ASSERT_TRUE(table_exists_in_master(db, tbl.name)) << "Missing table " << tbl.name;
            const std::string ddl = table_create_sql(db, tbl.name);
            EXPECT_EQ(ddl.find("WITHOUT ROWID") != std::string::npos, tbl.without_rowid) << ddl;
            EXPECT_EQ(ddl.find("STRICT") != std::string::npos, tbl.strict) << ddl;
            if (tbl.name == "owner" || tbl.name == "lineage" || tbl.name == "run") {
                EXPECT_EQ(ddl.find("AUTOINCREMENT"), std::string::npos) << ddl;
            }

            // Columns and primary key order.
            std::vector<std::string>                     actual_cols;
            std::vector<std::pair<int, std::string>>     pk_cols;
            {
                const std::string sql = "PRAGMA table_info(\"" + std::string(tbl.name) + "\");";
                sqlite3_stmt*     stmt = nullptr;
                ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    const std::string cname = col_bytes(stmt, 1);
                    const int         pk    = sqlite3_column_int(stmt, 5);
                    actual_cols.push_back(cname);
                    if (pk > 0) pk_cols.emplace_back(pk, cname);
                }
                sqlite3_finalize(stmt);
            }
            ASSERT_EQ(actual_cols.size(), tbl.columns.size()) << "Table " << tbl.name;
            for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
                EXPECT_EQ(actual_cols[i], tbl.columns[i]) << tbl.name << "[" << i << "]";
            }
            std::sort(pk_cols.begin(), pk_cols.end());
            ASSERT_EQ(pk_cols.size(), tbl.primary_key.size()) << "PK " << tbl.name;
            for (std::size_t i = 0; i < tbl.primary_key.size(); ++i) {
                EXPECT_EQ(pk_cols[i].second, tbl.primary_key[i]) << tbl.name << " pk[" << i << "]";
            }

            // Foreign keys.
            struct ActualFk {
                std::string                             table;
                std::vector<std::pair<int, std::string>> from_cols;
                std::vector<std::pair<int, std::string>> to_cols;
            };
            std::map<int, ActualFk> actual_fks;
            {
                const std::string sql = "PRAGMA foreign_key_list(\"" + std::string(tbl.name) + "\");";
                sqlite3_stmt*     stmt = nullptr;
                ASSERT_EQ(sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr), SQLITE_OK);
                while (sqlite3_step(stmt) == SQLITE_ROW) {
                    const int id  = sqlite3_column_int(stmt, 0);
                    const int seq = sqlite3_column_int(stmt, 1);
                    auto&     fk  = actual_fks[id];
                    fk.table      = col_bytes(stmt, 2);
                    fk.from_cols.emplace_back(seq, col_bytes(stmt, 3));
                    fk.to_cols.emplace_back(seq, col_bytes(stmt, 4));
                }
                sqlite3_finalize(stmt);
            }
            EXPECT_EQ(actual_fks.size(), tbl.foreign_keys.size()) << "FK count on " << tbl.name;
            for (const auto& expected_fk : tbl.foreign_keys) {
                bool matched = false;
                for (auto& [id, fk] : actual_fks) {
                    std::sort(fk.from_cols.begin(), fk.from_cols.end());
                    std::sort(fk.to_cols.begin(), fk.to_cols.end());
                    if (fk.table == expected_fk.ref_table &&
                        fk.from_cols.size() == expected_fk.columns.size() &&
                        fk.to_cols.size() == expected_fk.ref_columns.size()) {
                        bool same = true;
                        for (std::size_t i = 0; i < expected_fk.columns.size(); ++i) {
                            same = same && (fk.from_cols[i].second == expected_fk.columns[i]) &&
                                   (fk.to_cols[i].second == expected_fk.ref_columns[i]);
                        }
                        if (same) matched = true;
                    }
                }
                EXPECT_TRUE(matched) << "Missing expected FK on " << tbl.name << " -> "
                                     << expected_fk.ref_table;
            }
        }

        // Verify unique constraints declared in design 6.2 on ordinal tables.
        {
            const auto owner_idx = read_unique_indexes(db, "owner");
            EXPECT_NE(std::find(owner_idx.begin(), owner_idx.end(),
                                std::set<std::string>{"owner_scope"}),
                      owner_idx.end());

            const auto lineage_idx = read_unique_indexes(db, "lineage");
            EXPECT_NE(std::find(lineage_idx.begin(), lineage_idx.end(),
                                std::set<std::string>{"owner_ordinal", "lineage_id"}),
                      lineage_idx.end());
            EXPECT_NE(std::find(lineage_idx.begin(), lineage_idx.end(),
                                std::set<std::string>{"owner_ordinal", "ordinal"}),
                      lineage_idx.end());

            const auto run_idx = read_unique_indexes(db, "run");
            EXPECT_NE(std::find(run_idx.begin(), run_idx.end(),
                                std::set<std::string>{"owner_ordinal", "run_id"}),
                      run_idx.end());
            EXPECT_NE(std::find(run_idx.begin(), run_idx.end(),
                                std::set<std::string>{"owner_ordinal", "ordinal"}),
                      run_idx.end());
        }

        // Verify store_header row matches declared configuration/schema defaults.
        {
            sqlite3_stmt* stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db, schema::kSelectStoreHeaderSql.data(),
                                         static_cast<int>(schema::kSelectStoreHeaderSql.size()), &stmt,
                                         nullptr),
                      SQLITE_OK);
            ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
            EXPECT_EQ(sqlite3_column_int64(stmt, 0), schema::kStoreHeaderRowId);
            EXPECT_EQ(sqlite3_column_int64(stmt, 1), schema::kFormatVersion);
            EXPECT_EQ(sqlite3_column_int64(stmt, 2),
                      SQLiteProgramTransitionStore::default_write_format());
            EXPECT_EQ(sqlite3_column_int64(stmt, 3), schema::kMetadataVersion);
            EXPECT_EQ(sqlite3_step(stmt), SQLITE_DONE);
            sqlite3_finalize(stmt);
        }

        // Verify codec_profile rows match declared MemoryV3Codec profiles.
        {
            const memory_v3::MemoryV3Codec expected_codec;
            const auto                     expected_profiles = expected_codec.profiles().profiles();
            std::vector<record_v3::CodecProfile> actual_profiles;
            sqlite3_stmt*                        stmt = nullptr;
            ASSERT_EQ(sqlite3_prepare_v2(db, schema::kSelectCodecProfilesSql.data(),
                                         static_cast<int>(schema::kSelectCodecProfilesSql.size()),
                                         &stmt, nullptr),
                      SQLITE_OK);
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto pid = sqlite3_column_int64(stmt, 0);
                EXPECT_EQ(pid, static_cast<std::int64_t>(actual_profiles.size()));
                record_v3::CodecProfile p;
                p.container_version   = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 1));
                p.field_table_version = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 2));
                p.codec_id            = static_cast<std::uint64_t>(sqlite3_column_int64(stmt, 3));
                p.dictionary_id       = col_opt_u64(stmt, 4);
                p.window_log          = col_opt_u64(stmt, 5);
                p.level               = col_opt_i64(stmt, 6);
                p.restart_frame_k     = col_opt_u64(stmt, 7);
                actual_profiles.push_back(std::move(p));
            }
            sqlite3_finalize(stmt);
            ASSERT_EQ(actual_profiles.size(), expected_profiles.size());
            for (std::size_t i = 0; i < expected_profiles.size(); ++i) {
                EXPECT_EQ(actual_profiles[i], expected_profiles[i]);
            }
        }
    }

    // Tampered codec_profile is refused without modifying file bytes.
    {
        const fs::path tampered_path = dir.path / "tampered-profile.db";
        {
            SQLiteProgramTransitionStore init(
                tampered_path.string(),
                [] {
                    SQLiteProgramTransitionStore::Options opts;
                    opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
                    return opts;
                }());
        }
        {
            RawSqliteDb raw(tampered_path);
            exec_sql(raw.db,
                     "UPDATE codec_profile SET field_table_version = field_table_version + 100 "
                     "WHERE profile_id = 0;");
        }
        const auto before = hash_file_bytes(tampered_path);
        expect_sqlite_v3_throw(
            [&] {
                SQLiteProgramTransitionStore::Options opts;
                opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
                SQLiteProgramTransitionStore reopened(tampered_path.string(), opts);
            },
            SqliteV3ErrorReason::CodecProfileMismatch);
        EXPECT_EQ(hash_file_bytes(tampered_path), before);
    }
}

TEST(SqliteV3StoreSchema, RefusesConnectionWhenForeignKeysPragmaReadsBackOff) {
    TempDir dir;

    // 1. New file open must fail with ForeignKeysOff when the connection reads PRAGMA foreign_keys back as OFF.
    {
        const fs::path fk_new_path = dir.path / "fk-off-new.db";
        SqliteStoreShadowAccess::set_next_open_pragma_hook(fk_new_path.string(), [](sqlite3* db) {
            exec_sql(db, "PRAGMA foreign_keys = OFF;");
        });
        expect_sqlite_v3_throw([&] { SQLiteProgramTransitionStore blocked(fk_new_path.string()); },
                               SqliteV3ErrorReason::ForeignKeysOff);

        // One-shot hook is consumed; subsequent open succeeds cleanly.
        SQLiteProgramTransitionStore ok(fk_new_path.string());
    }

    // 2. Reopening an existing file with foreign_keys OFF must also refuse and leave file bytes unchanged.
    for (const auto mode : {SQLiteProgramTransitionStore::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::JournalMode::Wal}) {
        const fs::path db_path =
            dir.path / (mode == SQLiteProgramTransitionStore::JournalMode::Wal ? "fk-off-wal.db"
                                                                               : "fk-off-rb.db");
        SQLiteProgramTransitionStore::Options opts;
        opts.journal_mode = mode;
        {
            SQLiteProgramTransitionStore init(db_path.string(), opts);
        }
        const auto before_size   = fs::file_size(db_path);
        const auto before_digest = hash_file_bytes(db_path);

        SqliteStoreShadowAccess::set_next_open_pragma_hook(db_path.string(), [](sqlite3* db) {
            exec_sql(db, "PRAGMA foreign_keys = OFF;");
        });
        expect_sqlite_v3_throw([&] { SQLiteProgramTransitionStore blocked(db_path.string(), opts); },
                               SqliteV3ErrorReason::ForeignKeysOff);

        EXPECT_EQ(fs::file_size(db_path), before_size);
        EXPECT_EQ(hash_file_bytes(db_path), before_digest);
    }
}

TEST(SqliteV3StoreSchema, OpenExistingV2FilePreservesAllV2RowsAndHashes) {
    TempDir        dir;
    const fs::path db_path = dir.path / "v2-existing.db";

    auto pub1 = first_pub("run-v2-1", parent_budget(), 10);
    attach_initial_lineage(pub1);
    auto pub2 = interrupted_effect_pub(pub1);
    attach_same_generation_lineage(pub2, *pub1.run_lineage);
    auto child_pub = first_pub("run-v2-child", child_grant(), 30, "run-v2-1", 1);
    child_pub.child_relations        = ProgramChildRelationPart{};
    child_pub.child_relations->spawn = ProgramChildRelationSpawn{
        "run-v2-1", 1,
        make_child_record("run-v2-child", child_grant(), "run-v2-1", 1,
                          ProgramChildState::Dispatched)};

    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore store(db_path.string(), v2_opts);
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, pub1),
                  ProgramTransitionPublishResult::Published);
        const auto rel = store.insert_child_relation_sync(
            kOwner, "run-v2-1", 1,
            make_child_record("run-v2-standalone", child_grant(), "run-v2-1", 1,
                              ProgramChildState::Publishing));
        ASSERT_EQ(rel.status, ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.compare_publish_sync(kOwner, "", 1, child_pub),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, pub1.journal_record.id, 1, pub2),
                  ProgramTransitionPublishResult::Published);
    }

    // Strip the v3 tables so the file on disk holds strictly the legacy v2 schema and data.
    std::map<std::string, TableSnapshot> before_snapshots;
    {
        RawSqliteDb raw(db_path);
        exec_sql(raw.db, "PRAGMA foreign_keys = ON;");
        exec_sql(raw.db, "BEGIN IMMEDIATE;");
        for (auto it = schema::kTables.rbegin(); it != schema::kTables.rend(); ++it) {
            exec_sql(raw.db, "DROP TABLE IF EXISTS \"" + std::string(it->name) + "\";");
        }
        exec_sql(raw.db, "COMMIT;");

        for (const auto& tbl : schema::kTables) {
            ASSERT_FALSE(table_exists_in_master(raw.db, tbl.name));
        }
        for (const auto v2_name : schema::kLegacyV2Tables) {
            ASSERT_TRUE(table_exists_in_master(raw.db, v2_name)) << v2_name;
            before_snapshots.emplace(std::string(v2_name), snapshot_table_contents(raw.db, v2_name));
        }
    }

    ASSERT_GT(before_snapshots.at("program_transition_run_heads_v2").row_count, 0U);
    ASSERT_GT(before_snapshots.at("program_transition_event_log_v2").row_count, 0U);
    ASSERT_GT(before_snapshots.at("program_transition_effect_log_v2").row_count, 0U);
    ASSERT_GT(before_snapshots.at("program_run_lineage_heads_v1").row_count, 0U);
    ASSERT_GT(before_snapshots.at("program_child_relations_v1").row_count, 0U);

    // Reopen with the new store and verify existing reads + schema addition.
    {
        SQLiteProgramTransitionStore reopened(db_path.string());
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened);
        for (const auto& tbl : schema::kTables) {
            EXPECT_TRUE(table_exists_in_master(db, tbl.name)) << tbl.name;
        }

        const auto loaded_run = reopened.load_sync(kOwner, "run-v2-1");
        ASSERT_TRUE(loaded_run.has_value());
        EXPECT_EQ(loaded_run->id(), pub2.run_record.id());

        const auto latest_journal = reopened.latest_sync(kOwner, "run-v2-1");
        ASSERT_TRUE(latest_journal.has_value());
        EXPECT_EQ(latest_journal->id, pub2.journal_record.id);

        const auto events = reopened.load_events_sync(kOwner, "run-v2-1", 0);
        ASSERT_EQ(events.size(), 2U);

        const auto effects = reopened.load_effects_sync(kOwner, "run-v2-1", 0);
        ASSERT_EQ(effects.size(), 1U);
        EXPECT_EQ(effects[0].effect().effect_id(), "effect-one");

        const auto lineage = reopened.load_run_lineage_sync(kOwner, "run-v2-1");
        ASSERT_TRUE(lineage.has_value());
        EXPECT_EQ(lineage->id(), pub2.run_lineage->id());

        const auto children = reopened.load_child_relations_sync(kOwner, "run-v2-1", true);
        ASSERT_EQ(children.size(), 2U);
        EXPECT_EQ(children[0].child_run_id(), "run-v2-standalone");
        EXPECT_EQ(children[1].child_run_id(), "run-v2-child");
    }

    // Verify all v2 tables remain byte-for-byte / digest-for-digest identical after close.
    {
        RawSqliteDb raw(db_path);
        for (const auto v2_name : schema::kLegacyV2Tables) {
            const auto after = snapshot_table_contents(raw.db, v2_name);
            EXPECT_EQ(after.row_count, before_snapshots.at(std::string(v2_name)).row_count)
                << v2_name;
            EXPECT_EQ(after.digest, before_snapshots.at(std::string(v2_name)).digest) << v2_name;
        }
    }
}

TEST(SqliteV3StoreSchema, RejectsUnknownStoreHeaderVersionsAndLeavesFileUnchanged) {
    struct VersionMutation {
        std::string         sql;
        SqliteV3ErrorReason expected_reason;
    };
    const std::string hdr_where = " WHERE id = " + std::to_string(schema::kStoreHeaderRowId) + ";";
    const std::vector<VersionMutation> cases = {
        {"UPDATE store_header SET format_version = " +
             std::to_string(schema::kFormatVersion + 1) + hdr_where,
         SqliteV3ErrorReason::UnknownFormatVersion},
        {"UPDATE store_header SET format_version = " +
             std::to_string(schema::kFormatVersion - 1) + hdr_where,
         SqliteV3ErrorReason::UnknownFormatVersion},
        {"UPDATE store_header SET metadata_version = " +
             std::to_string(schema::kMetadataVersion + 1) + hdr_where,
         SqliteV3ErrorReason::UnknownMetadataVersion},
    };

    TempDir dir;
    int     idx = 0;
    for (const auto mode : {SQLiteProgramTransitionStore::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::JournalMode::Wal}) {
        for (const auto& c : cases) {
            const fs::path db_path = dir.path / ("unknown-hdr-" + std::to_string(idx++) + ".db");
            SQLiteProgramTransitionStore::Options opts;
            opts.journal_mode = mode;

            {
                SQLiteProgramTransitionStore init(db_path.string(), opts);
            }
            {
                RawSqliteDb raw(db_path);
                exec_sql(raw.db, c.sql);
            }

            const fs::path wal_path(db_path.string() + "-wal");
            const fs::path shm_path(db_path.string() + "-shm");
            const fs::path jrn_path(db_path.string() + "-journal");
            ASSERT_FALSE(fs::exists(wal_path));
            ASSERT_FALSE(fs::exists(shm_path));
            ASSERT_FALSE(fs::exists(jrn_path));

            const auto before_size   = fs::file_size(db_path);
            const auto before_digest = hash_file_bytes(db_path);

            expect_sqlite_v3_throw([&] { SQLiteProgramTransitionStore reopened(db_path.string(), opts); },
                                   c.expected_reason);

            EXPECT_EQ(fs::file_size(db_path), before_size);
            EXPECT_EQ(hash_file_bytes(db_path), before_digest);
            EXPECT_FALSE(fs::exists(wal_path));
            EXPECT_FALSE(fs::exists(shm_path));
            EXPECT_FALSE(fs::exists(jrn_path));
        }
    }
}

TEST(SqliteV3SegmentSource, BatchedFetchReturnsAskedOrderAndNulloptInOneStatement) {
    TempDir        dir;
    const fs::path db_path = dir.path / "segment-source.db";

    SQLiteProgramTransitionStore store(db_path.string());
    sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
    ASSERT_NE(db, nullptr);

    exec_sql(db, "INSERT INTO owner(ordinal, owner_scope) VALUES(1, 'owner-a'), (2, 'owner-b');");
    exec_sql(db,
             "INSERT INTO lineage(ordinal, owner_ordinal, lineage_id) "
             "VALUES(10, 1, 'lin-a'), (11, 2, 'lin-b');");
    exec_sql(db,
             "INSERT INTO run(ordinal, owner_ordinal, run_id, lineage_ordinal) "
             "VALUES(20, 1, 'run-parent', 10), (21, 1, 'run-child', 10), (22, 2, 'run-other', 11);");

    const std::string h_r1    = std::string("hdr-run-1\0x", 11);
    const std::string b_r1    = "body-run-1";
    const std::string h_r2    = "hdr-run-2";
    const std::string b_r2    = std::string("body\0run\0""2", 10);
    const std::string peers2  = std::string("peers\0r2", 8);
    const std::string h_l1    = "hdr-lin-1";
    const std::string b_l1    = "body-lin-1";
    const std::string peers_l = "lineage-peers";
    const std::string h_rel1  = "hdr-rel-1";
    const std::string b_rel1  = "body-rel-1";
    const std::string h_rel2  = "hdr-rel-2";
    const std::string b_rel2  = "body-rel-2";
    const std::string p_rel2  = "peers-rel-2";

    auto insert_seg = [&](std::string_view sql, std::int64_t owner_ord, std::int64_t subj_ord,
                          std::int64_t seq, std::optional<std::int64_t> extra_ord,
                          const std::string& header, const std::string& body,
                          const std::optional<std::string>& peers) {
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db, sql.data(), static_cast<int>(sql.size()), &stmt, nullptr),
                  SQLITE_OK);
        int p = 1;
        sqlite3_bind_int64(stmt, p++, owner_ord);
        sqlite3_bind_int64(stmt, p++, subj_ord);
        sqlite3_bind_int64(stmt, p++, seq);
        if (extra_ord) sqlite3_bind_int64(stmt, p++, *extra_ord);
        sqlite3_bind_blob(stmt, p++, header.data(), static_cast<int>(header.size()),
                          SQLITE_TRANSIENT);
        sqlite3_bind_blob(stmt, p++, body.data(), static_cast<int>(body.size()), SQLITE_TRANSIENT);
        if (peers) {
            sqlite3_bind_blob(stmt, p++, peers->data(), static_cast<int>(peers->size()),
                              SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_null(stmt, p++);
        }
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_DONE);
        sqlite3_finalize(stmt);
    };

    insert_seg(
        "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6);",
        1, 20, 1, std::nullopt, h_r1, b_r1, std::nullopt);
    insert_seg(
        "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6);",
        1, 20, 2, std::nullopt, h_r2, b_r2, peers2);
    // Same subject/seq under a different owner must stay invisible to owner 1.
    insert_seg(
        "INSERT INTO run_segment(owner_ordinal, run_ordinal, sequence, header, body, peers) "
        "VALUES(?1, ?2, ?3, ?4, ?5, ?6);",
        2, 22, 1, std::nullopt, "other-hdr", "other-body", std::nullopt);
    insert_seg(
        "INSERT INTO lineage_segment(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, "
        "header, body, peers) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        1, 10, 1, 1, h_l1, b_l1, peers_l);
    insert_seg(
        "INSERT INTO relation_segment(owner_ordinal, parent_run_ordinal, sequence, "
        "child_run_ordinal, header, body, peers) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        1, 20, 1, 21, h_rel1, b_rel1, std::nullopt);
    insert_seg(
        "INSERT INTO relation_segment(owner_ordinal, parent_run_ordinal, sequence, "
        "child_run_ordinal, header, body, peers) VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7);",
        1, 20, 2, 21, h_rel2, b_rel2, p_rel2);

    SqliteSegmentSource source(db, 1);

    int stmt_count = 0;
    sqlite3_trace_v2(db, SQLITE_TRACE_STMT, &trace_statement_count_cb, &stmt_count);
    struct TraceReset {
        sqlite3* db;
        ~TraceReset() { sqlite3_trace_v2(db, 0, nullptr, nullptr); }
    } trace_guard{db};

    EXPECT_TRUE(source.fetch({}).empty());
    EXPECT_EQ(stmt_count, 0);

    const std::vector<record_v3::SegmentKey> batch1 = {
        {record_v3::StreamKind::Run, 20, 99},
        {record_v3::StreamKind::Lineage, 10, 1},
        {record_v3::StreamKind::Relation, 20, 2},
        {record_v3::StreamKind::Run, 20, 2},
        {record_v3::StreamKind::Relation, 20, 99},
        {record_v3::StreamKind::Run, 20, 1},
        {record_v3::StreamKind::Run, 20, 1},
        {record_v3::StreamKind::Run, 22, 1},
        {record_v3::StreamKind::Run, std::numeric_limits<std::uint64_t>::max(), 1},
    };
    const auto ans1 = source.fetch(batch1);
    EXPECT_EQ(stmt_count, 1);
    ASSERT_EQ(ans1.size(), batch1.size());

    EXPECT_FALSE(ans1[0].has_value());

    ASSERT_TRUE(ans1[1].has_value());
    EXPECT_EQ(ans1[1]->key, batch1[1]);
    EXPECT_EQ(ans1[1]->segment.header, h_l1);
    EXPECT_EQ(ans1[1]->segment.body, b_l1);
    EXPECT_EQ(ans1[1]->peers, peers_l);

    ASSERT_TRUE(ans1[2].has_value());
    EXPECT_EQ(ans1[2]->key, batch1[2]);
    EXPECT_EQ(ans1[2]->segment.header, h_rel2);
    EXPECT_EQ(ans1[2]->segment.body, b_rel2);
    EXPECT_EQ(ans1[2]->peers, p_rel2);

    ASSERT_TRUE(ans1[3].has_value());
    EXPECT_EQ(ans1[3]->key, batch1[3]);
    EXPECT_EQ(ans1[3]->segment.header, h_r2);
    EXPECT_EQ(ans1[3]->segment.body, b_r2);
    EXPECT_EQ(ans1[3]->peers, peers2);

    EXPECT_FALSE(ans1[4].has_value());

    ASSERT_TRUE(ans1[5].has_value());
    EXPECT_EQ(ans1[5]->key, batch1[5]);
    EXPECT_EQ(ans1[5]->segment.header, h_r1);
    EXPECT_EQ(ans1[5]->segment.body, b_r1);
    EXPECT_FALSE(ans1[5]->peers.has_value());

    ASSERT_TRUE(ans1[6].has_value());
    EXPECT_EQ(ans1[6]->key, batch1[6]);
    EXPECT_EQ(ans1[6]->segment.header, h_r1);
    EXPECT_EQ(ans1[6]->segment.body, b_r1);
    EXPECT_FALSE(ans1[6]->peers.has_value());

    EXPECT_FALSE(ans1[7].has_value());
    EXPECT_FALSE(ans1[8].has_value());

    // Subsequent fetch reuses and resets statement properly in one statement.
    stmt_count = 0;
    const std::vector<record_v3::SegmentKey> batch2 = {
        {record_v3::StreamKind::Relation, 20, 1},
        {record_v3::StreamKind::Lineage, 999, 1},
    };
    const auto ans2 = source.fetch(batch2);
    EXPECT_EQ(stmt_count, 1);
    ASSERT_EQ(ans2.size(), batch2.size());
    ASSERT_TRUE(ans2[0].has_value());
    EXPECT_EQ(ans2[0]->key, batch2[0]);
    EXPECT_EQ(ans2[0]->segment.header, h_rel1);
    EXPECT_EQ(ans2[0]->segment.body, b_rel1);
    EXPECT_FALSE(ans2[0]->peers.has_value());
    EXPECT_FALSE(ans2[1].has_value());
}

TEST(SqliteV3StoreSchema, ReopeningWithAnotherDeclaredRestartFrameSizeRegistersNewProfileOnceReadsOldAndWritesNew) {
    TempDir        dir;
    const fs::path db_path = dir.path / "multi-profile-reopen.db";
    struct HookCleanup {
        std::string path;
        ~HookCleanup() { SqliteStoreShadowAccess::clear_open_hooks(path); }
    } hook_cleanup{db_path.string()};

    auto old1 = first_pub("run-old", parent_budget(), 10);
    attach_initial_lineage(old1);
    auto old2 = interrupted_effect_pub(old1);
    attach_same_generation_lineage(old2, *old1.run_lineage);

    std::vector<ProgramTransitionPublication> frame_steps;
    frame_steps.push_back(first_pub("run-frame", parent_budget(), 100));
    attach_initial_lineage(frame_steps.back());
    for (int i = 1; i < 9; ++i) {
        auto next = next_running_pub(frame_steps.back(), 100 + i * 10);
        attach_same_generation_lineage(next, *frame_steps.back().run_lineage);
        frame_steps.push_back(std::move(next));
    }

    SQLiteProgramTransitionStore::Options v3_rb_opts;
    v3_rb_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
    v3_rb_opts.write_format = 3;

    {
        SQLiteProgramTransitionStore store(db_path.string(), v3_rb_opts);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(store);
        ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, old1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.compare_publish_sync(kOwner, old1.journal_record.id, 1, old2),
                  ProgramTransitionPublishResult::Published);
        for (std::size_t i = 0; i < 8; ++i) {
            const std::string exp =
                (i == 0) ? std::string{} : frame_steps[i - 1].journal_record.id;
            ASSERT_EQ(store.compare_publish_sync(kOwner, exp, 1, frame_steps[i]),
                      ProgramTransitionPublishResult::Published);
        }

        const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(store);
        ASSERT_EQ(prof_state.profiles.size(), 1U);
        EXPECT_EQ(prof_state.profiles[0].restart_frame_k, std::optional<std::uint64_t>{8U});
        EXPECT_EQ(prof_state.write_profile_id, std::optional<std::uint64_t>{0U});
        EXPECT_EQ(snapshot_table_contents(db, "codec_profile").row_count, 1U);
        EXPECT_EQ(
            read_segment_profile_and_index(
                db, "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                    "WHERE r.run_id = 'run-old' AND s.sequence = 1;"),
            ProfileAndIndex(0U, 0U));
        EXPECT_EQ(
            read_segment_profile_and_index(
                db, "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                    "WHERE r.run_id = 'run-old' AND s.sequence = 2;"),
            ProfileAndIndex(0U, 1U));
        EXPECT_EQ(read_segment_profile_and_index(
                      db, "SELECT s.header FROM lineage_segment s JOIN lineage l ON l.ordinal = "
                          "s.lineage_ordinal WHERE l.lineage_id = '" +
                              old1.run_lineage->lineage_id() + "' AND s.sequence = 1;"),
                  ProfileAndIndex(0U, 0U));
    }

    auto new1 = first_pub("run-new", parent_budget(), 300);
    attach_initial_lineage(new1);
    auto new2 = next_running_pub(new1, 310);
    attach_same_generation_lineage(new2, *new1.run_lineage);
    auto new3 = next_running_pub(new2, 320);
    attach_same_generation_lineage(new3, *new2.run_lineage);

    TableSnapshot two_profiles;
    {
        SqliteStoreShadowAccess::set_next_open_configuration_hook(
            db_path.string(), [](record_v3::Configuration& cfg) { cfg.restart_frame_k = 2; });
        SQLiteProgramTransitionStore reopened(db_path.string(), v3_rb_opts);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened);

        const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(reopened);
        ASSERT_EQ(prof_state.profiles.size(), 2U);
        EXPECT_EQ(prof_state.profiles[0].restart_frame_k, std::optional<std::uint64_t>{8U});
        EXPECT_EQ(prof_state.profiles[1].restart_frame_k, std::optional<std::uint64_t>{2U});
        EXPECT_EQ(prof_state.write_profile_id, std::optional<std::uint64_t>{1U});
        two_profiles = snapshot_table_contents(db, "codec_profile");
        EXPECT_EQ(two_profiles.row_count, 2U);

        // Old segments written under profile 0 read cleanly under the reopened store.
        ASSERT_EQ(reopened.load_sync(kOwner, "run-old")->id(), old2.run_record.id());
        ASSERT_EQ(reopened.latest_sync(kOwner, "run-old")->id, old2.journal_record.id);
        EXPECT_EQ(reopened.load_events_sync(kOwner, "run-old", 0).size(), 2U);
        EXPECT_EQ(reopened.load_effects_sync(kOwner, "run-old", 0).size(), 1U);
        ASSERT_EQ(reopened.load_run_lineage_sync(kOwner, "run-old")->id(), old2.run_lineage->id());
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-old"));
        ASSERT_EQ(reopened.latest_sync(kOwner, "run-frame")->id,
                  frame_steps[7].journal_record.id);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-frame"));

        // New segments are written under profile 1 (k=2), including across frame boundaries.
        ASSERT_EQ(reopened.compare_publish_sync(kOwner, {}, 1, new1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(reopened.compare_publish_sync(kOwner, new1.journal_record.id, 1, new2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(reopened.compare_publish_sync(kOwner, new2.journal_record.id, 1, new3),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(reopened.compare_publish_sync(kOwner, frame_steps[7].journal_record.id, 1,
                                                frame_steps[8]),
                  ProgramTransitionPublishResult::Published);

        const std::array<std::uint64_t, 3> expected_k2_idx = {0ULL, 1ULL, 0ULL};
        for (std::size_t i = 0; i < 3; ++i) {
            const std::string seq_str = std::to_string(i + 1);
            EXPECT_EQ(read_segment_profile_and_index(
                          db, "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = "
                              "s.run_ordinal WHERE r.run_id = 'run-new' AND s.sequence = " +
                                  seq_str + ";"),
                      ProfileAndIndex(1U, expected_k2_idx[i]));
            EXPECT_EQ(
                read_segment_profile_and_index(
                    db, "SELECT s.header FROM lineage_segment s JOIN lineage l ON l.ordinal = "
                        "s.lineage_ordinal WHERE l.lineage_id = '" +
                            new1.run_lineage->lineage_id() + "' AND s.sequence = " + seq_str + ";"),
                ProfileAndIndex(1U, expected_k2_idx[i]));
        }
        EXPECT_EQ(read_segment_profile_and_index(
                      db, "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = "
                          "s.run_ordinal WHERE r.run_id = 'run-frame' AND s.sequence = 9;"),
                  ProfileAndIndex(1U, 0U));
        EXPECT_EQ(
            read_segment_profile_and_index(
                db, "SELECT s.header FROM run_segment s JOIN run r ON r.ordinal = s.run_ordinal "
                    "WHERE r.run_id = 'run-old' AND s.sequence = 1;"),
            ProfileAndIndex(0U, 0U));
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-old"));
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-frame"));
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-new"));
    }

    // Subsequent reopens with k=2 or default k=8 register nothing extra and still read both profiles.
    const std::vector<std::tuple<std::optional<std::uint64_t>, std::int64_t, std::uint64_t>>
        reopen_cases = {
            {2ULL, 3, 1ULL},
            {2ULL, 2, 1ULL},
            {std::nullopt, 3, 0ULL},
        };
    for (const auto& [k_override, fmt, expected_pid] : reopen_cases) {
        if (k_override.has_value()) {
            const std::uint64_t k_val = *k_override;
            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(),
                [k_val](record_v3::Configuration& cfg) { cfg.restart_frame_k = k_val; });
        }
        SQLiteProgramTransitionStore::Options opts = v3_rb_opts;
        opts.write_format                          = fmt;
        SQLiteProgramTransitionStore reopened(db_path.string(), opts);
        sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened);

        EXPECT_EQ(sqlite3_total_changes64(db), 0);
        EXPECT_EQ(snapshot_table_contents(db, "codec_profile"), two_profiles);
        const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(reopened);
        EXPECT_EQ(prof_state.profiles.size(), 2U);
        EXPECT_EQ(prof_state.write_profile_id, std::optional<std::uint64_t>{expected_pid});
        EXPECT_EQ(reopened.latest_sync(kOwner, "run-old")->id, old2.journal_record.id);
        EXPECT_EQ(reopened.latest_sync(kOwner, "run-frame")->id,
                  frame_steps[8].journal_record.id);
        EXPECT_EQ(reopened.latest_sync(kOwner, "run-new")->id, new3.journal_record.id);
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-old"));
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-frame"));
        EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-new"));
    }
}

TEST(SqliteV3StoreSchema, OpenRefusesStoredCodecProfilesRejectedByDeclaredRulesAndLeavesFileUnchanged) {
    struct BadProfileCase {
        std::string                   name;
        std::string                   sql;
        std::optional<std::uint64_t>  reopen_max_k;
    };
    const std::vector<BadProfileCase> cases = {
        {"undeclared-codec", "UPDATE codec_profile SET codec_id = 999 WHERE profile_id = 0;",
         std::nullopt},
        {"undeclared-container",
         "UPDATE codec_profile SET container_version = 99 WHERE profile_id = 0;", std::nullopt},
        {"undeclared-field-table",
         "UPDATE codec_profile SET field_table_version = 99 WHERE profile_id = 0;", std::nullopt},
        {"disallowed-window-log", "UPDATE codec_profile SET window_log = 10 WHERE profile_id = 0;",
         std::nullopt},
        {"missing-restart-k", "UPDATE codec_profile SET restart_frame_k = NULL WHERE profile_id = 0;",
         std::nullopt},
        {"duplicate-profile",
         "INSERT INTO codec_profile "
         "(profile_id, container_version, field_table_version, codec_id, dictionary_id, "
         "window_log, level, restart_frame_k) "
         "SELECT 1, container_version, field_table_version, codec_id, dictionary_id, "
         "window_log, level, restart_frame_k FROM codec_profile WHERE profile_id = 0;",
         std::nullopt},
        {"exceeds-max-k", {}, 4ULL},
    };

    TempDir dir;
    for (const auto& c : cases) {
        const fs::path db_path = dir.path / ("bad-profile-" + c.name + ".db");
        struct HookCleanup {
            std::string path;
            ~HookCleanup() { SqliteStoreShadowAccess::clear_open_hooks(path); }
        } hook_cleanup{db_path.string()};

        {
            SQLiteProgramTransitionStore::Options init_opts;
            init_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
            SQLiteProgramTransitionStore init(db_path.string(), init_opts);
        }
        if (!c.sql.empty()) {
            RawSqliteDb raw(db_path);
            exec_sql(raw.db, c.sql);
        }

        const fs::path wal_path(db_path.string() + "-wal");
        const fs::path shm_path(db_path.string() + "-shm");
        const fs::path jrn_path(db_path.string() + "-journal");
        ASSERT_FALSE(fs::exists(wal_path));
        ASSERT_FALSE(fs::exists(shm_path));
        ASSERT_FALSE(fs::exists(jrn_path));

        const auto before_size   = fs::file_size(db_path);
        const auto before_digest = hash_file_bytes(db_path);

        for (const auto mode : {SQLiteProgramTransitionStore::JournalMode::Rollback,
                                SQLiteProgramTransitionStore::JournalMode::Wal}) {
            for (const std::int64_t fmt : {std::int64_t{2}, std::int64_t{3}}) {
                if (c.reopen_max_k.has_value()) {
                    const std::uint64_t max_k = *c.reopen_max_k;
                    SqliteStoreShadowAccess::set_next_open_configuration_hook(
                        db_path.string(), [max_k](record_v3::Configuration& cfg) {
                            cfg.restart_frame_k             = 2;
                            cfg.decoder_max_restart_frame_k = max_k;
                        });
                }
                SQLiteProgramTransitionStore::Options opts;
                opts.journal_mode = mode;
                opts.write_format = fmt;
                expect_sqlite_v3_throw(
                    [&] { SQLiteProgramTransitionStore reopened(db_path.string(), opts); },
                    SqliteV3ErrorReason::CodecProfileMismatch);
                EXPECT_EQ(fs::file_size(db_path), before_size) << c.name;
                EXPECT_EQ(hash_file_bytes(db_path), before_digest) << c.name;
                EXPECT_FALSE(fs::exists(wal_path)) << c.name;
                EXPECT_FALSE(fs::exists(shm_path)) << c.name;
                EXPECT_FALSE(fs::exists(jrn_path)) << c.name;
            }
        }
    }
}

TEST(SqliteV3StoreSchema, ReopeningWithSameConfigurationRegistersNothing) {
    TempDir dir;
    for (const std::uint64_t target_k : {std::uint64_t{8}, std::uint64_t{4}}) {
        const fs::path db_path =
            dir.path / ("same-config-k" + std::to_string(target_k) + ".db");
        struct HookCleanup {
            std::string path;
            ~HookCleanup() { SqliteStoreShadowAccess::clear_open_hooks(path); }
        } hook_cleanup{db_path.string()};

        SQLiteProgramTransitionStore::Options base_opts;
        base_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
        base_opts.write_format = 3;

        TableSnapshot profile_snap;
        {
            if (target_k != 8U) {
                SqliteStoreShadowAccess::set_next_open_configuration_hook(
                    db_path.string(),
                    [target_k](record_v3::Configuration& cfg) { cfg.restart_frame_k = target_k; });
            }
            SQLiteProgramTransitionStore init(db_path.string(), base_opts);
            sqlite3*                     db = SqliteStoreShadowAccess::database_handle(init);
            profile_snap                    = snapshot_table_contents(db, "codec_profile");
            ASSERT_EQ(profile_snap.row_count, 1U);
        }

        const auto before_size   = fs::file_size(db_path);
        const auto before_digest = hash_file_bytes(db_path);

        for (int attempt = 0; attempt < 2; ++attempt) {
            for (const std::int64_t fmt : {std::int64_t{2}, std::int64_t{3}}) {
                {
                    if (target_k != 8U) {
                        SqliteStoreShadowAccess::set_next_open_configuration_hook(
                            db_path.string(), [target_k](record_v3::Configuration& cfg) {
                                cfg.restart_frame_k = target_k;
                            });
                    }
                    SQLiteProgramTransitionStore::Options opts = base_opts;
                    opts.write_format                          = fmt;
                    SQLiteProgramTransitionStore reopened(db_path.string(), opts);
                    sqlite3*                     db =
                        SqliteStoreShadowAccess::database_handle(reopened);

                    EXPECT_EQ(sqlite3_total_changes64(db), 0);
                    EXPECT_EQ(snapshot_table_contents(db, "codec_profile"), profile_snap);
                    const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(reopened);
                    EXPECT_EQ(prof_state.profiles.size(), 1U);
                    EXPECT_EQ(prof_state.profiles[0].restart_frame_k,
                              std::optional<std::uint64_t>{target_k});
                    EXPECT_EQ(prof_state.write_profile_id, std::optional<std::uint64_t>{0U});
                }
                EXPECT_EQ(fs::file_size(db_path), before_size);
                EXPECT_EQ(hash_file_bytes(db_path), before_digest);
            }
        }
    }
}

TEST(SqliteV3StoreSchema, OlderWriteFormatReopenWithAnotherRestartFrameSizeDoesNotWriteAndReadsStoredV3) {
    ASSERT_EQ(SQLiteProgramTransitionStore::default_write_format(), 3);
    TempDir dir;

    // 1. Opening an older-write-format store with another declared restart_frame_k registers
    //    nothing and does not write to the database file in either journal mode.
    for (const auto mode : {SQLiteProgramTransitionStore::JournalMode::Rollback,
                            SQLiteProgramTransitionStore::JournalMode::Wal}) {
        const fs::path db_path =
            dir.path / (mode == SQLiteProgramTransitionStore::JournalMode::Wal ? "old-fmt-wal.db"
                                                                               : "old-fmt-rb.db");
        struct HookCleanup {
            std::string path;
            ~HookCleanup() { SqliteStoreShadowAccess::clear_open_hooks(path); }
        } hook_cleanup{db_path.string()};

        SQLiteProgramTransitionStore::Options opts;
        opts.journal_mode = mode;
        opts.write_format = 2;

        {
            SQLiteProgramTransitionStore init(db_path.string(), opts);
        }

        std::uint32_t                before_change_counter = 0;
        std::uintmax_t               before_size           = 0;
        std::array<std::uint8_t, 32> before_digest{};
        if (mode == SQLiteProgramTransitionStore::JournalMode::Rollback) {
            before_change_counter = read_sqlite_file_change_counter(db_path);
            before_size           = fs::file_size(db_path);
            before_digest         = hash_file_bytes(db_path);
        }

        {
            RawSqliteDb observer(db_path);
            ASSERT_EQ(sqlite3_busy_timeout(observer.db, 30000), SQLITE_OK);
            const auto before_profiles = snapshot_table_contents(observer.db, "codec_profile");
            ASSERT_EQ(before_profiles.row_count, 1U);
            const auto before_data_version = read_connection_data_version(observer.db);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                db_path.string(), [](record_v3::Configuration& cfg) { cfg.restart_frame_k = 2; });
            {
                SQLiteProgramTransitionStore reopened(db_path.string(), opts);
                sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened);

                EXPECT_EQ(sqlite3_total_changes64(db), 0);
                EXPECT_EQ(snapshot_table_contents(db, "codec_profile"), before_profiles);
                const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(reopened);
                ASSERT_EQ(prof_state.profiles.size(), 1U);
                EXPECT_EQ(prof_state.profiles[0].restart_frame_k, std::optional<std::uint64_t>{8U});
                EXPECT_EQ(prof_state.write_profile_id, std::nullopt);
                EXPECT_EQ(read_connection_data_version(observer.db), before_data_version);
            }
            EXPECT_EQ(read_connection_data_version(observer.db), before_data_version);
            EXPECT_EQ(snapshot_table_contents(observer.db, "codec_profile"), before_profiles);
        }

        if (mode == SQLiteProgramTransitionStore::JournalMode::Rollback) {
            EXPECT_EQ(read_sqlite_file_change_counter(db_path), before_change_counter);
            EXPECT_EQ(fs::file_size(db_path), before_size);
            EXPECT_EQ(hash_file_bytes(db_path), before_digest);
        }
    }

    // 2. Reopening a database holding stored v3 segments under write_format 2 with another
    //    declared restart_frame_k writes nothing at open and reads stored v3 segments under
    //    their stored profiles.
    {
        const fs::path v3_db_path = dir.path / "old-fmt-reads-stored-v3.db";
        struct HookCleanup {
            std::string path;
            ~HookCleanup() { SqliteStoreShadowAccess::clear_open_hooks(path); }
        } hook_cleanup{v3_db_path.string()};

        auto old1 = first_pub("run-v3-stored", parent_budget(), 10);
        attach_initial_lineage(old1);
        auto old2 = interrupted_effect_pub(old1);
        attach_same_generation_lineage(old2, *old1.run_lineage);
        const auto child = make_child_record("child-v3", child_grant(), "run-v3-stored", 1,
                                             ProgramChildState::Publishing);

        {
            SQLiteProgramTransitionStore::Options v3_rb_opts;
            v3_rb_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
            v3_rb_opts.write_format = 3;
            SQLiteProgramTransitionStore writer(v3_db_path.string(), v3_rb_opts);
            ASSERT_EQ(writer.compare_publish_sync(kOwner, {}, 1, old1),
                      ProgramTransitionPublishResult::Published);
            ASSERT_EQ(writer.insert_child_relation_sync(kOwner, "run-v3-stored", 1, child).status,
                      ProgramChildRelationStatus::Applied);
            ASSERT_EQ(writer.compare_publish_sync(kOwner, old1.journal_record.id, 1, old2),
                      ProgramTransitionPublishResult::Published);
        }

        const auto before_change_counter = read_sqlite_file_change_counter(v3_db_path);
        const auto before_digest         = hash_file_bytes(v3_db_path);

        {
            RawSqliteDb observer(v3_db_path);
            ASSERT_EQ(sqlite3_busy_timeout(observer.db, 30000), SQLITE_OK);
            const auto before_profiles = snapshot_table_contents(observer.db, "codec_profile");
            ASSERT_EQ(before_profiles.row_count, 1U);
            const auto before_data_version = read_connection_data_version(observer.db);

            SqliteStoreShadowAccess::set_next_open_configuration_hook(
                v3_db_path.string(),
                [](record_v3::Configuration& cfg) { cfg.restart_frame_k = 4; });

            SQLiteProgramTransitionStore::Options v2_rb_opts;
            v2_rb_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
            v2_rb_opts.write_format = 2;
            SQLiteProgramTransitionStore reopened(v3_db_path.string(), v2_rb_opts);
            sqlite3*                     db = SqliteStoreShadowAccess::database_handle(reopened);

            EXPECT_EQ(sqlite3_total_changes64(db), 0);
            EXPECT_EQ(snapshot_table_contents(db, "codec_profile"), before_profiles);
            const auto prof_state = SqliteStoreShadowAccess::codec_profile_state(reopened);
            ASSERT_EQ(prof_state.profiles.size(), 1U);
            EXPECT_EQ(prof_state.profiles[0].restart_frame_k, std::optional<std::uint64_t>{8U});
            EXPECT_EQ(prof_state.write_profile_id, std::nullopt);
            EXPECT_EQ(read_connection_data_version(observer.db), before_data_version);

            ASSERT_EQ(reopened.load_sync(kOwner, "run-v3-stored")->id(), old2.run_record.id());
            ASSERT_EQ(reopened.latest_sync(kOwner, "run-v3-stored")->id, old2.journal_record.id);
            EXPECT_EQ(reopened.load_events_sync(kOwner, "run-v3-stored", 0).size(), 2U);
            EXPECT_EQ(reopened.load_effects_sync(kOwner, "run-v3-stored", 0).size(), 1U);
            ASSERT_EQ(reopened.load_run_lineage_sync(kOwner, "run-v3-stored")->id(),
                      old2.run_lineage->id());
            EXPECT_EQ(reopened.load_child_relations_sync(kOwner, "run-v3-stored", true).size(), 1U);
            EXPECT_NO_THROW(reopened.verify_stored_history_sync(kOwner, "run-v3-stored"));
            EXPECT_EQ(read_connection_data_version(observer.db), before_data_version);
        }

        EXPECT_EQ(read_sqlite_file_change_counter(v3_db_path), before_change_counter);
        EXPECT_EQ(hash_file_bytes(v3_db_path), before_digest);
    }
}

TEST(SqliteTransitionStoreWriteFormat, RefusesWriteFormatsBelowDeclaredMinimum) {
    const auto& bounds = record_v3::schema_data().configuration_bounds.write_format;
    const std::int64_t declared_min =
        bounds.min ? *bounds.min
                   : *std::min_element(bounds.allowed.begin(), bounds.allowed.end());

    TempDir        dir;
    const fs::path db_path = dir.path / "below-min-write-format.db";
    for (const std::int64_t bad_fmt :
         {declared_min - 1, declared_min - 2, std::numeric_limits<std::int64_t>::min()}) {
        SQLiteProgramTransitionStore::Options opts;
        opts.write_format = bad_fmt;
        expect_sqlite_v3_throw(
            [&] { SQLiteProgramTransitionStore bad(db_path.string(), opts); },
            SqliteV3ErrorReason::InvalidWriteFormat);
        EXPECT_FALSE(fs::exists(db_path));
    }
}

TEST(SqliteV3StoreSchema, ConcurrentWalSeedingRacePublishesOnceWithoutDualStreamCorruption) {
    TempDir        dir;
    const fs::path db_path = dir.path / "wal-seeding-race.db";

    auto base = first_pub("race-run", parent_budget(), 10);
    attach_initial_lineage(base);
    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Wal;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore v2_store(db_path.string(), v2_opts);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, base),
                  ProgramTransitionPublishResult::Published);
    }

    auto race_a = next_running_pub(base, 20);
    attach_same_generation_lineage(race_a, *base.run_lineage);
    auto race_b = next_running_pub(base, 21);
    attach_same_generation_lineage(race_b, *base.run_lineage);

    SQLiteProgramTransitionStore::Options v3_opts;
    v3_opts.journal_mode = SQLiteProgramTransitionStore::JournalMode::Wal;
    v3_opts.write_format = 3;
    SQLiteProgramTransitionStore store_a(db_path.string(), v3_opts);
    SQLiteProgramTransitionStore store_b(db_path.string(), v3_opts);

    std::mutex                             mu;
    std::condition_variable                cv;
    int                                    ready = 0;
    bool                                   go    = false;
    std::optional<ProgramTransitionPublishResult> res_a;
    std::optional<ProgramTransitionPublishResult> res_b;
    std::string                            err_a;
    std::string                            err_b;

    auto wait_barrier = [&] {
        std::unique_lock<std::mutex> lock(mu);
        ++ready;
        cv.notify_all();
        cv.wait(lock, [&] { return go; });
    };

    std::thread t_a([&] {
        wait_barrier();
        try {
            res_a = store_a.compare_publish_sync(kOwner, base.journal_record.id, 1, race_a);
        } catch (const std::exception& e) {
            err_a = e.what();
        }
    });
    std::thread t_b([&] {
        wait_barrier();
        try {
            res_b = store_b.compare_publish_sync(kOwner, base.journal_record.id, 1, race_b);
        } catch (const std::exception& e) {
            err_b = e.what();
        }
    });
    {
        std::unique_lock<std::mutex> lock(mu);
        cv.wait(lock, [&] { return ready == 2; });
        go = true;
        cv.notify_all();
    }
    t_a.join();
    t_b.join();

    ASSERT_TRUE(err_a.empty()) << err_a;
    ASSERT_TRUE(err_b.empty()) << err_b;
    ASSERT_TRUE(res_a.has_value() && res_b.has_value());
    const bool a_won = (*res_a == ProgramTransitionPublishResult::Published &&
                        *res_b == ProgramTransitionPublishResult::Conflict);
    const bool b_won = (*res_b == ProgramTransitionPublishResult::Published &&
                        *res_a == ProgramTransitionPublishResult::Conflict);
    EXPECT_TRUE(a_won || b_won) << "res_a=" << static_cast<int>(*res_a)
                                << " res_b=" << static_cast<int>(*res_b);

    const std::string expected_head = a_won ? race_a.journal_record.id : race_b.journal_record.id;
    const auto        latest        = store_a.latest_sync(kOwner, "race-run");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, expected_head);
    EXPECT_NO_THROW(store_a.verify_stored_history_sync(kOwner, "race-run"));
    EXPECT_NO_THROW(store_b.verify_stored_history_sync(kOwner, "race-run"));

    sqlite3* db = SqliteStoreShadowAccess::database_handle(store_a);
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(db,
                                 "SELECT rr.from_v2 FROM run_ref rr JOIN run r ON r.ordinal = rr.run_ordinal "
                                 "WHERE r.run_id = 'race-run';",
                                 -1, &stmt, nullptr),
              SQLITE_OK);
    ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
    EXPECT_EQ(sqlite3_column_int64(stmt, 0), 1);
    sqlite3_finalize(stmt);
}

TEST(SqliteV3StoreSchema, ReplacedParentCrossLayoutChildRelationInsertAndAdvance) {
    TempDir        dir;
    const fs::path db_path = dir.path / "replaced-parent-cross-layout.db";

    const json handoff{{"step", "sqlite-cross"}};
    auto       p1 = first_pub("sq-rep-p1", parent_budget(), 10);
    attach_initial_lineage(p1);
    auto p2     = next_running_pub(p1, 20);
    p2.commands = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest_str('2'), 1, JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), digest_str('8'),
        std::nullopt, std::nullopt, std::nullopt})};
    attach_same_generation_lineage(p2, *p1.run_lineage);
    const ProgramJavaScriptCommandJournalEntry ckpt_done(ProgramJavaScriptCommandJournalEntryData{
        2, digest_str('2'), 1, JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), digest_str('8'),
        json{{"status", "completed"},
             {"output", handoff},
             {"failure", nullptr},
             {"execution_trace", json::array()},
             {"usage",
              json{{"wall_time_ms", 0},
                   {"model_tokens", 0},
                   {"monetary_microunits", 0},
                   {"program_operations", 0},
                   {"core_steps", 0},
                   {"peak_concurrency", 0}}}},
        std::nullopt, std::nullopt});
    auto p3     = next_running_pub(p2, 25);
    p3.commands = {ckpt_done};
    attach_same_generation_lineage(p3, *p2.run_lineage);

    {
        SQLiteProgramTransitionStore::Options v2_opts;
        v2_opts.write_format = 2;
        SQLiteProgramTransitionStore v2_store(db_path.string(), v2_opts);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, {}, 1, p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, p1.journal_record.id, 1, p2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kOwner, p2.journal_record.id, 1, p3),
                  ProgramTransitionPublishResult::Published);
    }

    {
        SQLiteProgramTransitionStore::Options v3_opts;
        v3_opts.write_format = 3;
        SQLiteProgramTransitionStore v3_store(db_path.string(), v3_opts);
        const auto                     gen2_budget =
            program_replacement_remaining_budget(p3.run_record, *p3.run_lineage, 30);
        auto gen2 = first_pub("sq-rep-p2", gen2_budget, 30);
        {
            ProgramRunRecordData d;
            d.owner_scope            = gen2.run_record.owner_scope();
            d.run_id                 = gen2.run_record.run_id();
            d.logical_run_id         = "sq-rep-p1";
            d.program_version_id     = gen2.run_record.program_version_id();
            d.bundle_id              = gen2.run_record.bundle_id();
            d.binding_fingerprint    = gen2.run_record.binding_fingerprint();
            d.invocation             = gen2.run_record.invocation();
            d.invocation.input       = json{{"handoff", handoff}, {"previous_run_id", "sq-rep-p1"}};
            d.child_depth            = gen2.run_record.child_depth();
            d.continuation           = gen2.run_record.continuation();
            d.remaining_budget       = gen2.run_record.remaining_budget();
            d.journal_head           = gen2.run_record.journal_head();
            d.event_sequence         = gen2.run_record.event_sequence();
            d.effect_sequence        = gen2.run_record.effect_sequence();
            d.created_at_ms          = gen2.run_record.created_at_ms();
            d.updated_at_ms          = gen2.run_record.updated_at_ms();
            gen2.run_record          = ProgramRunRecord::create(std::move(d));
        }
        const auto& prev_lin = *p3.run_lineage;
        const auto& prev_gen = *p1.run_generation;
        const auto& src_run  = p3.run_record;
        const auto& tgt_run  = gen2.run_record;
        const auto  next_gen = prev_lin.active_generation() + 1;
        ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
            src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(), prev_lin.id(),
            src_run.run_id(), src_run.id(), src_run.journal_head(), src_run.program_version_id(),
            src_run.bundle_id(), ckpt_done.coordinate_id(), ckpt_done.id(),
            program_replacement_handoff_identity(handoff), next_gen, tgt_run.run_id(),
            tgt_run.program_version_id(), tgt_run.bundle_id(),
            program_replacement_input_identity(tgt_run.invocation().input),
            tgt_run.invocation().canonical_identity(), tgt_run.binding_fingerprint(), tgt_run.id(),
            gen2.journal_record.id});
        auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(),
            tgt_run.program_version_id(), tgt_run.bundle_id(), tgt_run.id(), gen2.journal_record.id,
            prev_gen.id(), tgt_run.created_at_ms(), tgt_run.child_depth(), std::move(rep)});
        gen2.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
            generation.id(), tgt_run.id(), gen2.journal_record.id, gen2.journal_record.remaining_budget,
            gen2.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
            tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
        gen2.run_generation = std::move(generation);

        ASSERT_EQ(v3_store.compare_publish_sync(kOwner, {}, 1, gen2), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v3_store.insert_child_relation_sync(
                      kOwner, "sq-rep-p1", 1,
                      make_child_record("sq-rep-kid-1", child_grant(), "sq-rep-p1", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v3_store.update_child_relation_sync(
                      kOwner, "sq-rep-p1", 1, std::nullopt,
                      make_child_record("sq-rep-kid-1", child_grant(), "sq-rep-p1", 1,
                                        ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);
    }

    SQLiteProgramTransitionStore::Options v3_opts;
    v3_opts.write_format = 3;
    SQLiteProgramTransitionStore reopened(db_path.string(), v3_opts);
    const auto kid = reopened.load_child_relation_sync(kOwner, "sq-rep-p1", "sq-rep-kid-1");
    ASSERT_TRUE(kid.has_value());
    EXPECT_EQ(kid->child().state, ProgramChildState::Dispatched);
}

}  // namespace
}  // namespace neograph::program::detail::sqlite_v3

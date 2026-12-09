#include "sqlite_v3_source.h"

#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "sqlite_statement_cache.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_writer.h"

#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3 {
namespace {

// A statement of the layout, taken from the connection's statement cache (prepared on the first use of its text).
class ScopedStmt final {
public:
    ScopedStmt(sqlite3* db, std::string_view sql) : db_(db), statement_(db, sql) {}

    ScopedStmt(const ScopedStmt&)            = delete;
    ScopedStmt& operator=(const ScopedStmt&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return statement_.get(); }

    [[nodiscard]] bool step_row() const {
        const int rc = sqlite3_step(statement_.get());
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

    void step_done() const {
        const int rc = sqlite3_step(statement_.get());
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }

private:
    sqlite3*        db_ = nullptr;
    PooledStatement statement_;
};

sqlite3_int64 to_i64(std::uint64_t value) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw SqliteV3Error(SqliteV3ErrorReason::IntegerOutOfRange,
                            "SQLite v3 integer exceeds signed 64-bit SQLite range");
    }
    return static_cast<sqlite3_int64>(value);
}

int to_bind_size(std::size_t size, std::string_view what) {
    if (size > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw SqliteV3Error(SqliteV3ErrorReason::BindLengthExceeded,
                            std::string(what) + " exceeds SQLite bind length limit");
    }
    return static_cast<int>(size);
}

std::uint64_t next_checked_ordinal(std::uint64_t base, std::size_t count, std::string_view space) {
    constexpr auto kMaxI64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (base > kMaxI64 || count > static_cast<std::size_t>(kMaxI64 - base)) {
        throw SqliteV3Error(SqliteV3ErrorReason::IntegerOutOfRange,
                            "SQLite v3 " + std::string(space) + " ordinal exceeds signed 64-bit SQLite range");
    }
    return base + static_cast<std::uint64_t>(count);
}

std::uint64_t read_u64(sqlite3_stmt* stmt, int col) {
    const sqlite3_int64 val = sqlite3_column_int64(stmt, col);
    if (val < 0) {
        throw std::runtime_error("SQLite returned negative value for unsigned integer column");
    }
    return static_cast<std::uint64_t>(val);
}

std::optional<std::uint64_t> read_opt_u64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        return std::nullopt;
    }
    return read_u64(stmt, col);
}

std::optional<std::uint64_t> read_next_ordinal_col(sqlite3_stmt* stmt, int col) {
    const auto v = read_opt_u64(stmt, col);
    return v ? std::optional<std::uint64_t>(*v + 1ULL) : std::nullopt;
}

std::string read_required_text(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        throw std::runtime_error("SQLite text column unexpectedly NULL");
    }
    const auto* bytes = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
    const int   size  = sqlite3_column_bytes(stmt, col);
    if ((!bytes && size != 0) || size < 0) {
        throw std::runtime_error("SQLite returned invalid text column");
    }
    return std::string(bytes ? bytes : "", static_cast<std::size_t>(size));
}

std::optional<std::string> read_opt_text(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        return std::nullopt;
    }
    return read_required_text(stmt, col);
}

void bind_i64(sqlite3* db, sqlite3_stmt* stmt, int idx, std::uint64_t value) {
    if (sqlite3_bind_int64(stmt, idx, to_i64(value)) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_i64_signed(sqlite3* db, sqlite3_stmt* stmt, int idx, std::int64_t value) {
    if (sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(value)) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_text(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view value) {
    const int   len = to_bind_size(value.size(), "text parameter");
    const char* ptr = value.empty() ? "" : value.data();
    if (sqlite3_bind_text(stmt, idx, ptr, len, SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view value) {
    const int   len = to_bind_size(value.size(), "blob parameter");
    const char* ptr = value.empty() ? "" : value.data();
    if (sqlite3_bind_blob(stmt, idx, ptr, len, SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

std::shared_ptr<const SqliteV3Statements> validated_sql(std::shared_ptr<const SqliteV3Statements> sql,
                                                        std::string_view                         caller) {
    if (sql == nullptr) {
        throw std::invalid_argument(std::string(caller) + " requires non-null SqliteV3Statements");
    }
    return sql;
}

void check_stream_kind(record_v3::StreamKind kind) {
    if (kind == record_v3::StreamKind::CoreThread) {
        throw std::invalid_argument("the v3 SQLite layout does not hold the Core thread streams");
    }
}

std::string_view first_sequence_sql(record_v3::StreamKind kind, const SqliteV3Statements& sql) {
    switch (kind) {
        case record_v3::StreamKind::Run:
            return sql.select_run_first_sequence;
        case record_v3::StreamKind::Lineage:
            return sql.select_lineage_first_sequence;
        case record_v3::StreamKind::Relation:
            return sql.select_relation_first_sequence;
        case record_v3::StreamKind::CoreThread:
            break;
    }
    check_stream_kind(kind);
    return {};
}

std::optional<std::uint64_t> owner_for_subject(const SqliteLayoutSource& source, record_v3::StreamKind kind,
                                               std::uint64_t subject) {
    switch (kind) {
        case record_v3::StreamKind::Run:
        case record_v3::StreamKind::Relation:
            return source.run_owner(subject);
        case record_v3::StreamKind::Lineage:
            return source.lineage_owner(subject);
        case record_v3::StreamKind::CoreThread:
            break;
    }
    check_stream_kind(kind);
    return std::nullopt;
}

class SqliteCapturedSegmentSource final : public record_v3::SegmentSource {
public:
    SqliteCapturedSegmentSource(sqlite3*                                   db,
                                std::shared_ptr<const SqliteV3Statements>  sql,
                                std::set<memory_v3::StreamId>              allowed,
                                std::set<record_v3::SegmentKey>            direct_keys,
                                std::atomic<std::uint64_t>*                fetched_segments,
                                std::atomic<std::uint64_t>*                fetched_frame_segments,
                                bool                                       count_frame_segments = true)
        : db_(db),
          sql_(validated_sql(std::move(sql), "SqliteCapturedSegmentSource")),
          allowed_(std::move(allowed)),
          direct_keys_(std::move(direct_keys)),
          fetched_segments_(fetched_segments),
          fetched_frame_segments_(fetched_frame_segments),
          count_frame_segments_(count_frame_segments) {}

    [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                      std::uint64_t           subject) const override {
        check_stream_kind(kind);
        const memory_v3::StreamId id{kind, subject};
        if (allowed_.count(id) == 0) {
            throw SqliteV3Error(
                SqliteV3ErrorReason::UncapturedSnapshotStream,
                "the snapshot did not capture the requested stream");
        }
        auto owner_it = owner_by_stream_.find(id);
        if (owner_it == owner_by_stream_.end()) {
            const SqliteLayoutSource layout(db_, 0, sql_);
            owner_it = owner_by_stream_.emplace(id, owner_for_subject(layout, kind, subject)).first;
        }
        if (!owner_it->second) {
            return 1;
        }
        return source_for_owner(*owner_it->second).stream_first_sequence(kind, subject);
    }

    std::vector<std::optional<record_v3::StoredSegment>> fetch(
        std::span<const record_v3::SegmentKey> keys) override {
        for (const record_v3::SegmentKey& key : keys) {
            check_stream_kind(key.kind);
            const memory_v3::StreamId id{key.kind, key.subject};
            if (allowed_.count(id) == 0) {
                throw SqliteV3Error(
                    SqliteV3ErrorReason::UncapturedSnapshotStream,
                    "the snapshot did not capture the requested stream");
            }
        }
        std::vector<std::optional<record_v3::StoredSegment>> out(keys.size());
        if (keys.empty()) {
            return out;
        }

        const SqliteLayoutSource                          layout(db_, 0, sql_);
        std::map<std::uint64_t, std::vector<std::size_t>> by_owner;
        for (std::size_t idx = 0; idx < keys.size(); ++idx) {
            const memory_v3::StreamId id{keys[idx].kind, keys[idx].subject};
            auto                      it = owner_by_stream_.find(id);
            if (it == owner_by_stream_.end()) {
                it = owner_by_stream_.emplace(id, owner_for_subject(layout, keys[idx].kind, keys[idx].subject)).first;
            }
            if (it->second) {
                by_owner[*it->second].push_back(idx);
            }
        }
        if (by_owner.empty()) {
            return out;
        }
        if (by_owner.size() == 1 && by_owner.begin()->second.size() == keys.size()) {
            out = source_for_owner(by_owner.begin()->first).fetch(keys);
        } else {
            for (const auto& [owner, indices] : by_owner) {
                std::vector<record_v3::SegmentKey> sub_keys;
                sub_keys.reserve(indices.size());
                for (const std::size_t idx : indices) {
                    sub_keys.push_back(keys[idx]);
                }
                auto sub_res = source_for_owner(owner).fetch(sub_keys);
                for (std::size_t i = 0; i < indices.size(); ++i) {
                    out[indices[i]] = std::move(sub_res[i]);
                }
            }
        }
        std::uint64_t present = 0;
        std::uint64_t frame   = 0;
        for (const auto& item : out) {
            if (!item.has_value()) {
                continue;
            }
            ++present;
            if (count_frame_segments_ && direct_keys_.count(item->key) == 0) {
                ++frame;
            }
        }
        if (fetched_segments_ != nullptr && present != 0) {
            fetched_segments_->fetch_add(present, std::memory_order_relaxed);
        }
        if (fetched_frame_segments_ != nullptr && frame != 0) {
            fetched_frame_segments_->fetch_add(frame, std::memory_order_relaxed);
        }
        return out;
    }

private:
    SqliteSegmentSource& source_for_owner(std::uint64_t owner) const {
        auto it = sources_by_owner_.find(owner);
        if (it == sources_by_owner_.end()) {
            it = sources_by_owner_.emplace(owner, std::make_unique<SqliteSegmentSource>(db_, to_i64(owner), sql_)).first;
        }
        return *it->second;
    }

    sqlite3*                                                           db_ = nullptr;
    std::shared_ptr<const SqliteV3Statements>                          sql_;
    std::set<memory_v3::StreamId>                                      allowed_;
    std::set<record_v3::SegmentKey>                                    direct_keys_;
    std::atomic<std::uint64_t>*                                        fetched_segments_       = nullptr;
    std::atomic<std::uint64_t>*                                        fetched_frame_segments_ = nullptr;
    bool                                                               count_frame_segments_   = true;
    mutable std::map<memory_v3::StreamId, std::optional<std::uint64_t>> owner_by_stream_;
    mutable std::map<std::uint64_t, std::unique_ptr<SqliteSegmentSource>> sources_by_owner_;
};

std::string read_required_blob(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) {
        throw std::runtime_error("SQLite segment column unexpectedly NULL");
    }
    const auto* bytes = static_cast<const char*>(sqlite3_column_blob(stmt, col));
    const int   size  = sqlite3_column_bytes(stmt, col);
    if ((!bytes && size != 0) || size < 0) {
        throw std::runtime_error("SQLite returned an invalid segment blob");
    }
    return std::string(bytes ? bytes : "", static_cast<std::size_t>(size));
}

}  // namespace

std::string_view to_string(SqliteV3ErrorReason reason) noexcept {
    switch (reason) {
        case SqliteV3ErrorReason::InvalidWriteFormat:
            return "InvalidWriteFormat";
        case SqliteV3ErrorReason::ForeignKeysOff:
            return "ForeignKeysOff";
        case SqliteV3ErrorReason::UnknownFormatVersion:
            return "UnknownFormatVersion";
        case SqliteV3ErrorReason::UnknownMetadataVersion:
            return "UnknownMetadataVersion";
        case SqliteV3ErrorReason::CorruptStoreHeader:
            return "CorruptStoreHeader";
        case SqliteV3ErrorReason::CodecProfileMismatch:
            return "CodecProfileMismatch";
        case SqliteV3ErrorReason::DualStreamLayout:
            return "DualStreamLayout";
        case SqliteV3ErrorReason::V3StreamUnderWriteFormat2:
            return "V3StreamUnderWriteFormat2";
        case SqliteV3ErrorReason::StageRefused:
            return "StageRefused";
        case SqliteV3ErrorReason::IntegerOutOfRange:
            return "IntegerOutOfRange";
        case SqliteV3ErrorReason::BindLengthExceeded:
            return "BindLengthExceeded";
        case SqliteV3ErrorReason::UncapturedSnapshotStream:
            return "UncapturedSnapshotStream";
        case SqliteV3ErrorReason::TransactionAlreadyActive:
            return "TransactionAlreadyActive";
        case SqliteV3ErrorReason::TransactionNotActive:
            return "TransactionNotActive";
        case SqliteV3ErrorReason::DataVersionUnavailable:
            return "DataVersionUnavailable";
        case SqliteV3ErrorReason::ReentrantStoreCall:
            return "ReentrantStoreCall";
    }
    return "Unknown";
}

SqliteSegmentSource::SqliteSegmentSource(sqlite3*                                  db,
                                         std::int64_t                              owner_ordinal,
                                         std::shared_ptr<const SqliteV3Statements> sql)
    : db_(db),
      owner_ordinal_(owner_ordinal),
      sql_(validated_sql(std::move(sql), "SqliteSegmentSource")) {
    if (!db_) {
        throw std::invalid_argument("SqliteSegmentSource requires a non-null SQLite handle");
    }
    // The statement is taken from the connection's cache for each fetch; preparing it here refuses a layout that lacks
    // the tables at construction, as before, and leaves it in the cache for the fetches.
    try {
        const PooledStatement probe(db_, sql_->fetch_segments);
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("SQLite prepare fetch segments failed: ") + error.what());
    }
}

SqliteSegmentSource::~SqliteSegmentSource() = default;

namespace {

std::string encode_segment_fetch_keys(std::span<const record_v3::SegmentKey> keys) {
    constexpr auto kMaxSqlInt =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

    std::string encoded;
    encoded.reserve(keys.size() * 24U);
    for (const auto& key : keys) {
        const auto* entry = record_v3::find_stream_kind(key.kind);
        if (!entry) {
            throw std::invalid_argument("Unknown record_v3::StreamKind in SqliteSegmentSource");
        }
        encoded.append(std::to_string(entry->code));
        encoded.push_back(':');
        if (key.subject > kMaxSqlInt || key.sequence > kMaxSqlInt) {
            encoded.append("-1:-1;");
        } else {
            encoded.append(std::to_string(key.subject));
            encoded.push_back(':');
            encoded.append(std::to_string(key.sequence));
            encoded.push_back(';');
        }
    }
    return encoded;
}

bool probe_v2_tables_empty(sqlite3* db, const SqliteV3Statements& sql) {
    const ScopedStmt stmt(db, sql.probe_v2_tables_empty);
    if (!stmt.step_row()) {
        return false;
    }
    return sqlite3_column_int64(stmt.get(), 0) != 0;
}

bool sqlite_table_exists(sqlite3* db, std::string_view table_name) {
    const ScopedStmt stmt(db, "SELECT 1 FROM main.sqlite_master WHERE type = 'table' AND name = ?1 LIMIT 1;");
    bind_text(db, stmt.get(), 1, table_name);
    return stmt.step_row();
}

void insert_codec_profile_row(sqlite3*                       db,
                              const SqliteV3Statements&      sql,
                              std::uint64_t                  profile_id,
                              const record_v3::CodecProfile& wp) {
    const ScopedStmt ins(db, sql.insert_codec_profile);
    const auto       bind_null = [&](int col) {
        if (sqlite3_bind_null(ins.get(), col) != SQLITE_OK) {
            throw std::runtime_error(sqlite3_errmsg(db));
        }
    };
    const auto bind_opt_u64 = [&](int col, const std::optional<std::uint64_t>& value) {
        if (value.has_value()) {
            bind_i64(db, ins.get(), col, *value);
        } else {
            bind_null(col);
        }
    };

    bind_i64(db, ins.get(), 1, profile_id);
    bind_i64(db, ins.get(), 2, wp.container_version);
    bind_i64(db, ins.get(), 3, wp.field_table_version);
    bind_i64(db, ins.get(), 4, wp.codec_id);
    bind_opt_u64(5, wp.dictionary_id);
    bind_opt_u64(6, wp.window_log);
    if (wp.level.has_value()) {
        bind_i64_signed(db, ins.get(), 7, *wp.level);
    } else {
        bind_null(7);
    }
    bind_opt_u64(8, wp.restart_frame_k);
    ins.step_done();
}

record_v3::CodecProfileTable read_codec_profile_table(sqlite3*                         db,
                                                      const SqliteV3Statements&        sql,
                                                      const record_v3::ContainerRules& rules) {
    const ScopedStmt prof_stmt(db, sql.select_codec_profiles);
    const auto       read_profile_opt_u64 = [&](int col) -> std::optional<std::uint64_t> {
        const int col_type = sqlite3_column_type(prof_stmt.get(), col);
        if (col_type == SQLITE_NULL) return std::nullopt;
        if (col_type != SQLITE_INTEGER) {
            throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                                "SQLite v3 codec_profile column has non-integer type");
        }
        const sqlite3_int64 value = sqlite3_column_int64(prof_stmt.get(), col);
        if (value < 0) {
            throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                                "SQLite v3 codec_profile unsigned column is negative");
        }
        return static_cast<std::uint64_t>(value);
    };
    const auto read_profile_opt_i64 = [&](int col) -> std::optional<std::int64_t> {
        const int col_type = sqlite3_column_type(prof_stmt.get(), col);
        if (col_type == SQLITE_NULL) return std::nullopt;
        if (col_type != SQLITE_INTEGER) {
            throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                                "SQLite v3 codec_profile level column has non-integer type");
        }
        return static_cast<std::int64_t>(sqlite3_column_int64(prof_stmt.get(), col));
    };

    std::vector<record_v3::CodecProfile> stored;
    while (prof_stmt.step_row()) {
        const auto pid_opt  = read_profile_opt_u64(0);
        const auto cver_opt = read_profile_opt_u64(1);
        const auto ft_opt   = read_profile_opt_u64(2);
        const auto cid_opt  = read_profile_opt_u64(3);
        if (!pid_opt || !cver_opt || !ft_opt || !cid_opt || *pid_opt != stored.size()) {
            throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                                "SQLite v3 codec_profile ids must be dense from 0");
        }
        record_v3::CodecProfile entry;
        entry.container_version   = *cver_opt;
        entry.field_table_version = *ft_opt;
        entry.codec_id            = *cid_opt;
        entry.dictionary_id       = read_profile_opt_u64(4);
        entry.window_log          = read_profile_opt_u64(5);
        entry.level               = read_profile_opt_i64(6);
        entry.restart_frame_k     = read_profile_opt_u64(7);
        stored.push_back(std::move(entry));
    }

    try {
        return record_v3::CodecProfileTable::restore(std::move(stored), rules);
    } catch (const record_v3::RecordV3Error& err) {
        throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                            std::string("SQLite v3 codec_profile validation failed: ") + err.what());
    }
}

void exec_sql(sqlite3* db, const std::string& sql) {
    char* error = nullptr;
    if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
        std::string message = "SQLite v3 statement execution failed";
        if (error != nullptr) {
            message += ": ";
            message += error;
            sqlite3_free(error);
        }
        throw std::runtime_error(std::move(message));
    }
}

}  // namespace

EmptyV2Cache::EmptyV2Cache(std::shared_ptr<const SqliteV3Statements> sql)
    : sql_(validated_sql(std::move(sql), "EmptyV2Cache")) {}

bool EmptyV2Cache::all_v2_tables_empty(sqlite3* db, std::optional<std::uint64_t> data_version) const {
    if (db == nullptr) {
        return false;
    }
    if (!sql_->legacy_v2_enabled) {
        return true;
    }
    if (!data_version.has_value()) {
        return false;
    }
    constexpr std::uint64_t kEphemeralBit = std::uint64_t{1} << 63;
    const bool              ephemeral     = (*data_version & kEphemeralBit) != 0;
    std::uint64_t           gen           = 0;
    {
        const std::lock_guard lock(mutex_);
        if (!ephemeral && active_v2_writes_ == 0 && *data_version >= min_valid_dv_ &&
            cached_dv_.has_value() && *cached_dv_ == *data_version) {
            return cached_empty_;
        }
        gen = generation_;
    }
    const bool empty = probe_v2_tables_empty(db, *sql_);
    if (ephemeral) {
        return empty;
    }
    const std::lock_guard lock(mutex_);
    if (active_v2_writes_ == 0 && generation_ == gen && *data_version >= min_valid_dv_ &&
        (!cached_dv_.has_value() || *data_version >= *cached_dv_)) {
        cached_dv_    = data_version;
        cached_empty_ = empty;
    }
    return empty;
}

void EmptyV2Cache::refresh(sqlite3* db, std::optional<std::uint64_t> known_data_version) const {
    if (!sql_->legacy_v2_enabled) {
        return;
    }
    if (db == nullptr) {
        const std::lock_guard lock(mutex_);
        cached_dv_.reset();
        cached_empty_ = false;
        ++generation_;
        return;
    }
    std::optional<std::uint64_t> dv = known_data_version;
    if (!dv.has_value()) {
        try {
            dv = SqliteLayoutSource(db, 0, sql_).data_version();
        } catch (const SqliteV3Error&) {
            const std::lock_guard lock(mutex_);
            cached_dv_.reset();
            cached_empty_ = false;
            ++generation_;
            return;
        }
    }
    if (!dv.has_value()) {
        const std::lock_guard lock(mutex_);
        cached_dv_.reset();
        cached_empty_ = false;
        ++generation_;
        return;
    }
    std::uint64_t gen = 0;
    {
        const std::lock_guard lock(mutex_);
        gen = generation_;
    }
    const bool empty = probe_v2_tables_empty(db, *sql_);
    const std::lock_guard lock(mutex_);
    if (active_v2_writes_ == 0 && generation_ == gen && *dv >= min_valid_dv_) {
        cached_dv_    = dv;
        cached_empty_ = empty;
        ++generation_;
    }
}

void EmptyV2Cache::warm_statement(sqlite3* db) const {
    if (db != nullptr && sql_->legacy_v2_enabled) {
        (void)probe_v2_tables_empty(db, *sql_);
    }
}

void EmptyV2Cache::begin_v2_write() noexcept {
    const std::lock_guard lock(mutex_);
    ++active_v2_writes_;
    ++generation_;
    cached_dv_.reset();
    cached_empty_ = false;
}

void EmptyV2Cache::end_v2_write() noexcept {
    const std::lock_guard lock(mutex_);
    if (active_v2_writes_ > 0) {
        --active_v2_writes_;
    }
    ++generation_;
    cached_dv_.reset();
    cached_empty_ = false;
}

void EmptyV2Cache::invalidate(std::uint64_t min_valid_dv) noexcept {
    const std::lock_guard lock(mutex_);
    ++generation_;
    cached_dv_.reset();
    cached_empty_ = false;
    if (min_valid_dv > min_valid_dv_) {
        min_valid_dv_ = min_valid_dv;
    }
}

std::vector<std::optional<record_v3::StoredSegment>> SqliteSegmentSource::fetch(
    std::span<const record_v3::SegmentKey> keys) {
    if (keys.empty()) return {};
    if (keys.size() == 1) {
        const record_v3::SegmentKey& key   = keys.front();
        const auto*                  entry = record_v3::find_stream_kind(key.kind);
        if (!entry) {
            throw std::invalid_argument("Unknown record_v3::StreamKind in SqliteSegmentSource");
        }
        constexpr auto kMaxSqlInt =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (key.kind == record_v3::StreamKind::CoreThread || key.subject > kMaxSqlInt ||
            key.sequence > kMaxSqlInt || key.sequence == 0) {
            return {std::nullopt};
        }
        std::string_view sql;
        switch (key.kind) {
            case record_v3::StreamKind::Run:
                sql = sql_->fetch_run_segment;
                break;
            case record_v3::StreamKind::Relation:
                sql = sql_->fetch_relation_segment;
                break;
            case record_v3::StreamKind::Lineage:
                sql = sql_->fetch_lineage_segment;
                break;
            case record_v3::StreamKind::CoreThread:
                return {std::nullopt};
        }
        const PooledStatement statement(db_, sql);
        sqlite3_stmt* const   stmt = statement.get();
        if (sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(owner_ordinal_)) != SQLITE_OK) {
            throw std::runtime_error(std::string("SQLite bind owner_ordinal failed: ") + sqlite3_errmsg(db_));
        }
        bind_i64(db_, stmt, 2, key.subject);
        bind_i64(db_, stmt, 3, key.sequence);
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) return {std::nullopt};
        if (rc != SQLITE_ROW) {
            throw std::runtime_error(std::string("SQLite step fetch segments failed: ") + sqlite3_errmsg(db_));
        }
        record_v3::StoredSegment stored;
        stored.key            = key;
        stored.segment.header = read_required_blob(stmt, 0);
        stored.segment.body   = read_required_blob(stmt, 1);
        if (sqlite3_column_type(stmt, 2) != SQLITE_NULL) {
            stored.peers = read_required_blob(stmt, 2);
        }
        return {std::move(stored)};
    }

    const std::string    encoded = encode_segment_fetch_keys(keys);
    const PooledStatement statement(db_, sql_->fetch_segments);
    sqlite3_stmt* const   stmt = statement.get();
    if (sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(owner_ordinal_)) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite bind owner_ordinal failed: ") +
                                 sqlite3_errmsg(db_));
    }
    const int encoded_len = to_bind_size(encoded.size(), "segment fetch key list");
    if (sqlite3_bind_text(stmt, 2, encoded.data(), encoded_len, SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite bind fetch key list failed: ") +
                                 sqlite3_errmsg(db_));
    }

    std::vector<std::optional<record_v3::StoredSegment>> result(keys.size());
    std::size_t                                          row_count = 0;

    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            throw std::runtime_error(std::string("SQLite step fetch segments failed: ") +
                                     sqlite3_errmsg(db_));
        }

        const sqlite3_int64 ord_i64 = sqlite3_column_int64(stmt, 0);
        if (ord_i64 < 0 || static_cast<std::uint64_t>(ord_i64) >= keys.size()) {
            throw std::runtime_error("SQLite fetch segments returned out-of-range ordinal");
        }
        const auto ord = static_cast<std::size_t>(ord_i64);
        ++row_count;

        if (sqlite3_column_type(stmt, 1) == SQLITE_NULL) {
            result[ord] = std::nullopt;
            continue;
        }

        const sqlite3_int64 kind_code = sqlite3_column_int64(stmt, 1);
        const sqlite3_int64 subject   = sqlite3_column_int64(stmt, 2);
        const sqlite3_int64 sequence  = sqlite3_column_int64(stmt, 3);
        if (kind_code < 0 || subject < 0 || sequence <= 0) {
            throw std::runtime_error("SQLite fetch segments returned corrupt key columns");
        }
        const auto* kind_entry =
            record_v3::find_stream_kind_code(static_cast<std::uint32_t>(kind_code));
        if (!kind_entry) {
            throw std::runtime_error("SQLite fetch segments returned unknown stream kind code");
        }

        record_v3::StoredSegment stored;
        stored.key = record_v3::SegmentKey{kind_entry->kind, static_cast<std::uint64_t>(subject),
                                           static_cast<std::uint64_t>(sequence)};
        stored.segment.header = read_required_blob(stmt, 4);
        stored.segment.body   = read_required_blob(stmt, 5);
        if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
            stored.peers = read_required_blob(stmt, 6);
        }
        result[ord] = std::move(stored);
    }

    if (row_count != keys.size()) {
        throw std::runtime_error("SQLite fetch segments returned unexpected row count");
    }
    return result;
}

std::uint64_t SqliteSegmentSource::stream_first_sequence(record_v3::StreamKind kind,
                                                         std::uint64_t           subject) const {
    check_stream_kind(kind);
    const memory_v3::StreamId id{kind, subject};
    if (const auto it = first_sequences_.find(id); it != first_sequences_.end()) {
        return it->second;
    }
    constexpr auto kMaxSqlInt =
        static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
    if (subject > kMaxSqlInt) {
        return 1;
    }
    const ScopedStmt stmt(db_, first_sequence_sql(kind, *sql_));
    if (sqlite3_bind_int64(stmt.get(), 1, static_cast<sqlite3_int64>(owner_ordinal_)) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite bind owner_ordinal failed: ") + sqlite3_errmsg(db_));
    }
    bind_i64(db_, stmt.get(), 2, subject);
    if (!stmt.step_row()) {
        return 1;
    }
    const auto first = read_opt_u64(stmt.get(), 0);
    if (!first || *first == 0) {
        return 1;
    }
    first_sequences_.emplace(id, *first);
    return *first;
}

SqliteColumnSegmentFetcher::SqliteColumnSegmentFetcher(sqlite3*                                  db,
                                                       std::int64_t                              owner_ordinal,
                                                       std::shared_ptr<const SqliteV3Statements> sql)
    : db_(db),
      owner_ordinal_(owner_ordinal),
      sql_(validated_sql(std::move(sql), "SqliteColumnSegmentFetcher")) {
    if (!db_) {
        throw std::invalid_argument("SqliteColumnSegmentFetcher requires a non-null SQLite handle");
    }
    try {
        const PooledStatement probe(db_, sql_->fetch_segment_rows);
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("SQLite prepare fetch segment rows failed: ") + error.what());
    }
}

SqliteColumnSegmentFetcher::~SqliteColumnSegmentFetcher() = default;

std::vector<std::optional<FetchedSegmentRow>> SqliteColumnSegmentFetcher::fetch(
    std::span<const record_v3::SegmentKey> keys) {
    if (keys.empty()) return {};
    if (keys.size() == 1) {
        const record_v3::SegmentKey& key   = keys.front();
        const auto*                  entry = record_v3::find_stream_kind(key.kind);
        if (!entry) {
            throw std::invalid_argument("Unknown record_v3::StreamKind in SqliteSegmentSource");
        }
        constexpr auto kMaxSqlInt =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        if (key.kind == record_v3::StreamKind::CoreThread || key.subject > kMaxSqlInt ||
            key.sequence > kMaxSqlInt || key.sequence == 0) {
            return {std::nullopt};
        }
        std::string_view sql;
        switch (key.kind) {
            case record_v3::StreamKind::Run:
                sql = sql_->fetch_col_run_segment;
                break;
            case record_v3::StreamKind::Lineage:
                sql = sql_->fetch_col_lineage_segment;
                break;
            case record_v3::StreamKind::Relation:
                sql = sql_->fetch_col_relation_segment;
                break;
            case record_v3::StreamKind::CoreThread:
                return {std::nullopt};
        }
        const PooledStatement statement(db_, sql);
        sqlite3_stmt* const   stmt = statement.get();
        if (sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(owner_ordinal_)) != SQLITE_OK) {
            throw std::runtime_error(std::string("SQLite bind owner_ordinal failed: ") + sqlite3_errmsg(db_));
        }
        bind_i64(db_, stmt, 2, key.subject);
        bind_i64(db_, stmt, 3, key.sequence);
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) return {std::nullopt};
        if (rc != SQLITE_ROW) {
            throw std::runtime_error(std::string("SQLite step fetch segment rows failed: ") + sqlite3_errmsg(db_));
        }
        FetchedSegmentRow row;
        row.stored.key            = key;
        row.stored.segment.header = read_required_blob(stmt, 0);
        row.stored.segment.body   = read_required_blob(stmt, 1);
        if (sqlite3_column_type(stmt, 2) != SQLITE_NULL) {
            row.stored.peers = read_required_blob(stmt, 2);
        }
        if (key.kind == record_v3::StreamKind::Lineage) {
            row.columns.generation_ordinal = read_opt_u64(stmt, 3);
        } else if (key.kind == record_v3::StreamKind::Relation) {
            row.columns.child_run_ordinal = read_opt_u64(stmt, 3);
            row.child_run_id              = read_opt_text(stmt, 4);
            row.has_child_row             = sqlite3_column_int64(stmt, 5) != 0;
        }
        return {std::move(row)};
    }

    const std::string    encoded = encode_segment_fetch_keys(keys);
    const PooledStatement statement(db_, sql_->fetch_segment_rows);
    sqlite3_stmt* const   stmt = statement.get();
    if (sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(owner_ordinal_)) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite bind owner_ordinal failed: ") + sqlite3_errmsg(db_));
    }
    const int encoded_len = to_bind_size(encoded.size(), "segment fetch key list");
    if (sqlite3_bind_text(stmt, 2, encoded.data(), encoded_len, SQLITE_TRANSIENT) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite bind fetch key list failed: ") + sqlite3_errmsg(db_));
    }

    std::vector<std::optional<FetchedSegmentRow>> result(keys.size());
    std::size_t                                   row_count = 0;

    while (true) {
        const int rc = sqlite3_step(stmt);
        if (rc == SQLITE_DONE) break;
        if (rc != SQLITE_ROW) {
            throw std::runtime_error(std::string("SQLite step fetch segment rows failed: ") + sqlite3_errmsg(db_));
        }

        const sqlite3_int64 ord_i64 = sqlite3_column_int64(stmt, 0);
        if (ord_i64 < 0 || static_cast<std::uint64_t>(ord_i64) >= keys.size()) {
            throw std::runtime_error("SQLite fetch segment rows returned out-of-range ordinal");
        }
        const auto ord = static_cast<std::size_t>(ord_i64);
        ++row_count;

        if (sqlite3_column_type(stmt, 1) == SQLITE_NULL) {
            result[ord] = std::nullopt;
            continue;
        }

        const sqlite3_int64 kind_code = sqlite3_column_int64(stmt, 1);
        const sqlite3_int64 subject   = sqlite3_column_int64(stmt, 2);
        const sqlite3_int64 sequence  = sqlite3_column_int64(stmt, 3);
        if (kind_code < 0 || subject < 0 || sequence <= 0) {
            throw std::runtime_error("SQLite fetch segment rows returned corrupt key columns");
        }
        const auto* kind_entry = record_v3::find_stream_kind_code(static_cast<std::uint32_t>(kind_code));
        if (!kind_entry) {
            throw std::runtime_error("SQLite fetch segment rows returned unknown stream kind code");
        }

        FetchedSegmentRow row;
        row.stored.key = record_v3::SegmentKey{kind_entry->kind, static_cast<std::uint64_t>(subject),
                                               static_cast<std::uint64_t>(sequence)};
        row.stored.segment.header = read_required_blob(stmt, 4);
        row.stored.segment.body   = read_required_blob(stmt, 5);
        if (sqlite3_column_type(stmt, 6) != SQLITE_NULL) {
            row.stored.peers = read_required_blob(stmt, 6);
        }
        row.columns.child_run_ordinal  = read_opt_u64(stmt, 7);
        row.columns.generation_ordinal = read_opt_u64(stmt, 8);
        row.child_run_id               = read_opt_text(stmt, 9);
        row.has_child_row              = sqlite3_column_int64(stmt, 10) != 0;
        result[ord]                    = std::move(row);
    }

    if (row_count != keys.size()) {
        throw std::runtime_error("SQLite fetch segment rows returned unexpected row count");
    }
    return result;
}

namespace {

std::optional<std::uint64_t> query_opt_u64(sqlite3* db, std::string_view sql, std::uint64_t param1) {
    const ScopedStmt stmt(db, sql);
    bind_i64(db, stmt.get(), 1, param1);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_opt_u64(stmt.get(), 0);
}

std::optional<std::string> query_opt_text(sqlite3* db, std::string_view sql, std::uint64_t param1) {
    const ScopedStmt stmt(db, sql);
    bind_i64(db, stmt.get(), 1, param1);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_opt_text(stmt.get(), 0);
}

memory_v3::RunRef read_run_ref_cols(sqlite3_stmt* stmt, int base) {
    memory_v3::RunRef ref;
    ref.sequence                = read_u64(stmt, base + 0);
    ref.fence                   = read_u64(stmt, base + 1);
    ref.head_id                 = read_required_text(stmt, base + 2);
    ref.lease_id                = read_opt_text(stmt, base + 3);
    ref.lease_segment_sequence  = read_opt_u64(stmt, base + 4);
    ref.latest_command_sequence = read_opt_u64(stmt, base + 5);
    ref.from_v2                 = sqlite3_column_int64(stmt, base + 6) != 0;
    return ref;
}

template <class Ref>
Ref read_simple_ref_cols(sqlite3_stmt* stmt, int base) {
    Ref ref;
    ref.sequence = read_u64(stmt, base + 0);
    ref.head_id  = read_required_text(stmt, base + 1);
    ref.from_v2  = sqlite3_column_int64(stmt, base + 2) != 0;
    return ref;
}

std::optional<std::uint64_t> query_opt_u64(sqlite3* db, std::string_view sql, std::uint64_t param1,
                                           std::string_view param2) {
    const ScopedStmt stmt(db, sql);
    bind_i64(db, stmt.get(), 1, param1);
    bind_text(db, stmt.get(), 2, param2);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_opt_u64(stmt.get(), 0);
}

std::optional<std::uint64_t> query_digest_segment(sqlite3* db, std::string_view sql, std::uint64_t owner,
                                                  std::uint64_t run, std::string_view digest) {
    const ScopedStmt stmt(db, sql);
    bind_i64(db, stmt.get(), 1, owner);
    bind_i64(db, stmt.get(), 2, run);
    bind_blob(db, stmt.get(), 3, digest);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_u64(stmt.get(), 0);
}

std::string_view segment_meta_sql(record_v3::StreamKind kind, const SqliteV3Statements& sql) {
    switch (kind) {
        case record_v3::StreamKind::Run:
            return sql.select_run_segment_meta;
        case record_v3::StreamKind::Lineage:
            return sql.select_lineage_segment_meta;
        case record_v3::StreamKind::Relation:
            return sql.select_relation_segment_meta;
        case record_v3::StreamKind::CoreThread:
            break;
    }
    check_stream_kind(kind);
    return {};
}

template <class Map, class Key>
void stage_unique_row(Map& rows, std::optional<memory_v3::IndexKind>& duplicate, memory_v3::IndexKind kind, Key key,
                      std::uint64_t value) {
    if (!rows.emplace(std::move(key), value).second && !duplicate) {
        duplicate = kind;
    }
}

template <class Move, class Next>
void stage_ref_move(std::vector<Move>& moves, std::uint64_t subject, std::optional<memory_v3::RefTuple> expected,
                    Next next, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    for (const Move& existing : moves) {
        if (existing.subject == subject) {
            throw std::invalid_argument("a ref takes one move per stage");
        }
    }
    moves.push_back(Move{subject, std::move(expected), std::move(next)});
}

void stage_ref_read(std::vector<memory_v3::V3ReadRef>& reads, record_v3::StreamKind kind, std::uint64_t subject,
                    std::optional<memory_v3::RefTuple> expected, bool has_fence) {
    if (expected && expected->fence.has_value() != has_fence) {
        throw std::invalid_argument(has_fence ? "a run ref's expected tuple has a fence" : "only a run ref has a fence");
    }
    reads.push_back(memory_v3::V3ReadRef{kind, subject, std::move(expected)});
}

}  // namespace

SqliteLayoutSource::SqliteLayoutSource(sqlite3*                                  db,
                                       std::uint64_t                             layout_serial,
                                       std::shared_ptr<const SqliteV3Statements> sql)
    : db_(db),
      layout_serial_(layout_serial),
      sql_(validated_sql(std::move(sql), "SqliteLayoutSource")) {
    if (db_ == nullptr) {
        throw std::invalid_argument("null sqlite3 database handle");
    }
}

SqliteLayoutSource::~SqliteLayoutSource() = default;

void SqliteLayoutSource::set_ref_read_observer(RefReadObserver observer) {
    std::lock_guard lock(observer_mutex_);
    ref_read_observer_ = std::move(observer);
}

void SqliteLayoutSource::clear_ref_read_observer() noexcept {
    std::lock_guard lock(observer_mutex_);
    ref_read_observer_ = nullptr;
}

bool SqliteLayoutSource::set_ref_read_observer_enabled(bool enabled) noexcept {
    std::lock_guard lock(observer_mutex_);
    const bool      prev = observer_enabled_;
    observer_enabled_    = enabled;
    return prev;
}

void SqliteLayoutSource::set_data_version_transform(DataVersionTransform transform) {
    std::lock_guard lock(observer_mutex_);
    data_version_transform_ = std::move(transform);
}

std::uint64_t SqliteLayoutSource::fetched_segment_count() const noexcept {
    return fetched_segments_.load(std::memory_order_relaxed);
}

std::uint64_t SqliteLayoutSource::fetched_frame_segment_count() const noexcept {
    return fetched_frame_segments_.load(std::memory_order_relaxed);
}

void SqliteLayoutSource::record_segment_fetch(bool is_frame_segment) const noexcept {
    fetched_segments_.fetch_add(1, std::memory_order_relaxed);
    if (is_frame_segment) {
        fetched_frame_segments_.fetch_add(1, std::memory_order_relaxed);
    }
}

void SqliteLayoutSource::reset_segment_fetch_stats() noexcept {
    fetched_segments_.store(0, std::memory_order_relaxed);
    fetched_frame_segments_.store(0, std::memory_order_relaxed);
}

void SqliteLayoutSource::set_data_version_unavailable(bool unavailable) noexcept {
    data_version_unavailable_.store(unavailable, std::memory_order_relaxed);
}

bool SqliteLayoutSource::data_version_unavailable() const noexcept {
    return data_version_unavailable_.load(std::memory_order_relaxed);
}

bool SqliteLayoutSource::has_active_ref_read_observer() const noexcept {
    std::lock_guard lock(observer_mutex_);
    return observer_enabled_ && static_cast<bool>(ref_read_observer_);
}

void SqliteLayoutSource::emit_ref_read(RefReadObservation observation) const {
    RefReadObserver observer;
    {
        std::lock_guard lock(observer_mutex_);
        if (!observer_enabled_ || !ref_read_observer_) {
            return;
        }
        observer = ref_read_observer_;
    }
    observation.in_transaction = (sqlite3_get_autocommit(db_) == 0);
    observer(observation);
}

SqliteLayoutSource::LineageByIdRead SqliteLayoutSource::read_lineage_by_id(std::string_view owner_scope,
                                                                           std::string_view lineage_id) const {
    LineageByIdRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_lineage_by_id);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, lineage_id);
        if (stmt.step_row()) {
            result.owner_ordinal = read_opt_u64(stmt.get(), 0);
            result.ordinal       = read_opt_u64(stmt.get(), 1);
            if (read_opt_u64(stmt.get(), 2)) {
                result.ref = read_simple_ref_cols<memory_v3::LineageRef>(stmt.get(), 2);
            }
            const auto gen_ord = read_opt_u64(stmt.get(), 5);
            const auto run_ord = read_opt_u64(stmt.get(), 6);
            const auto run_seq = read_opt_u64(stmt.get(), 7);
            if (gen_ord && run_ord && run_seq && result.ref) {
                result.head_generation_ordinal = gen_ord;
                result.head_generation_locator =
                    memory_v3::GenerationLocator{result.ref->sequence, *run_ord, *run_seq};
            }
            result.next_owner_ordinal   = read_next_ordinal_col(stmt.get(), 8);
            result.next_lineage_ordinal = read_next_ordinal_col(stmt.get(), 9);
            result.first_sequence       = read_opt_u64(stmt.get(), 10);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Lineage,
            std::string(owner_scope),
            std::string(lineage_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

SqliteLayoutSource::RunByIdRead SqliteLayoutSource::read_run_by_id(std::string_view owner_scope,
                                                                   std::string_view run_id) const {
    RunByIdRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_run_by_id);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, run_id);
        if (stmt.step_row()) {
            result.owner_ordinal   = read_opt_u64(stmt.get(), 0);
            result.ordinal         = read_opt_u64(stmt.get(), 1);
            result.lineage_ordinal = read_opt_u64(stmt.get(), 2);
            result.lineage_id      = read_opt_text(stmt.get(), 3);
            if (read_opt_u64(stmt.get(), 4)) {
                result.ref = read_run_ref_cols(stmt.get(), 4);
            }
            result.next_owner_ordinal = read_next_ordinal_col(stmt.get(), 11);
            result.next_run_ordinal   = read_next_ordinal_col(stmt.get(), 12);
            result.first_sequence     = read_opt_u64(stmt.get(), 13);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Run,
            std::string(owner_scope),
            std::string(run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            result.ref ? std::optional<std::uint64_t>(result.ref->fence) : std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

SqliteLayoutSource::RelationByIdRead SqliteLayoutSource::read_relation_by_id(std::string_view owner_scope,
                                                                             std::string_view parent_run_id) const {
    RelationByIdRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_relation_by_id);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, parent_run_id);
        if (stmt.step_row()) {
            result.owner_ordinal      = read_opt_u64(stmt.get(), 0);
            result.parent_run_ordinal = read_opt_u64(stmt.get(), 1);
            if (read_opt_u64(stmt.get(), 2)) {
                result.ref = read_simple_ref_cols<memory_v3::RelationRef>(stmt.get(), 2);
            }
            result.next_owner_ordinal = read_next_ordinal_col(stmt.get(), 5);
            result.next_run_ordinal   = read_next_ordinal_col(stmt.get(), 6);
            result.first_sequence     = read_opt_u64(stmt.get(), 7);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationParent,
            std::string(owner_scope),
            std::string(parent_run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

SqliteLayoutSource::ChildByIdsRead SqliteLayoutSource::read_child_by_ids(std::string_view owner_scope,
                                                                         std::string_view parent_run_id,
                                                                         std::string_view child_run_id) const {
    ChildByIdsRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_child_by_ids);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, parent_run_id);
        bind_text(db_, stmt.get(), 3, child_run_id);
        if (stmt.step_row()) {
            result.owner_ordinal      = read_opt_u64(stmt.get(), 0);
            result.parent_run_ordinal = read_opt_u64(stmt.get(), 1);
            result.child_run_ordinal  = read_opt_u64(stmt.get(), 2);
            result.child_segment      = read_opt_u64(stmt.get(), 3);
            result.next_owner_ordinal = read_next_ordinal_col(stmt.get(), 4);
            result.next_run_ordinal   = read_next_ordinal_col(stmt.get(), 5);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationRow,
            std::string(owner_scope),
            std::string(parent_run_id),
            std::string(child_run_id),
            result.child_segment,
            std::nullopt,
            {},
            false,
        });
    }
    return result;
}

std::optional<std::uint64_t> SqliteLayoutSource::read_child_segment_by_ids(std::string_view owner_scope,
                                                                           std::string_view parent_run_id,
                                                                           std::string_view child_run_id) const {
    return read_child_by_ids(owner_scope, parent_run_id, child_run_id).child_segment;
}

SqliteLayoutSource::RoutedRunHeadRead SqliteLayoutSource::read_routed_run_head(std::string_view owner_scope,
                                                                               std::string_view run_id) const {
    RoutedRunHeadRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_routed_run_head);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, run_id);
        if (stmt.step_row()) {
            result.has_v2          = sqlite3_column_int64(stmt.get(), 0) != 0;
            result.owner_ordinal   = read_opt_u64(stmt.get(), 1);
            result.run_ordinal     = read_opt_u64(stmt.get(), 2);
            result.lineage_ordinal = read_opt_u64(stmt.get(), 3);
            result.lineage_id      = read_opt_text(stmt.get(), 4);
            if (read_opt_u64(stmt.get(), 5)) {
                result.ref = read_run_ref_cols(stmt.get(), 5);
            }
            if (read_opt_u64(stmt.get(), 12)) {
                result.lineage_ref = read_simple_ref_cols<memory_v3::LineageRef>(stmt.get(), 12);
            }
            const auto gen_ord     = read_opt_u64(stmt.get(), 15);
            const auto lin_seg_seq = read_opt_u64(stmt.get(), 16);
            if (gen_ord && lin_seg_seq && result.run_ordinal && result.ref) {
                result.head_generation_ordinal = gen_ord;
                result.head_generation_locator =
                    memory_v3::GenerationLocator{*lin_seg_seq, *result.run_ordinal, result.ref->sequence};
            }
            result.lineage_has_v2         = sqlite3_column_int64(stmt.get(), 17) != 0;
            result.first_sequence         = read_opt_u64(stmt.get(), 18);
            result.lineage_first_sequence = read_opt_u64(stmt.get(), 19);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Run,
            std::string(owner_scope),
            std::string(run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            result.ref ? std::optional<std::uint64_t>(result.ref->fence) : std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

SqliteLayoutSource::RoutedLineageHeadRead SqliteLayoutSource::read_routed_lineage_head(
    std::string_view owner_scope, std::string_view lineage_id) const {
    RoutedLineageHeadRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_routed_lineage_head);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, lineage_id);
        if (stmt.step_row()) {
            result.has_v2          = sqlite3_column_int64(stmt.get(), 0) != 0;
            result.owner_ordinal   = read_opt_u64(stmt.get(), 1);
            result.lineage_ordinal = read_opt_u64(stmt.get(), 2);
            if (read_opt_u64(stmt.get(), 3)) {
                result.ref = read_simple_ref_cols<memory_v3::LineageRef>(stmt.get(), 3);
            }
            const auto gen_ord = read_opt_u64(stmt.get(), 6);
            const auto run_ord = read_opt_u64(stmt.get(), 7);
            const auto run_seq = read_opt_u64(stmt.get(), 8);
            if (gen_ord && run_ord && run_seq && result.ref) {
                result.head_generation_ordinal = gen_ord;
                result.head_generation_locator =
                    memory_v3::GenerationLocator{result.ref->sequence, *run_ord, *run_seq};
            }
            result.first_sequence = read_opt_u64(stmt.get(), 9);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::Lineage,
            std::string(owner_scope),
            std::string(lineage_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

SqliteLayoutSource::RoutedRelationHeadRead SqliteLayoutSource::read_routed_relation_head(
    std::string_view owner_scope, std::string_view parent_run_id) const {
    RoutedRelationHeadRead result;
    {
        const ScopedStmt stmt(db_, sql_->select_routed_relation_head);
        bind_text(db_, stmt.get(), 1, owner_scope);
        bind_text(db_, stmt.get(), 2, parent_run_id);
        if (stmt.step_row()) {
            result.has_v2             = sqlite3_column_int64(stmt.get(), 0) != 0;
            result.owner_ordinal      = read_opt_u64(stmt.get(), 1);
            result.parent_run_ordinal = read_opt_u64(stmt.get(), 2);
            if (read_opt_u64(stmt.get(), 3)) {
                result.ref = read_simple_ref_cols<memory_v3::RelationRef>(stmt.get(), 3);
            }
            result.first_sequence = read_opt_u64(stmt.get(), 6);
        }
    }
    if (has_active_ref_read_observer()) {
        emit_ref_read(RefReadObservation{
            RefReadKind::RelationParent,
            std::string(owner_scope),
            std::string(parent_run_id),
            {},
            result.ref ? std::optional<std::uint64_t>(result.ref->sequence) : std::nullopt,
            std::nullopt,
            result.ref ? result.ref->head_id : std::string{},
            false,
        });
    }
    return result;
}

std::optional<record_v3::SegmentHeader> SqliteLayoutSource::segment_header(const record_v3::SegmentKey& key) const {
    check_stream_kind(key.kind);
    if (key.sequence == 0) {
        return std::nullopt;
    }
    const auto owner = owner_for_subject(*this, key.kind, key.subject);
    if (!owner) {
        return std::nullopt;
    }
    const ScopedStmt stmt(db_, segment_meta_sql(key.kind, *sql_));
    bind_i64(db_, stmt.get(), 1, *owner);
    bind_i64(db_, stmt.get(), 2, key.subject);
    bind_i64(db_, stmt.get(), 3, key.sequence);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    const int         header_col   = (key.kind == record_v3::StreamKind::Run) ? 0 : 1;
    const std::string header_bytes = read_required_blob(stmt.get(), header_col);
    return record_v3::decode_segment_header(header_bytes);
}

std::uint64_t SqliteLayoutSource::serial() const noexcept {
    return layout_serial_;
}

bool SqliteLayoutSource::has_external_writers() const noexcept {
    return true;
}

std::optional<std::uint64_t> SqliteLayoutSource::data_version() const {
    if (db_ == nullptr) {
        throw SqliteV3Error(SqliteV3ErrorReason::DataVersionUnavailable,
                            "SQLite database handle is null when reading data_version");
    }
    std::optional<PooledStatement> statement;
    try {
        statement.emplace(db_, schema::kPragmaDataVersionSql);
    } catch (const std::runtime_error& error) {
        throw SqliteV3Error(SqliteV3ErrorReason::DataVersionUnavailable,
                            std::string("SQLite prepare PRAGMA data_version failed: ") + error.what());
    }
    sqlite3_stmt* const raw_stmt = statement->get();

    const int rc = sqlite3_step(raw_stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
        throw SqliteV3Error(SqliteV3ErrorReason::DataVersionUnavailable,
                            std::string("SQLite step PRAGMA data_version failed: ") + sqlite3_errmsg(db_));
    }
    const bool has_row = (rc == SQLITE_ROW) && !data_version_unavailable_.load(std::memory_order_relaxed);
    if (!has_row || sqlite3_column_type(raw_stmt, 0) != SQLITE_INTEGER) {
        throw SqliteV3Error(SqliteV3ErrorReason::DataVersionUnavailable,
                            "SQLite PRAGMA data_version did not return an integer row");
    }
    const sqlite3_int64 val = sqlite3_column_int64(raw_stmt, 0);
    if (val < 0) {
        throw SqliteV3Error(SqliteV3ErrorReason::DataVersionUnavailable,
                            "SQLite PRAGMA data_version returned a negative value");
    }
    const std::uint64_t  raw_dv = static_cast<std::uint64_t>(val);
    DataVersionTransform transform;
    {
        std::lock_guard lock(observer_mutex_);
        transform = data_version_transform_;
    }
    return transform ? transform(raw_dv) : std::optional<std::uint64_t>(raw_dv);
}

std::optional<std::uint64_t> SqliteLayoutSource::find_owner(std::string_view owner_scope) const {
    const ScopedStmt stmt(db_, sql_->select_owner_ordinal_by_scope);
    bind_text(db_, stmt.get(), 1, owner_scope);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_u64(stmt.get(), 0);
}

std::optional<std::uint64_t> SqliteLayoutSource::find_run(std::uint64_t owner, std::string_view run_id) const {
    return query_opt_u64(db_, sql_->select_run_ordinal_by_id, owner, run_id);
}

std::optional<std::uint64_t> SqliteLayoutSource::find_lineage(std::uint64_t owner,
                                                              std::string_view lineage_id) const {
    return query_opt_u64(db_, sql_->select_lineage_ordinal_by_id, owner, lineage_id);
}

std::optional<std::uint64_t> SqliteLayoutSource::run_owner(std::uint64_t run_ordinal) const {
    return query_opt_u64(db_, sql_->select_run_owner_by_ordinal, run_ordinal);
}

std::optional<std::uint64_t> SqliteLayoutSource::lineage_owner(std::uint64_t lineage_ordinal) const {
    return query_opt_u64(db_, sql_->select_lineage_owner_by_ordinal, lineage_ordinal);
}

std::optional<std::uint64_t> SqliteLayoutSource::run_lineage(std::uint64_t run_ordinal) const {
    return query_opt_u64(db_, sql_->select_run_lineage_by_ordinal, run_ordinal);
}

bool SqliteLayoutSource::has_owner(std::uint64_t owner_ordinal) const {
    if (owner_ordinal == 0) {
        return false;
    }
    const ScopedStmt stmt(db_, sql_->select_owner_exists_by_ordinal);
    bind_i64(db_, stmt.get(), 1, owner_ordinal);
    return stmt.step_row();
}

std::uint64_t SqliteLayoutSource::next_ordinal(memory_v3::OrdinalSpace space) const {
    std::string_view sql;
    switch (space) {
        case memory_v3::OrdinalSpace::Owner:
            sql = sql_->select_next_owner_ordinal;
            break;
        case memory_v3::OrdinalSpace::Run:
            sql = sql_->select_next_run_ordinal;
            break;
        case memory_v3::OrdinalSpace::Lineage:
            sql = sql_->select_next_lineage_ordinal;
            break;
        default:
            throw std::invalid_argument("unknown ordinal space");
    }
    const ScopedStmt stmt(db_, sql);
    if (!stmt.step_row() || sqlite3_column_type(stmt.get(), 0) == SQLITE_NULL) {
        return 1;
    }
    return read_u64(stmt.get(), 0) + 1ULL;
}

std::optional<memory_v3::RunRef> SqliteLayoutSource::run_ref(std::uint64_t run_ordinal) const {
    const auto owner = run_owner(run_ordinal);
    if (!owner) {
        return std::nullopt;
    }
    std::optional<memory_v3::RunRef> ref;
    {
        const ScopedStmt stmt(db_, sql_->select_run_ref);
        bind_i64(db_, stmt.get(), 1, *owner);
        bind_i64(db_, stmt.get(), 2, run_ordinal);
        if (stmt.step_row()) {
            ref = read_run_ref_cols(stmt.get(), 0);
        }
    }
    if (has_active_ref_read_observer()) {
        const auto owner_scope = query_opt_text(db_, sql_->select_owner_scope_by_ordinal, *owner);
        const auto run_id      = query_opt_text(db_, sql_->select_run_id_by_ordinal, run_ordinal);
        if (owner_scope && run_id) {
            emit_ref_read(RefReadObservation{
                RefReadKind::Run,
                *owner_scope,
                *run_id,
                {},
                ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
                ref ? std::optional<std::uint64_t>(ref->fence) : std::nullopt,
                ref ? ref->head_id : std::string{},
                false,
            });
        }
    }
    return ref;
}

std::optional<memory_v3::RelationRef> SqliteLayoutSource::relation_ref(memory_v3::RelationSubject subject) const {
    const auto owner = run_owner(subject.ordinal);
    if (!owner) {
        return std::nullopt;
    }
    std::optional<memory_v3::RelationRef> ref;
    {
        const ScopedStmt stmt(db_, sql_->select_relation_ref);
        bind_i64(db_, stmt.get(), 1, *owner);
        bind_i64(db_, stmt.get(), 2, subject.ordinal);
        if (stmt.step_row()) {
            ref = read_simple_ref_cols<memory_v3::RelationRef>(stmt.get(), 0);
        }
    }
    if (has_active_ref_read_observer()) {
        const auto owner_scope   = query_opt_text(db_, sql_->select_owner_scope_by_ordinal, *owner);
        const auto parent_run_id = query_opt_text(db_, sql_->select_run_id_by_ordinal, subject.ordinal);
        if (owner_scope && parent_run_id) {
            emit_ref_read(RefReadObservation{
                RefReadKind::RelationParent,
                *owner_scope,
                *parent_run_id,
                {},
                ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
                std::nullopt,
                ref ? ref->head_id : std::string{},
                false,
            });
        }
    }
    return ref;
}

std::optional<memory_v3::LineageRef> SqliteLayoutSource::lineage_ref(std::uint64_t lineage_ordinal) const {
    const auto owner = lineage_owner(lineage_ordinal);
    if (!owner) {
        return std::nullopt;
    }
    std::optional<memory_v3::LineageRef> ref;
    {
        const ScopedStmt stmt(db_, sql_->select_lineage_ref);
        bind_i64(db_, stmt.get(), 1, *owner);
        bind_i64(db_, stmt.get(), 2, lineage_ordinal);
        if (stmt.step_row()) {
            ref = read_simple_ref_cols<memory_v3::LineageRef>(stmt.get(), 0);
        }
    }
    if (has_active_ref_read_observer()) {
        const auto owner_scope = query_opt_text(db_, sql_->select_owner_scope_by_ordinal, *owner);
        const auto lineage_id  = query_opt_text(db_, sql_->select_lineage_id_by_ordinal, lineage_ordinal);
        if (owner_scope && lineage_id) {
            emit_ref_read(RefReadObservation{
                RefReadKind::Lineage,
                *owner_scope,
                *lineage_id,
                {},
                ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt,
                std::nullopt,
                ref ? ref->head_id : std::string{},
                false,
            });
        }
    }
    return ref;
}

std::optional<std::uint64_t> SqliteLayoutSource::effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                   std::string_view effect_id_digest) const {
    return query_digest_segment(db_, sql_->select_effect_id_segment, owner, run, effect_id_digest);
}

std::optional<std::uint64_t> SqliteLayoutSource::capsule_segment(std::uint64_t owner, std::uint64_t source_run,
                                                                 std::string_view lineage_head_digest) const {
    return query_digest_segment(db_, sql_->select_capsule_segment, owner, source_run, lineage_head_digest);
}

std::optional<std::uint64_t> SqliteLayoutSource::synthesis_head_segment(std::uint64_t owner, std::uint64_t run,
                                                                        std::string_view head_id_digest) const {
    return query_digest_segment(db_, sql_->select_synthesis_head_segment, owner, run, head_id_digest);
}

std::optional<memory_v3::GenerationLocator> SqliteLayoutSource::generation(std::uint64_t owner, std::uint64_t lineage,
                                                                           std::uint64_t generation_ordinal) const {
    const ScopedStmt stmt(db_, sql_->select_generation_index);
    bind_i64(db_, stmt.get(), 1, owner);
    bind_i64(db_, stmt.get(), 2, lineage);
    bind_i64(db_, stmt.get(), 3, generation_ordinal);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return memory_v3::GenerationLocator{
        read_u64(stmt.get(), 0),
        read_u64(stmt.get(), 1),
        read_u64(stmt.get(), 2),
    };
}

std::optional<std::uint64_t> SqliteLayoutSource::child_segment(std::uint64_t owner, memory_v3::RelationSubject parent,
                                                               std::uint64_t child_run) const {
    std::optional<std::uint64_t> result;
    {
        const ScopedStmt stmt(db_, sql_->select_child_segment);
        bind_i64(db_, stmt.get(), 1, owner);
        bind_i64(db_, stmt.get(), 2, parent.ordinal);
        bind_i64(db_, stmt.get(), 3, child_run);
        if (stmt.step_row()) {
            result = read_u64(stmt.get(), 0);
        }
    }
    if (has_active_ref_read_observer()) {
        const auto owner_scope   = query_opt_text(db_, sql_->select_owner_scope_by_ordinal, owner);
        const auto parent_run_id = query_opt_text(db_, sql_->select_run_id_by_ordinal, parent.ordinal);
        const auto child_run_id  = query_opt_text(db_, sql_->select_run_id_by_ordinal, child_run);
        if (owner_scope && parent_run_id && child_run_id) {
            emit_ref_read(RefReadObservation{
                RefReadKind::RelationRow,
                *owner_scope,
                *parent_run_id,
                *child_run_id,
                result,
                std::nullopt,
                {},
                false,
            });
        }
    }
    return result;
}

bool SqliteLayoutSource::has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                                       std::uint64_t relation_segment_sequence) const {
    const ScopedStmt stmt(db_, sql_->select_has_child_row);
    bind_i64(db_, stmt.get(), 1, owner);
    bind_i64(db_, stmt.get(), 2, parent.ordinal);
    bind_i64(db_, stmt.get(), 3, child_run);
    bind_i64(db_, stmt.get(), 4, relation_segment_sequence);
    return stmt.step_row();
}

std::vector<std::pair<std::uint64_t, std::uint64_t>> SqliteLayoutSource::children_of(
    std::uint64_t owner, memory_v3::RelationSubject parent) const {
    const ScopedStmt stmt(db_, sql_->select_children_of);
    bind_i64(db_, stmt.get(), 1, owner);
    bind_i64(db_, stmt.get(), 2, parent.ordinal);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
    while (stmt.step_row()) {
        out.emplace_back(read_u64(stmt.get(), 0), read_u64(stmt.get(), 1));
    }
    return out;
}

std::optional<memory_v3::StoredSegmentColumns> SqliteLayoutSource::segment_columns(
    const record_v3::SegmentKey& key) const {
    check_stream_kind(key.kind);
    if (key.sequence == 0) {
        return std::nullopt;
    }
    const auto owner = owner_for_subject(*this, key.kind, key.subject);
    if (!owner) {
        return std::nullopt;
    }
    const ScopedStmt stmt(db_, segment_meta_sql(key.kind, *sql_));
    bind_i64(db_, stmt.get(), 1, *owner);
    bind_i64(db_, stmt.get(), 2, key.subject);
    bind_i64(db_, stmt.get(), 3, key.sequence);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    memory_v3::StoredSegmentColumns cols;
    if (key.kind == record_v3::StreamKind::Relation) {
        cols.child_run_ordinal = read_opt_u64(stmt.get(), 0);
    } else if (key.kind == record_v3::StreamKind::Lineage) {
        cols.generation_ordinal = read_opt_u64(stmt.get(), 0);
    }
    return cols;
}

std::optional<std::uint64_t> SqliteLayoutSource::first_sequence(record_v3::StreamKind kind,
                                                                  std::uint64_t subject) const {
    check_stream_kind(kind);
    const auto owner = owner_for_subject(*this, kind, subject);
    if (!owner) {
        return std::nullopt;
    }
    const ScopedStmt stmt(db_, first_sequence_sql(kind, *sql_));
    bind_i64(db_, stmt.get(), 1, *owner);
    bind_i64(db_, stmt.get(), 2, subject);
    if (!stmt.step_row()) {
        return std::nullopt;
    }
    return read_opt_u64(stmt.get(), 0);
}

std::optional<std::uint64_t> SqliteLayoutSource::head_sequence(record_v3::StreamKind kind,
                                                               std::uint64_t subject) const {
    check_stream_kind(kind);
    switch (kind) {
        case record_v3::StreamKind::Run: {
            const auto r = run_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Relation: {
            const auto r = relation_ref(memory_v3::RelationSubject{subject});
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::Lineage: {
            const auto r = lineage_ref(subject);
            return r ? std::optional<std::uint64_t>(r->sequence) : std::nullopt;
        }
        case record_v3::StreamKind::CoreThread:
            break;
    }
    check_stream_kind(kind);
    return std::nullopt;
}

std::optional<record_v3::StreamHead> SqliteLayoutSource::head(record_v3::StreamKind kind,
                                                              std::uint64_t subject) const {
    check_stream_kind(kind);
    const auto seq = head_sequence(kind, subject);
    if (!seq) {
        return std::nullopt;
    }
    const auto hdr = segment_header(record_v3::SegmentKey{kind, subject, *seq});
    if (!hdr) {
        throw std::logic_error("a stream's ref names a segment the stream does not hold");
    }
    return record_v3::StreamHead{*seq, *hdr};
}

std::unique_ptr<record_v3::SegmentSource> SqliteLayoutSource::open_write_source(
    std::span<const memory_v3::StreamId> streams) const {
    std::set<memory_v3::StreamId> allowed;
    for (const memory_v3::StreamId& id : streams) {
        check_stream_kind(id.kind);
        allowed.insert(id);
    }
    return std::make_unique<SqliteCapturedSegmentSource>(
        db_, sql_, std::move(allowed), std::set<record_v3::SegmentKey>{}, &fetched_segments_, &fetched_frame_segments_);
}

std::unique_ptr<record_v3::SegmentSource> SqliteLayoutSource::open_point_read_source(
    const record_v3::SegmentKey& target) const {
    check_stream_kind(target.kind);
    std::set<memory_v3::StreamId>   allowed{memory_v3::StreamId{target.kind, target.subject}};
    std::set<record_v3::SegmentKey> direct_keys{target};
    if (target.sequence >= 1) {
        if (const auto owner = owner_for_subject(*this, target.kind, target.subject)) {
            const ScopedStmt stmt(db_, segment_meta_sql(target.kind, *sql_));
            bind_i64(db_, stmt.get(), 1, *owner);
            bind_i64(db_, stmt.get(), 2, target.subject);
            bind_i64(db_, stmt.get(), 3, target.sequence);
            if (stmt.step_row()) {
                const int peers_col = (target.kind == record_v3::StreamKind::Run) ? 1 : 2;
                if (sqlite3_column_type(stmt.get(), peers_col) != SQLITE_NULL) {
                    const std::string peers_bytes = read_required_blob(stmt.get(), peers_col);
                    for (const auto& peer : record_v3::decode_transaction_peers(peers_bytes)) {
                        allowed.insert(memory_v3::StreamId{peer.kind, peer.subject});
                        direct_keys.insert(record_v3::SegmentKey{peer.kind, peer.subject, peer.sequence});
                    }
                }
            }
        }
    }
    return std::make_unique<SqliteCapturedSegmentSource>(
        db_, sql_, std::move(allowed), std::move(direct_keys), &fetched_segments_, &fetched_frame_segments_);
}

std::unique_ptr<record_v3::SegmentSource> SqliteLayoutSource::open_replay_source(
    memory_v3::StreamId stream) const {
    check_stream_kind(stream.kind);
    return std::make_unique<SqliteCapturedSegmentSource>(
        db_, sql_, std::set<memory_v3::StreamId>{stream}, std::set<record_v3::SegmentKey>{},
        &fetched_segments_, &fetched_frame_segments_, false);
}

void SqliteLayoutSource::invalidate_reencoded_cache() noexcept {
    std::lock_guard lock(reencoded_cache_mutex_);
    has_any_reencoded_ = -1;
    has_any_reencoded_dv_.reset();
}

std::optional<memory_v3::ReencodedStreamInfo> SqliteLayoutSource::reencoded_stream_info(
    memory_v3::StreamId stream) const {
    if (stream.kind != record_v3::StreamKind::Run && stream.kind != record_v3::StreamKind::Relation) {
        return std::nullopt;
    }
    const auto* kind_entry = record_v3::find_stream_kind(stream.kind);
    if (kind_entry == nullptr) {
        return std::nullopt;
    }
    bool any = false;
    {
        std::lock_guard lock(reencoded_cache_mutex_);
        bool                         need_query = (has_any_reencoded_ == -1);
        std::optional<std::uint64_t> cur_dv;
        if (!need_query && has_any_reencoded_ == 0) {
            if (!data_version_unavailable_.load(std::memory_order_relaxed)) {
                try {
                    cur_dv = data_version();
                } catch (const SqliteV3Error&) {
                    cur_dv = std::nullopt;
                }
            }
            if (!cur_dv.has_value() || cur_dv != has_any_reencoded_dv_) {
                need_query = true;
            }
        }
        if (need_query) {
            if (!cur_dv.has_value() && !data_version_unavailable_.load(std::memory_order_relaxed)) {
                try {
                    cur_dv = data_version();
                } catch (const SqliteV3Error&) {
                    cur_dv = std::nullopt;
                }
            }
            try {
                const ScopedStmt stmt(db_, sql_->select_has_any_reencoded_stream);
                any = stmt.step_row() && sqlite3_column_int64(stmt.get(), 0) != 0;
            } catch (const std::runtime_error& err) {
                if (std::string_view(err.what()).find("no such table") != std::string_view::npos) {
                    return std::nullopt;
                }
                throw;
            }
            if (any) {
                has_any_reencoded_ = 1;
                has_any_reencoded_dv_.reset();
            } else if (cur_dv.has_value()) {
                has_any_reencoded_    = 0;
                has_any_reencoded_dv_ = cur_dv;
            } else {
                has_any_reencoded_ = -1;
                has_any_reencoded_dv_.reset();
            }
        } else {
            any = (has_any_reencoded_ == 1);
        }
    }
    if (!any) {
        return std::nullopt;
    }
    const auto owner = owner_for_subject(*this, stream.kind, stream.subject);
    if (!owner) {
        return std::nullopt;
    }
    try {
        const ScopedStmt stmt(db_, sql_->select_reencoded_stream);
        bind_i64(db_, stmt.get(), 1, *owner);
        bind_i64(db_, stmt.get(), 2, kind_entry->code);
        bind_i64(db_, stmt.get(), 3, stream.subject);
        if (!stmt.step_row()) {
            return std::nullopt;
        }
        memory_v3::ReencodedStreamInfo info;
        info.head_sequence    = read_u64(stmt.get(), 0);
        info.initial_sequence = read_opt_u64(stmt.get(), 1);
        return info;
    } catch (const std::runtime_error& err) {
        if (std::string_view(err.what()).find("no such table") != std::string_view::npos) {
            return std::nullopt;
        }
        throw;
    }
}

std::optional<memory_v3::SharedBlobRow> SqliteLayoutSource::find_shared_blob(std::uint64_t    owner_ordinal,
                                                                             std::string_view digest) const {
    if (owner_ordinal == 0 || digest.size() != 32) {
        return std::nullopt;
    }
    try {
        const ScopedStmt stmt(db_, sql_->select_shared_blob);
        bind_i64(db_, stmt.get(), 1, owner_ordinal);
        bind_blob(db_, stmt.get(), 2, digest);
        if (!stmt.step_row()) {
            return std::nullopt;
        }
        if (sqlite3_column_type(stmt.get(), 0) != SQLITE_INTEGER ||
            sqlite3_column_type(stmt.get(), 1) != SQLITE_INTEGER ||
            sqlite3_column_type(stmt.get(), 2) != SQLITE_INTEGER ||
            sqlite3_column_type(stmt.get(), 3) != SQLITE_BLOB) {
            throw std::runtime_error("SQLite shared_blob column has unexpected type");
        }
        memory_v3::SharedBlobRow row;
        row.owner_ordinal = owner_ordinal;
        row.digest        = std::string(digest);
        row.codec         = read_u64(stmt.get(), 0);
        row.raw_bytes_len = read_u64(stmt.get(), 1);
        row.max_rel_depth = read_u64(stmt.get(), 2);
        row.body          = std::make_shared<const std::string>(read_required_blob(stmt.get(), 3));
        return row;
    } catch (const std::runtime_error& err) {
        if (std::string_view(err.what()).find("no such table") != std::string_view::npos) {
            return std::nullopt;
        }
        throw;
    }
}

bool SqliteLayoutSource::has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                               record_v3::StreamKind src_stream_kind,
                                               std::uint64_t       src_subject_ordinal,
                                               std::uint64_t       src_sequence,
                                               std::string_view    blob_digest) const {
    if (owner_ordinal == 0 || src_stream_kind == record_v3::StreamKind::CoreThread || src_subject_ordinal == 0 ||
        src_sequence == 0 || blob_digest.size() != 32) {
        return false;
    }
    const auto* kind_entry = record_v3::find_stream_kind(src_stream_kind);
    if (kind_entry == nullptr) {
        return false;
    }
    try {
        const ScopedStmt stmt(db_, sql_->select_has_segment_blob_edge);
        bind_i64(db_, stmt.get(), 1, owner_ordinal);
        bind_i64(db_, stmt.get(), 2, kind_entry->code);
        bind_i64(db_, stmt.get(), 3, src_subject_ordinal);
        bind_i64(db_, stmt.get(), 4, src_sequence);
        bind_blob(db_, stmt.get(), 5, blob_digest);
        return stmt.step_row();
    } catch (const std::runtime_error& err) {
        if (std::string_view(err.what()).find("no such table") != std::string_view::npos) {
            return false;
        }
        throw;
    }
}

SqliteStage::SqliteStage(sqlite3*                                  db,
                         std::uint64_t                             layout_serial,
                         std::shared_ptr<const SqliteV3Statements> sql)
    : sql_(validated_sql(std::move(sql), "SqliteStage")) {
    state_.db            = db;
    state_.layout_serial = layout_serial;
    if (state_.db == nullptr) {
        throw std::invalid_argument("null sqlite3 database handle");
    }
    const SqliteLayoutSource source(state_.db, 0, sql_);
    state_.staged.base_owner   = source.next_ordinal(memory_v3::OrdinalSpace::Owner);
    state_.staged.base_run     = source.next_ordinal(memory_v3::OrdinalSpace::Run);
    state_.staged.base_lineage = source.next_ordinal(memory_v3::OrdinalSpace::Lineage);
}

SqliteStage::SqliteStage(sqlite3*                                  db,
                         const memory_v3::V3LayoutSource&          layout,
                         std::uint64_t                             layout_serial,
                         std::shared_ptr<const SqliteV3Statements> sql)
    : layout_(&layout),
      base_owner_initialized_(false),
      base_run_initialized_(false),
      base_lineage_initialized_(false) {
    state_.db            = db;
    state_.layout_serial = layout_serial;
    if (state_.db == nullptr) {
        throw std::invalid_argument("null sqlite3 database handle");
    }
    if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&layout)) {
        if (sql != nullptr && sqlite_layout->sql() != nullptr) {
            require_compatible_sqlite_v3_statements(*sql, *sqlite_layout->sql(),
                                                    "SqliteStage vs SqliteLayoutSource");
        }
        sql_ = sql != nullptr ? std::move(sql) : sqlite_layout->sql();
    } else {
        sql_ = sql != nullptr ? std::move(sql) : default_sqlite_v3_statements();
    }
}

SqliteStage::~SqliteStage() = default;

void SqliteStage::require_open() const {
    if (state_.committed) {
        throw std::invalid_argument("the stage was committed; a committed stage takes no further call");
    }
}

void SqliteStage::ensure_base_ordinal(memory_v3::OrdinalSpace space) {
    const auto query = [&](memory_v3::OrdinalSpace s) -> std::uint64_t {
        if (layout_ != nullptr) {
            return layout_->next_ordinal(s);
        }
        return SqliteLayoutSource(state_.db, 0, sql_).next_ordinal(s);
    };
    switch (space) {
        case memory_v3::OrdinalSpace::Owner:
            if (!base_owner_initialized_) {
                state_.staged.base_owner = query(memory_v3::OrdinalSpace::Owner);
                base_owner_initialized_  = true;
            }
            break;
        case memory_v3::OrdinalSpace::Run:
            if (!base_run_initialized_) {
                state_.staged.base_run = query(memory_v3::OrdinalSpace::Run);
                base_run_initialized_  = true;
            }
            break;
        case memory_v3::OrdinalSpace::Lineage:
            if (!base_lineage_initialized_) {
                state_.staged.base_lineage = query(memory_v3::OrdinalSpace::Lineage);
                base_lineage_initialized_  = true;
            }
            break;
    }
}

std::uint64_t SqliteStage::owner_ordinal(std::string_view owner_scope) {
    require_open();
    (void)to_bind_size(owner_scope.size(), "owner_scope");
    if (const auto existing = layout_ != nullptr
                                  ? layout_->find_owner(owner_scope)
                                  : SqliteLayoutSource(state_.db, 0, sql_).find_owner(owner_scope)) {
        return *existing;
    }
    std::string key(owner_scope);
    if (const auto staged = state_.staged.new_owners.find(key); staged != state_.staged.new_owners.end()) {
        return staged->second;
    }
    ensure_base_ordinal(memory_v3::OrdinalSpace::Owner);
    const std::uint64_t ordinal =
        next_checked_ordinal(state_.staged.base_owner, state_.staged.new_owners.size(), "owner");
    state_.staged.new_owners.emplace(std::move(key), ordinal);
    return ordinal;
}

std::uint64_t SqliteStage::run_ordinal(std::uint64_t owner, std::string_view run_id) {
    require_open();
    (void)to_i64(owner);
    (void)to_bind_size(run_id.size(), "run_id");
    if (const auto existing = layout_ != nullptr
                                  ? layout_->find_run(owner, run_id)
                                  : SqliteLayoutSource(state_.db, 0, sql_).find_run(owner, run_id)) {
        return *existing;
    }
    memory_v3::V3OwnerIdKey key{owner, std::string(run_id)};
    if (const auto staged = state_.staged.new_run_keys.find(key); staged != state_.staged.new_run_keys.end()) {
        return staged->second;
    }
    ensure_base_ordinal(memory_v3::OrdinalSpace::Run);
    const std::uint64_t ordinal =
        next_checked_ordinal(state_.staged.base_run, state_.staged.new_runs.size(), "run");
    const auto          pending = state_.staged.lineage_sets.find(ordinal);
    memory_v3::V3RunRow row{
        owner,
        pending != state_.staged.lineage_sets.end() ? std::optional<std::uint64_t>(pending->second) : std::nullopt};
    state_.staged.new_runs.emplace(ordinal, row);
    try {
        state_.staged.new_run_keys.emplace(std::move(key), ordinal);
    } catch (...) {
        state_.staged.new_runs.erase(ordinal);
        throw;
    }
    if (pending != state_.staged.lineage_sets.end()) {
        state_.staged.lineage_sets.erase(pending);
    }
    return ordinal;
}

std::uint64_t SqliteStage::lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) {
    require_open();
    (void)to_i64(owner);
    (void)to_bind_size(lineage_id.size(), "lineage_id");
    if (const auto existing = layout_ != nullptr
                                  ? layout_->find_lineage(owner, lineage_id)
                                  : SqliteLayoutSource(state_.db, 0, sql_).find_lineage(owner, lineage_id)) {
        return *existing;
    }
    memory_v3::V3OwnerIdKey key{owner, std::string(lineage_id)};
    if (const auto staged = state_.staged.new_lineage_keys.find(key); staged != state_.staged.new_lineage_keys.end()) {
        return staged->second;
    }
    ensure_base_ordinal(memory_v3::OrdinalSpace::Lineage);
    const std::uint64_t ordinal =
        next_checked_ordinal(state_.staged.base_lineage, state_.staged.new_lineages.size(), "lineage");
    state_.staged.new_lineages.emplace(ordinal, memory_v3::V3LineageRow{owner});
    try {
        state_.staged.new_lineage_keys.emplace(std::move(key), ordinal);
    } catch (...) {
        state_.staged.new_lineages.erase(ordinal);
        throw;
    }
    return ordinal;
}

memory_v3::RelationSubject SqliteStage::relation_subject(std::uint64_t owner, std::string_view run_id,
                                                         std::optional<std::string_view> logical_run_id) {
    return memory_v3::RelationSubject{run_ordinal(owner, logical_run_id ? *logical_run_id : run_id)};
}

void SqliteStage::set_run_lineage(std::uint64_t run_ordinal, std::uint64_t lineage_ordinal) {
    require_open();
    (void)to_i64(run_ordinal);
    (void)to_i64(lineage_ordinal);
    if (const auto fresh = state_.staged.new_runs.find(run_ordinal); fresh != state_.staged.new_runs.end()) {
        if (fresh->second.lineage && *fresh->second.lineage != lineage_ordinal) {
            throw std::invalid_argument("the run's lineage ordinal is set once");
        }
        fresh->second.lineage = lineage_ordinal;
        return;
    }
    if (layout_ != nullptr) {
        if (const auto held = layout_->run_lineage(run_ordinal); held && *held == lineage_ordinal) {
            return;
        }
    }
    const auto staged = state_.staged.lineage_sets.find(run_ordinal);
    if (staged != state_.staged.lineage_sets.end()) {
        if (staged->second != lineage_ordinal) {
            throw std::invalid_argument("the run's lineage ordinal is set once");
        }
        return;
    }
    state_.staged.lineage_sets.emplace(run_ordinal, lineage_ordinal);
}

void SqliteStage::append_segment(const record_v3::SegmentKey& key, record_v3::Segment segment,
                                 memory_v3::SegmentColumns columns) {
    require_open();
    check_stream_kind(key.kind);
    if (key.sequence == 0) {
        throw std::invalid_argument("a segment sequence is at least 1");
    }
    const memory_v3::StreamId id{key.kind, key.subject};
    if (state_.staged.appends.count(id) != 0) {
        throw std::invalid_argument("a stream takes one append per stage");
    }
    if (columns.child_run_ordinal && key.kind != record_v3::StreamKind::Relation) {
        throw std::invalid_argument("the child run ordinal column belongs to relation segments");
    }
    if (columns.generation_ordinal && key.kind != record_v3::StreamKind::Lineage) {
        throw std::invalid_argument("the generation ordinal column belongs to lineage segments");
    }
    (void)record_v3::decode_segment_header(segment.header);
    std::optional<std::string>              peers_column;
    std::vector<record_v3::TransactionPeer> peers;
    if (!columns.peers.empty()) {
        peers_column = record_v3::encode_transaction_peers(columns.peers);
        peers        = record_v3::decode_transaction_peers(*peers_column);
    }
    auto record = std::make_shared<memory_v3::SegmentRecord>();
    record->segment            = std::move(segment);
    record->child_run_ordinal  = columns.child_run_ordinal;
    record->generation_ordinal = columns.generation_ordinal;
    record->peers              = std::move(peers);
    record->peers_column       = std::move(peers_column);
    state_.staged.appends.emplace(id, memory_v3::V3StagedAppend{key, std::move(record)});
}

void SqliteStage::add_effect_id(std::uint64_t owner, std::uint64_t run, std::string_view effect_id_digest,
                                std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.effects, state_.staged.duplicate_key, memory_v3::IndexKind::EffectId,
                     memory_v3::V3RunDigestKey{owner, run, std::string(effect_id_digest)}, run_segment_sequence);
}

void SqliteStage::add_capsule(std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest,
                              std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.capsules, state_.staged.duplicate_key, memory_v3::IndexKind::Capsule,
                     memory_v3::V3RunDigestKey{owner, source_run, std::string(lineage_head_digest)},
                     run_segment_sequence);
}

void SqliteStage::add_synthesis_head(std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest,
                                     std::uint64_t run_segment_sequence) {
    require_open();
    stage_unique_row(state_.staged.synthesis, state_.staged.duplicate_key, memory_v3::IndexKind::SynthesisHead,
                     memory_v3::V3RunDigestKey{owner, run, std::string(head_id_digest)}, run_segment_sequence);
}

void SqliteStage::add_generation(std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal,
                                 const memory_v3::GenerationLocator& locator) {
    require_open();
    if (!state_.staged.generations.emplace(memory_v3::V3GenerationKey{owner, lineage, generation_ordinal}, locator)
             .second &&
        !state_.staged.duplicate_key) {
        state_.staged.duplicate_key = memory_v3::IndexKind::Generation;
    }
}

void SqliteStage::add_child(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                            std::uint64_t relation_segment_sequence) {
    require_open();
    if (!state_.staged.children.insert(memory_v3::V3ChildKey{owner, parent.ordinal, child_run, relation_segment_sequence})
             .second &&
        !state_.staged.duplicate_key) {
        state_.staged.duplicate_key = memory_v3::IndexKind::Child;
    }
}

void SqliteStage::add_segment_edge(const memory_v3::SegmentEdge& edge) {
    require_open();
    if (edge.owner == 0 || edge.src.kind == record_v3::StreamKind::CoreThread ||
        edge.dst.kind == record_v3::StreamKind::CoreThread || edge.src.subject == 0 || edge.src.sequence == 0 ||
        edge.dst.subject == 0 || edge.dst.sequence == 0) {
        throw std::invalid_argument("segment edge has invalid owner or endpoint");
    }
    state_.staged.edges.insert(edge);
}

void SqliteStage::upsert_shared_blob(const memory_v3::SharedBlobRow& blob) {
    require_open();
    if (blob.owner_ordinal == 0 || blob.digest.size() != 32 || blob.codec != 0 || blob.raw_bytes_len == 0 ||
        !blob.body || blob.body->size() != blob.raw_bytes_len) {
        throw std::invalid_argument("shared_blob row violates schema constraints");
    }
    const memory_v3::SharedBlobKey key{blob.owner_ordinal, blob.digest};
    const auto                     existing = state_.staged.shared_blobs.find(key);
    if (existing != state_.staged.shared_blobs.end()) {
        if (existing->second.raw_bytes_len != blob.raw_bytes_len ||
            existing->second.max_rel_depth != blob.max_rel_depth || *existing->second.body != *blob.body) {
            throw std::invalid_argument("conflicting shared_blob rows staged for same key");
        }
        return;
    }
    state_.staged.shared_blobs.emplace(key, blob);
}

void SqliteStage::add_segment_blob_edge(const memory_v3::SegmentBlobEdge& edge) {
    require_open();
    if (edge.owner_ordinal == 0 || edge.src_stream_kind == record_v3::StreamKind::CoreThread ||
        edge.src_subject_ordinal == 0 || edge.src_sequence == 0 || edge.blob_digest.size() != 32) {
        throw std::invalid_argument("segment_blob_edge violates schema constraints");
    }
    state_.staged.segment_blob_edges.insert(edge);
}

void SqliteStage::move_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected,
                               memory_v3::RunRef next) {
    require_open();
    stage_ref_move(state_.staged.run_moves, run_ordinal, std::move(expected), std::move(next), true);
}

void SqliteStage::move_relation_ref(memory_v3::RelationSubject subject, std::optional<memory_v3::RefTuple> expected,
                                    memory_v3::RelationRef next) {
    require_open();
    stage_ref_move(state_.staged.relation_moves, subject.ordinal, std::move(expected), std::move(next), false);
}

void SqliteStage::move_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected,
                                   memory_v3::LineageRef next) {
    require_open();
    stage_ref_move(state_.staged.lineage_moves, lineage_ordinal, std::move(expected), std::move(next), false);
}

void SqliteStage::expect_run_ref(std::uint64_t run_ordinal, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Run, run_ordinal, std::move(expected), true);
}

void SqliteStage::expect_relation_ref(memory_v3::RelationSubject subject, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Relation, subject.ordinal, std::move(expected), false);
}

void SqliteStage::expect_lineage_ref(std::uint64_t lineage_ordinal, std::optional<memory_v3::RefTuple> expected) {
    require_open();
    stage_ref_read(state_.staged.read_refs, record_v3::StreamKind::Lineage, lineage_ordinal, std::move(expected), false);
}

void SqliteStage::after_commit(std::shared_ptr<const memory_v3::CommitAction> action) {
    require_open();
    if (action == nullptr) {
        throw std::invalid_argument("a stage takes no null action");
    }
    state_.after_commit.push_back(std::move(action));
}

std::uint64_t SqliteStage::layout_serial() const noexcept {
    return state_.layout_serial;
}

sqlite3* SqliteStage::db() const noexcept {
    return state_.db;
}

const std::shared_ptr<const SqliteV3Statements>& SqliteStage::sql() const noexcept {
    return sql_;
}

bool SqliteStage::committed() const noexcept {
    return state_.committed;
}

const SqliteStageState& SqliteStage::state() const noexcept {
    return state_;
}

memory_v3::StageVerdict SqliteStage::check() const {
    require_open();
    return validate_sqlite_stage(state_.db, *this);
}

void SqliteStage::mark_committed() noexcept {
    state_.committed = true;
}

void SqliteStage::complete_commit() {
    require_open();
    state_.committed = true;
    for (const auto& action : state_.after_commit) {
        action->run();
    }
}

struct SqliteV3Codec::Impl {
    Impl(sqlite3*                                      handle,
         const record_v3::Configuration&               configuration,
         std::shared_ptr<const SqliteV3Statements>     statements,
         std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache)
        : db(handle),
          sql(validated_sql(std::move(statements), "SqliteV3Codec")),
          base_codec(std::make_shared<memory_v3::MemoryV3Codec>(
              configuration,
              shared_cache ? std::move(shared_cache)
                           : std::make_shared<memory_v3::SharedV3CodecCache>(
                                 memory_v3::checked_kept_scope_options(configuration)))) {}

    Impl(sqlite3*                                   handle,
         std::shared_ptr<const SqliteV3Statements>  statements,
         std::shared_ptr<memory_v3::MemoryV3Codec>  shared_base,
         record_v3::CodecProfileTable               shared_profiles,
         std::optional<std::uint64_t>               shared_write_profile_id,
         std::optional<std::uint64_t>               initial_profiles_data_version,
         bool (*extra_keep_allowed_fn)(const void*) noexcept,
         const void*                                extra_keep_ctx_ptr)
        : db(handle),
          sql(validated_sql(std::move(statements), "SqliteV3Codec")),
          base_codec(std::move(shared_base)),
          profiles(std::move(shared_profiles)),
          write_profile_id(shared_write_profile_id),
          profiles_data_version(initial_profiles_data_version),
          extra_keep_allowed(extra_keep_allowed_fn),
          extra_keep_ctx(extra_keep_ctx_ptr) {}

    sqlite3*                                  db = nullptr;
    std::shared_ptr<const SqliteV3Statements> sql;
    std::shared_ptr<memory_v3::MemoryV3Codec> base_codec;
    record_v3::CodecProfileTable              profiles;
    std::optional<std::uint64_t>              write_profile_id;
    record_v3::CodecProfileTable              pre_tx_profiles;
    std::optional<std::uint64_t>              pre_tx_write_profile_id;
    bool                                      uncommitted_registration = false;
    bool                                      reload_pending           = false;
    // The data version the profile table was last read under, when known (read before the table, in one transaction or
    // before it); none after anything gave back an older table.
    std::optional<std::uint64_t>              profiles_data_version;
    bool (*extra_keep_allowed)(const void*) noexcept = nullptr;
    const void*                               extra_keep_ctx = nullptr;

    static bool allows_keep_callback(const void* ctx) noexcept {
        const auto* self = static_cast<const Impl*>(ctx);
        return self != nullptr && self->db != nullptr &&
               sqlite3_txn_state(self->db, nullptr) != SQLITE_TXN_WRITE &&
               (self->extra_keep_allowed == nullptr || self->extra_keep_allowed(self->extra_keep_ctx));
    }
};

SqliteV3Codec::SqliteV3Codec(sqlite3*                                  db,
                             const SqliteV3Codec&                      shared_from,
                             std::optional<std::uint64_t>              initial_profiles_data_version,
                             bool (*extra_keep_allowed)(const void*) noexcept,
                             const void*                               extra_keep_ctx,
                             std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr || shared_from.impl_ == nullptr || !shared_from.impl_->base_codec) {
        throw std::invalid_argument("SqliteV3Codec requires valid db and shared source codec");
    }
    if (sql != nullptr && shared_from.impl_->sql != nullptr) {
        require_compatible_sqlite_v3_statements(*sql, *shared_from.impl_->sql,
                                                "SqliteV3Codec vs shared source codec");
    }
    auto resolved_sql = sql != nullptr ? std::move(sql) : shared_from.impl_->sql;
    impl_ = std::make_unique<Impl>(db,
                                   std::move(resolved_sql),
                                   shared_from.impl_->base_codec,
                                   shared_from.impl_->profiles,
                                   shared_from.impl_->write_profile_id,
                                   initial_profiles_data_version,
                                   extra_keep_allowed,
                                   extra_keep_ctx);
}

void SqliteV3Codec::set_profiles_data_version(std::optional<std::uint64_t> data_version) noexcept {
    impl_->profiles_data_version = data_version;
}

SqliteV3Codec::SqliteV3Codec(sqlite3*                                  db,
                             const record_v3::Configuration&           configuration,
                             bool                                      register_write_profile,
                             std::shared_ptr<const SqliteV3Statements> sql,
                             std::shared_ptr<memory_v3::SharedV3CodecCache> shared_cache) {
    if (db == nullptr) {
        throw std::invalid_argument("SqliteV3Codec requires a non-null sqlite3 handle");
    }
    impl_ = std::make_unique<Impl>(
        db, configuration, validated_sql(std::move(sql), "SqliteV3Codec"), std::move(shared_cache));
    // The data version before the table: a change between the two reads makes the version older than the table, and the
    // next call that sees a newer version reads the table again.
    try {
        impl_->profiles_data_version = SqliteLayoutSource(db, 0, impl_->sql).data_version();
    } catch (const std::exception&) {
        impl_->profiles_data_version.reset();
    }
    reload_profiles();
    if (!register_write_profile || impl_->write_profile_id.has_value()) {
        return;
    }

    const bool manage_tx = sqlite3_get_autocommit(impl_->db) != 0;
    if (manage_tx) {
        ScopedStmt start_tx(impl_->db, schema::kBeginImmediateSql);
        (void)start_tx.step_row();
    }
    bool finished_tx = false;
    struct TxScopeGuard {
        sqlite3* db;
        bool     active;
        bool*    done;
        ~TxScopeGuard() {
            if (active && !*done) {
                const std::string sql(schema::kRollbackSql);
                (void)sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
            }
        }
    } tx_guard{impl_->db, manage_tx, &finished_tx};

    if (manage_tx) {
        reload_profiles();
        if (impl_->write_profile_id.has_value()) {
            ScopedStmt finish_tx(impl_->db, schema::kCommitSql);
            (void)finish_tx.step_row();
            finished_tx = true;
            return;
        }
    }

    auto                           next_profiles = impl_->profiles;
    const record_v3::CodecProfile& wp            = impl_->base_codec->write_profile();
    const std::uint64_t            new_id        = next_profiles.intern(wp, impl_->base_codec->rules());

    insert_codec_profile_row(impl_->db, *impl_->sql, new_id, wp);

    if (manage_tx) {
        ScopedStmt finish_tx(impl_->db, schema::kCommitSql);
        (void)finish_tx.step_row();
        finished_tx = true;
    } else {
        impl_->pre_tx_profiles          = impl_->profiles;
        impl_->pre_tx_write_profile_id  = impl_->write_profile_id;
        impl_->uncommitted_registration = true;
        impl_->reload_pending           = false;
    }

    impl_->profiles         = std::move(next_profiles);
    impl_->write_profile_id = new_id;
}

SqliteV3Codec::~SqliteV3Codec() = default;

const std::shared_ptr<memory_v3::SharedV3CodecCache>& SqliteV3Codec::shared_cache() const noexcept {
    return impl_->base_codec->shared_cache();
}

void SqliteV3Codec::reload_profiles() {
    record_v3::CodecProfileTable restored =
        read_codec_profile_table(impl_->db, *impl_->sql, impl_->base_codec->rules());

    std::optional<std::uint64_t>  found;
    const auto                    restored_span = restored.profiles();
    const record_v3::CodecProfile& wp           = impl_->base_codec->write_profile();
    for (std::size_t i = 0; i < restored_span.size(); ++i) {
        if (restored_span[i] == wp) {
            found = static_cast<std::uint64_t>(i);
            break;
        }
    }
    // An id held under another definition than the file's now: every kept frame may have been decoded under the old one.
    // An id the file no longer holds needs nothing: a stored header naming it is refused before any kept frame is asked.
    const auto held_span = impl_->profiles.profiles();
    for (std::size_t i = 0; i < held_span.size() && i < restored_span.size(); ++i) {
        if (!(held_span[i] == restored_span[i])) {
            impl_->base_codec->drop_kept_scopes();
            break;
        }
    }

    impl_->profiles         = std::move(restored);
    impl_->write_profile_id = found;
    impl_->reload_pending   = false;
    if (sqlite3_get_autocommit(impl_->db) != 0) {
        impl_->uncommitted_registration = false;
        impl_->pre_tx_profiles          = {};
        impl_->pre_tx_write_profile_id.reset();
    }
}

void SqliteV3Codec::reload_profiles_at(std::optional<std::uint64_t> data_version) {
    impl_->profiles_data_version.reset();
    reload_profiles();
    impl_->profiles_data_version = data_version;
}

void SqliteV3Codec::follow_data_version(std::optional<std::uint64_t> data_version) {
    if (data_version.has_value() && impl_->profiles_data_version == data_version) {
        return;
    }
    reload_profiles_at(data_version);
}

void SqliteV3Codec::drop_kept_scopes() const noexcept {
    impl_->base_codec->drop_kept_scopes();
}

void SqliteV3Codec::sync_uncommitted_registration() const noexcept {
    if (impl_->uncommitted_registration) {
        if (sqlite3_get_autocommit(impl_->db) == 0) {
            return;
        }
        impl_->uncommitted_registration = false;
        impl_->reload_pending           = true;
    }
    if (!impl_->reload_pending) {
        return;
    }
    try {
        const_cast<SqliteV3Codec*>(this)->reload_profiles();
    } catch (...) {
        impl_->profiles         = impl_->pre_tx_profiles;
        impl_->write_profile_id = impl_->pre_tx_write_profile_id;
        impl_->reload_pending   = true;
    }
}

sqlite3* SqliteV3Codec::db() const noexcept {
    return impl_->db;
}

const std::shared_ptr<const SqliteV3Statements>& SqliteV3Codec::sql() const noexcept {
    return impl_->sql;
}

SqliteV3Codec::ProfileStateSnapshot SqliteV3Codec::snapshot_profile_state() const {
    sync_uncommitted_registration();
    return ProfileStateSnapshot{impl_->profiles,
                                impl_->write_profile_id,
                                impl_->pre_tx_profiles,
                                impl_->pre_tx_write_profile_id,
                                impl_->uncommitted_registration,
                                impl_->reload_pending};
}

void SqliteV3Codec::restore_profile_state(ProfileStateSnapshot snapshot) noexcept {
    impl_->profiles                 = std::move(snapshot.profiles);
    impl_->write_profile_id         = snapshot.write_profile_id;
    impl_->pre_tx_profiles          = std::move(snapshot.pre_tx_profiles);
    impl_->pre_tx_write_profile_id  = snapshot.pre_tx_write_profile_id;
    impl_->uncommitted_registration = snapshot.uncommitted_registration;
    impl_->reload_pending           = snapshot.reload_pending;
    // The table given back may be older than one read since: the next call that reads a data version reads it again.
    impl_->profiles_data_version.reset();
}

std::optional<std::uint64_t> SqliteV3Codec::optional_write_profile_id() const noexcept {
    sync_uncommitted_registration();
    return impl_->write_profile_id;
}

std::uint64_t SqliteV3Codec::write_profile_id() const {
    sync_uncommitted_registration();
    if (!impl_->write_profile_id.has_value()) {
        throw SqliteV3Error(SqliteV3ErrorReason::CodecProfileMismatch,
                            "SQLite v3 codec_profile table does not contain the configured write profile");
    }
    return *impl_->write_profile_id;
}

const record_v3::CodecProfile& SqliteV3Codec::write_profile() const {
    return impl_->base_codec->write_profile();
}

const record_v3::CodecProfileTable& SqliteV3Codec::profiles() const noexcept {
    sync_uncommitted_registration();
    return impl_->profiles;
}

const record_v3::ContainerRules& SqliteV3Codec::rules() const noexcept {
    return impl_->base_codec->rules();
}

std::size_t SqliteV3Codec::kept_budget_bytes() const noexcept {
    return impl_->base_codec->kept_scope_options().budget_bytes;
}

memory_v3::ScopeStats SqliteV3Codec::scope_stats() const noexcept {
    return impl_->base_codec->scope_stats();
}

std::vector<memory_v3::KeptStream> SqliteV3Codec::kept_streams() const {
    return impl_->base_codec->kept_streams();
}

record_v3::StreamReadEnv SqliteV3Codec::read_env() const noexcept {
    sync_uncommitted_registration();
    return record_v3::StreamReadEnv(impl_->profiles, impl_->base_codec->rules())
        .counting_checks(*impl_->base_codec->read_env().check_counter());
}

memory_v3::V3CodecEnv SqliteV3Codec::make_env(std::optional<std::uint64_t> profile_id,
                                              bool                         keep_cold_reads,
                                              bool (*allow_keep)(const void*) noexcept,
                                              const void*                  allow_keep_ctx,
                                              memory_v3::PendingKeepBatch* pending_keeps,
                                              bool                         keep_head_content) const noexcept {
    const memory_v3::V3CodecEnv base_env = memory_v3::make_v3_codec_env(*impl_->base_codec);
    memory_v3::V3CodecEnv       env{
        profile_id,
        impl_->base_codec->write_profile(),
        impl_->profiles,
        impl_->base_codec->rules(),
        record_v3::StreamReadEnv(impl_->profiles, impl_->base_codec->rules())
            .counting_checks(*impl_->base_codec->read_env().check_counter()),
        impl_->base_codec.get(),
#if defined(NEOGRAPH_PROGRAM_TESTING)
        memory_v3::MemoryV3Codec::default_vouched_planning_for_testing(),
#else
        true,
#endif
        keep_cold_reads,
        allow_keep,
        allow_keep_ctx,
        pending_keeps,
        keep_head_content,
    };
    env.shared_blob_cache            = base_env.shared_blob_cache;
    env.shared_blob_write_memo       = base_env.shared_blob_write_memo;
    env.shared_blob_threshold_bytes  = base_env.shared_blob_threshold_bytes;
    env.enable_shared_blobs          = base_env.enable_shared_blobs;
    env.verify_shared_blobs_uncached = false;
    return env;
}

memory_v3::V3CodecEnv SqliteV3Codec::env(bool keep_cold_reads) const noexcept {
    sync_uncommitted_registration();
    return make_env(impl_->write_profile_id, keep_cold_reads && Impl::allows_keep_callback(impl_.get()),
                    &Impl::allows_keep_callback, impl_.get(), nullptr,
                    impl_->base_codec->kept_scope_options().budget_bytes > 0);
}

memory_v3::V3CodecEnv SqliteV3Codec::deferred_write_eval_env(
    memory_v3::PendingKeepBatch* pending_keeps) const noexcept {
    sync_uncommitted_registration();
    return make_env(impl_->write_profile_id, true, nullptr, nullptr, pending_keeps,
                    impl_->base_codec->kept_scope_options().budget_bytes > 0);
}

memory_v3::V3CodecEnv SqliteV3Codec::write_env() const {
    const std::uint64_t profile_id = write_profile_id();
    return make_env(profile_id, false, nullptr, nullptr, nullptr,
                    impl_->base_codec->kept_scope_options().budget_bytes > 0);
}

record_v3::CodecProfileTable verify_sqlite_v3_store_header_and_profiles(
    sqlite3*                        db,
    const memory_v3::MemoryV3Codec& codec,
    const SqliteV3Statements&       sql,
    bool*                           out_is_v3_write_format) {
    if (db == nullptr) {
        throw std::invalid_argument("verify_sqlite_v3_store_header_and_profiles requires a non-null sqlite3 handle");
    }

    {
        const ScopedStmt hdr(db, sql.select_store_header);
        if (!hdr.step_row()) {
            throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                                "SQLite v3 store_header table is empty");
        }
        for (int c = 0; c < static_cast<int>(schema::kStoreHeaderColumnCount); ++c) {
            if (sqlite3_column_type(hdr.get(), c) != SQLITE_INTEGER) {
                throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                                    "SQLite v3 store_header column has unexpected type");
            }
        }
        const auto id                  = sqlite3_column_int64(hdr.get(), 0);
        const auto format_version      = sqlite3_column_int64(hdr.get(), 1);
        const auto stored_write_format = sqlite3_column_int64(hdr.get(), 2);
        const auto metadata_version    = sqlite3_column_int64(hdr.get(), 3);
        if (hdr.step_row()) {
            throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                                "SQLite v3 store_header contains multiple rows");
        }
        if (id != schema::kStoreHeaderRowId) {
            throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                                "SQLite v3 store_header id must equal " +
                                    std::to_string(schema::kStoreHeaderRowId));
        }
        if (format_version != schema::kFormatVersion) {
            throw SqliteV3Error(SqliteV3ErrorReason::UnknownFormatVersion,
                                "Unsupported SQLite v3 store format_version: " +
                                    std::to_string(format_version));
        }
        if (metadata_version != schema::kMetadataVersion) {
            throw SqliteV3Error(SqliteV3ErrorReason::UnknownMetadataVersion,
                                "Unsupported SQLite v3 store metadata_version: " +
                                    std::to_string(metadata_version));
        }
        if (!record_v3::is_allowed_write_format(stored_write_format)) {
            throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                                "SQLite v3 store_header write_format is not declared: " +
                                    std::to_string(stored_write_format));
        }
        if (out_is_v3_write_format != nullptr) {
            *out_is_v3_write_format = (stored_write_format == schema::kV3WriteFormat);
        }
    }

    return read_codec_profile_table(db, sql, codec.rules());
}

record_v3::CodecProfileTable initialize_sqlite_v3_schema(
    sqlite3*                        db,
    const memory_v3::MemoryV3Codec& codec,
    const SqliteV3Statements&       sql,
    std::int64_t                    initial_write_format,
    bool*                           out_is_v3_write_format) {
    if (db == nullptr) {
        throw std::invalid_argument("initialize_sqlite_v3_schema requires a non-null sqlite3 handle");
    }

    const bool had_header   = sqlite_table_exists(db, sql.store_header_table);
    const bool had_profiles = sqlite_table_exists(db, sql.codec_profile_table);
    if (had_header != had_profiles) {
        throw SqliteV3Error(SqliteV3ErrorReason::CorruptStoreHeader,
                            "SQLite v3 store has inconsistent store_header and codec_profile presence");
    }

    for (const auto& ddl : sql.create_table_statements) {
        exec_sql(db, ddl);
    }
    for (const auto& ddl : sql.create_index_statements) {
        exec_sql(db, ddl);
    }

    if (had_header) {
        return verify_sqlite_v3_store_header_and_profiles(db, codec, sql, out_is_v3_write_format);
    }

    if (!record_v3::is_allowed_write_format(initial_write_format)) {
        throw SqliteV3Error(SqliteV3ErrorReason::InvalidWriteFormat,
                            "Unsupported SQLite v3 initial write_format: " +
                                std::to_string(initial_write_format));
    }

    {
        const ScopedStmt insert_hdr(db, sql.insert_store_header);
        bind_i64_signed(db, insert_hdr.get(), 1, schema::kFormatVersion);
        bind_i64_signed(db, insert_hdr.get(), 2, initial_write_format);
        bind_i64_signed(db, insert_hdr.get(), 3, schema::kMetadataVersion);
        insert_hdr.step_done();
        if (out_is_v3_write_format != nullptr) {
            *out_is_v3_write_format = (initial_write_format == schema::kV3WriteFormat);
        }
    }

    const auto configured = codec.profiles().profiles();
    for (std::size_t i = 0; i < configured.size(); ++i) {
        insert_codec_profile_row(db, sql, i, configured[i]);
    }
    return codec.profiles();
}

void register_sqlite_v3_writer_generation_function(sqlite3* db) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    constexpr int kFlags = SQLITE_UTF8
#ifdef SQLITE_INNOCUOUS
        | SQLITE_INNOCUOUS
#endif
        ;
    if (sqlite3_create_function_v2(
            db, std::string(schema::kWriterGenerationFunctionName).c_str(), 0, kFlags, nullptr,
            [](sqlite3_context* ctx, int, sqlite3_value**) {
                sqlite3_result_int64(ctx, schema::kWriterGeneration);
            },
            nullptr, nullptr, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite register writer generation function: ") + sqlite3_errmsg(db));
    }
}

void apply_and_verify_sqlite_foreign_keys(
    sqlite3*                            db,
    const std::function<void(sqlite3*)>& after_enable_hook) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    exec_sql(db, std::string(schema::kEnableForeignKeysSql));
    if (after_enable_hook) {
        after_enable_hook(db);
    }
    const ScopedStmt query(db, schema::kQueryForeignKeysSql);
    if (!query.step_row() ||
        sqlite3_column_type(query.get(), 0) != SQLITE_INTEGER ||
        sqlite3_column_int64(query.get(), 0) != 1) {
        throw SqliteV3Error(
            SqliteV3ErrorReason::ForeignKeysOff,
            "SQLite foreign_keys PRAGMA did not read back as ON");
    }
}

}  // namespace neograph::program::detail::sqlite_v3

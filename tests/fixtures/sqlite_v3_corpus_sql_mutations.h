#pragma once

#include "sqlite_v3_corpus_matrix.h"
#include "../../src/program/sqlite_v3_store_shadow.h"

#include <neograph/json.h>
#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::sqlite_v3::corpus {

inline constexpr std::uint64_t kCorpusSqlMutationSeed = 0x5633434F52505553ULL;

namespace detail_sql_mut {

struct SqlValue {
    int          type = SQLITE_NULL;
    std::int64_t i64  = 0;
    double       f64  = 0.0;
    std::string  bytes;

    static SqlValue null_val() { return SqlValue{SQLITE_NULL, 0, 0.0, {}}; }
    static SqlValue int_val(std::int64_t v) { return SqlValue{SQLITE_INTEGER, v, 0.0, {}}; }
    static SqlValue float_val(double v) { return SqlValue{SQLITE_FLOAT, 0, v, {}}; }
    static SqlValue text_val(std::string v) { return SqlValue{SQLITE_TEXT, 0, 0.0, std::move(v)}; }
    static SqlValue blob_val(std::string v) { return SqlValue{SQLITE_BLOB, 0, 0.0, std::move(v)}; }

    friend bool operator==(const SqlValue& a, const SqlValue& b) {
        if (a.type != b.type) {
            return false;
        }
        switch (a.type) {
            case SQLITE_NULL: return true;
            case SQLITE_INTEGER: return a.i64 == b.i64;
            case SQLITE_FLOAT: return a.f64 == b.f64;
            case SQLITE_TEXT:
            case SQLITE_BLOB: return a.bytes == b.bytes;
            default: return false;
        }
    }
};

struct SqlColSchema {
    std::string                name;
    std::string                type;
    bool                       inline_pk = false;
    bool                       not_null  = false;
    bool                       unique    = false;
    std::optional<std::string> default_expr;
    std::optional<std::string> check_expr;
};

struct SqlFkSchema {
    std::vector<std::string> columns;
    std::string              ref_table;
    std::vector<std::string> ref_columns;
};

struct SqlTableSchema {
    std::string                           name;
    bool                                  strict        = true;
    bool                                  without_rowid = false;
    std::vector<SqlColSchema>             columns;
    std::vector<std::string>              primary_key;
    std::vector<std::vector<std::string>> uniques;
    std::vector<SqlFkSchema>              foreign_keys;
    std::vector<std::string>              table_checks;
};

struct SqliteStatementRefused final : std::runtime_error {
    int         extended_errcode = 0;
    std::string sqlite_message;

    SqliteStatementRefused(int ext_rc, std::string msg)
        : std::runtime_error(msg), extended_errcode(ext_rc), sqlite_message(std::move(msg)) {}
};

class RawRwDb final {
public:
    explicit RawRwDb(const std::filesystem::path& path) {
        if (sqlite3_open_v2(path.c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            const std::string msg = db_ != nullptr ? sqlite3_errmsg(db_) : "sqlite3_open_v2 failed";
            if (db_ != nullptr) {
                sqlite3_close(db_);
                db_ = nullptr;
            }
            throw std::runtime_error("cannot open SQLite DB for mutation: " + msg);
        }
        sqlite3_extended_result_codes(db_, 1);
        sqlite3_exec(db_, "PRAGMA synchronous = OFF; PRAGMA journal_mode = MEMORY;", nullptr, nullptr, nullptr);
        SqliteStoreShadowAccess::register_writer_generation(db_);
    }
    ~RawRwDb() {
        if (db_ != nullptr) {
            sqlite3_close(db_);
        }
    }
    RawRwDb(const RawRwDb&)            = delete;
    RawRwDb& operator=(const RawRwDb&) = delete;

    [[nodiscard]] sqlite3* get() const noexcept { return db_; }

private:
    sqlite3* db_ = nullptr;
};

class StmtHandle final {
public:
    StmtHandle(sqlite3* db, std::string_view sql) : db_(db) {
        if (sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr) != SQLITE_OK) {
            throw std::runtime_error("SQLite prepare failed: " + std::string(sqlite3_errmsg(db_)) +
                                     " SQL=" + std::string(sql));
        }
    }
    ~StmtHandle() {
        if (stmt_ != nullptr) {
            sqlite3_finalize(stmt_);
        }
    }
    StmtHandle(const StmtHandle&)            = delete;
    StmtHandle& operator=(const StmtHandle&) = delete;

    [[nodiscard]] sqlite3_stmt* get() const noexcept { return stmt_; }

    bool step_row() const {
        const int rc = sqlite3_step(stmt_);
        if (rc == SQLITE_ROW) {
            return true;
        }
        if (rc == SQLITE_DONE) {
            return false;
        }
        const int         ext_rc = sqlite3_extended_errcode(db_);
        const std::string msg    = sqlite3_errmsg(db_);
        if ((ext_rc & 0xFF) == SQLITE_CONSTRAINT || (ext_rc & 0xFF) == SQLITE_MISMATCH) {
            throw SqliteStatementRefused(ext_rc, msg);
        }
        throw std::runtime_error("SQLite step failed: " + msg);
    }

    void step_done() const {
        if (step_row()) {
            throw std::runtime_error("expected SQLite statement to produce no rows");
        }
    }

private:
    sqlite3*      db_   = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
};

inline void exec_sql(sqlite3* db, std::string_view sql) {
    char*             err = nullptr;
    const std::string copy(sql);
    if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
        const std::string msg = err != nullptr ? err : sqlite3_errmsg(db);
        sqlite3_free(err);
        throw std::runtime_error("SQLite exec failed: " + msg + " SQL=" + copy);
    }
}

inline std::string quote_ident(std::string_view ident) {
    std::string out = "\"";
    for (const char ch : ident) {
        if (ch == '"') {
            out += "\"\"";
        } else {
            out.push_back(ch);
        }
    }
    out.push_back('"');
    return out;
}

inline std::string hex_encode(std::string_view bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out;
    out.reserve(bytes.size() * 2U);
    for (const unsigned char b : bytes) {
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

inline SqlValue read_sql_value(sqlite3_stmt* stmt, int col) {
    switch (sqlite3_column_type(stmt, col)) {
        case SQLITE_NULL: return SqlValue::null_val();
        case SQLITE_INTEGER: return SqlValue::int_val(sqlite3_column_int64(stmt, col));
        case SQLITE_FLOAT: return SqlValue::float_val(sqlite3_column_double(stmt, col));
        case SQLITE_TEXT: {
            const auto* ptr = reinterpret_cast<const char*>(sqlite3_column_text(stmt, col));
            const int   sz  = sqlite3_column_bytes(stmt, col);
            return SqlValue::text_val(
                std::string(ptr != nullptr ? ptr : "", sz > 0 ? static_cast<std::size_t>(sz) : 0U));
        }
        case SQLITE_BLOB: {
            const auto* ptr = static_cast<const char*>(sqlite3_column_blob(stmt, col));
            const int   sz  = sqlite3_column_bytes(stmt, col);
            return SqlValue::blob_val(
                std::string(ptr != nullptr ? ptr : "", sz > 0 ? static_cast<std::size_t>(sz) : 0U));
        }
        default: throw std::runtime_error("unsupported SQLite column type");
    }
}

inline void bind_sql_value(sqlite3* db, sqlite3_stmt* stmt, int idx, const SqlValue& val) {
    int rc = SQLITE_OK;
    switch (val.type) {
        case SQLITE_NULL: rc = sqlite3_bind_null(stmt, idx); break;
        case SQLITE_INTEGER: rc = sqlite3_bind_int64(stmt, idx, val.i64); break;
        case SQLITE_FLOAT: rc = sqlite3_bind_double(stmt, idx, val.f64); break;
        case SQLITE_TEXT:
            rc = sqlite3_bind_text(stmt, idx, val.bytes.empty() ? "" : val.bytes.data(),
                                   static_cast<int>(val.bytes.size()), SQLITE_TRANSIENT);
            break;
        case SQLITE_BLOB:
            rc = sqlite3_bind_blob(stmt, idx, val.bytes.empty() ? "" : val.bytes.data(),
                                   static_cast<int>(val.bytes.size()), SQLITE_TRANSIENT);
            break;
        default: throw std::runtime_error("cannot bind unsupported SqlValue type");
    }
    if (rc != SQLITE_OK) {
        throw std::runtime_error("sqlite3_bind failed: " + std::string(sqlite3_errmsg(db)));
    }
}

inline std::string describe_sql_value(const SqlValue& val) {
    switch (val.type) {
        case SQLITE_NULL: return "NULL";
        case SQLITE_INTEGER: return "int:" + std::to_string(val.i64);
        case SQLITE_FLOAT: {
            std::ostringstream oss;
            oss << "real:" << val.f64;
            return oss.str();
        }
        case SQLITE_TEXT: return "text:" + val.bytes;
        case SQLITE_BLOB: return "blob(" + std::to_string(val.bytes.size()) + "):" + hex_encode(val.bytes);
        default: return "unknown";
    }
}

inline const std::map<std::string, SqlTableSchema, std::less<>>& sql_schema_map() {
    static const std::map<std::string, SqlTableSchema, std::less<>> kMap = [] {
#if !defined(NEOGRAPH_SOURCE_DIR)
#error "NEOGRAPH_SOURCE_DIR must be defined"
#endif
        const std::filesystem::path schema_path =
            std::filesystem::path(NEOGRAPH_SOURCE_DIR) / "src" / "program" / "sqlite_v3_schema" /
            "sqlite_v3_schema.json";
        std::ifstream in(schema_path, std::ios::binary);
        if (!in) {
            throw std::runtime_error("cannot open SQLite v3 schema JSON: " + schema_path.string());
        }
        const json doc = json::parse(in);
        std::map<std::string, SqlTableSchema, std::less<>> out;
        for (const auto& tjson : doc.at("tables")) {
            SqlTableSchema tbl;
            tbl.name          = tjson.at("name").get<std::string>();
            tbl.strict        = tjson.at("strict").get<bool>();
            tbl.without_rowid = tjson.at("without_rowid").get<bool>();
            for (const auto& cjson : tjson.at("columns")) {
                SqlColSchema col;
                col.name      = cjson.at("name").get<std::string>();
                col.type      = cjson.at("type").get<std::string>();
                col.inline_pk = cjson.value("primary_key", false);
                col.not_null  = cjson.value("not_null", false);
                col.unique    = cjson.value("unique", false);
                if (cjson.contains("default") && !cjson.at("default").is_null()) {
                    const auto& dv = cjson.at("default");
                    col.default_expr = dv.is_string() ? dv.get<std::string>() : dv.dump();
                }
                if (cjson.contains("check") && cjson.at("check").is_string()) {
                    col.check_expr = cjson.at("check").get<std::string>();
                }
                tbl.columns.push_back(std::move(col));
            }
            for (const auto& pk : tjson.at("primary_key")) {
                tbl.primary_key.push_back(pk.get<std::string>());
            }
            for (const auto& uniq : tjson.at("unique")) {
                std::vector<std::string> ucols;
                for (const auto& c : uniq) {
                    ucols.push_back(c.get<std::string>());
                }
                tbl.uniques.push_back(std::move(ucols));
            }
            for (const auto& fkjson : tjson.at("foreign_keys")) {
                SqlFkSchema fk;
                fk.ref_table = fkjson.at("ref_table").get<std::string>();
                for (const auto& c : fkjson.at("columns")) {
                    fk.columns.push_back(c.get<std::string>());
                }
                for (const auto& c : fkjson.at("ref_columns")) {
                    fk.ref_columns.push_back(c.get<std::string>());
                }
                tbl.foreign_keys.push_back(std::move(fk));
            }
            for (const auto& chk : tjson.at("table_checks")) {
                tbl.table_checks.push_back(chk.get<std::string>());
            }
            out.emplace(tbl.name, std::move(tbl));
        }
        return out;
    }();
    return kMap;
}

inline const SqlTableSchema& require_table_schema(std::string_view name) {
    const auto& m  = sql_schema_map();
    const auto  it = m.find(name);
    if (it == m.end()) {
        throw std::runtime_error("missing SQL schema definition for table: " + std::string(name));
    }
    return it->second;
}

inline std::size_t require_col_index(const SqlTableSchema& tbl, std::string_view col_name) {
    for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
        if (tbl.columns[i].name == col_name) {
            return i;
        }
    }
    throw std::runtime_error("missing column " + std::string(col_name) + " in table " + tbl.name);
}

inline std::string join_quoted_cols(const std::vector<std::string>& cols) {
    std::string out;
    for (std::size_t i = 0; i < cols.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += quote_ident(cols[i]);
    }
    return out;
}

inline std::vector<std::vector<SqlValue>> select_rows_ordered(sqlite3*              db,
                                                              const SqlTableSchema& tbl,
                                                              std::string_view      where_clause = {}) {
    std::vector<std::string> col_names;
    col_names.reserve(tbl.columns.size());
    for (const auto& c : tbl.columns) {
        col_names.push_back(c.name);
    }
    std::string sql = "SELECT " + join_quoted_cols(col_names) + " FROM " + quote_ident(tbl.name);
    if (!where_clause.empty()) {
        sql += " WHERE " + std::string(where_clause);
    }
    if (!tbl.primary_key.empty()) {
        sql += " ORDER BY " + join_quoted_cols(tbl.primary_key);
    }
    sql += ";";

    StmtHandle                         stmt(db, sql);
    std::vector<std::vector<SqlValue>> rows;
    while (stmt.step_row()) {
        std::vector<SqlValue> row;
        row.reserve(tbl.columns.size());
        for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
            row.push_back(read_sql_value(stmt.get(), static_cast<int>(i)));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

inline std::string format_pk_key(const SqlTableSchema& tbl, const std::vector<SqlValue>& row) {
    std::string out;
    for (std::size_t i = 0; i < tbl.primary_key.size(); ++i) {
        if (i > 0) {
            out += ",";
        }
        const std::size_t cidx = require_col_index(tbl, tbl.primary_key[i]);
        out += tbl.primary_key[i] + "=" + describe_sql_value(row[cidx]);
    }
    return out;
}

inline std::string format_row_summary(const SqlTableSchema& tbl, const std::vector<SqlValue>& row) {
    std::string out = "{";
    for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
        if (i > 0) {
            out += ",";
        }
        out += tbl.columns[i].name + "=" + describe_sql_value(row[i]);
    }
    out += "}";
    return out;
}

inline std::string build_is_where_and_bind_list(const std::vector<std::string>& cols,
                                                const std::vector<SqlValue>&    vals,
                                                sqlite3*                        db,
                                                sqlite3_stmt*                   stmt,
                                                int                             start_param_idx) {
    (void)cols;
    for (std::size_t i = 0; i < vals.size(); ++i) {
        bind_sql_value(db, stmt, start_param_idx + static_cast<int>(i), vals[i]);
    }
    return {};
}

inline std::string build_cols_is_predicate(const std::vector<std::string>& cols, int start_param_idx) {
    std::string sql;
    for (std::size_t i = 0; i < cols.size(); ++i) {
        if (i > 0) {
            sql += " AND ";
        }
        sql += quote_ident(cols[i]) + " IS ?" + std::to_string(start_param_idx + static_cast<int>(i));
    }
    return sql;
}

inline void insert_row_values(sqlite3* db, const SqlTableSchema& tbl, const std::vector<SqlValue>& row) {
    std::vector<std::string> col_names;
    std::string              placeholders;
    col_names.reserve(tbl.columns.size());
    for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
        col_names.push_back(tbl.columns[i].name);
        if (i > 0) {
            placeholders += ", ";
        }
        placeholders += "?" + std::to_string(static_cast<int>(i + 1));
    }
    const std::string sql =
        "INSERT INTO " + quote_ident(tbl.name) + " (" + join_quoted_cols(col_names) + ") VALUES (" + placeholders + ");";
    StmtHandle stmt(db, sql);
    for (std::size_t i = 0; i < row.size(); ++i) {
        bind_sql_value(db, stmt.get(), static_cast<int>(i + 1), row[i]);
    }
    stmt.step_done();
}

inline void delete_row_exact(sqlite3* db, const SqlTableSchema& tbl, const std::vector<SqlValue>& row) {
    std::vector<std::string> col_names;
    col_names.reserve(tbl.columns.size());
    for (const auto& c : tbl.columns) {
        col_names.push_back(c.name);
    }
    const std::string sql =
        "DELETE FROM " + quote_ident(tbl.name) + " WHERE " + build_cols_is_predicate(col_names, 1) + ";";
    StmtHandle stmt(db, sql);
    for (std::size_t i = 0; i < row.size(); ++i) {
        bind_sql_value(db, stmt.get(), static_cast<int>(i + 1), row[i]);
    }
    stmt.step_done();
    if (sqlite3_changes(db) < 1) {
        throw std::runtime_error("DELETE matched 0 rows on table " + tbl.name);
    }
}

inline void delete_by_pk_values(sqlite3*                     db,
                                const SqlTableSchema&        tbl,
                                const std::vector<SqlValue>& full_row) {
    std::vector<SqlValue> pk_vals;
    pk_vals.reserve(tbl.primary_key.size());
    for (const auto& pkc : tbl.primary_key) {
        pk_vals.push_back(full_row[require_col_index(tbl, pkc)]);
    }
    const std::string sql =
        "DELETE FROM " + quote_ident(tbl.name) + " WHERE " + build_cols_is_predicate(tbl.primary_key, 1) + ";";
    StmtHandle stmt(db, sql);
    for (std::size_t i = 0; i < pk_vals.size(); ++i) {
        bind_sql_value(db, stmt.get(), static_cast<int>(i + 1), pk_vals[i]);
    }
    stmt.step_done();
    if (sqlite3_changes(db) < 1) {
        throw std::runtime_error("PK DELETE matched 0 rows on table " + tbl.name);
    }
}

inline void update_single_col_by_pk(sqlite3*                     db,
                                    const SqlTableSchema&        tbl,
                                    const std::vector<SqlValue>& orig_row,
                                    std::string_view             col_name,
                                    const SqlValue&              new_val) {
    std::vector<SqlValue> pk_vals;
    pk_vals.reserve(tbl.primary_key.size());
    for (const auto& pkc : tbl.primary_key) {
        pk_vals.push_back(orig_row[require_col_index(tbl, pkc)]);
    }
    const std::string sql = "UPDATE " + quote_ident(tbl.name) + " SET " + quote_ident(col_name) + " = ?1 WHERE " +
                            build_cols_is_predicate(tbl.primary_key, 2) + ";";
    StmtHandle stmt(db, sql);
    bind_sql_value(db, stmt.get(), 1, new_val);
    for (std::size_t i = 0; i < pk_vals.size(); ++i) {
        bind_sql_value(db, stmt.get(), static_cast<int>(2 + i), pk_vals[i]);
    }
    stmt.step_done();
    if (sqlite3_changes(db) < 1) {
        throw std::runtime_error("PK UPDATE matched 0 rows on table " + tbl.name + "." + std::string(col_name));
    }
}

inline void update_two_cols_by_pk(sqlite3*                     db,
                                  const SqlTableSchema&        tbl,
                                  const std::vector<SqlValue>& orig_row,
                                  std::string_view             col_a,
                                  const SqlValue&              val_a,
                                  std::string_view             col_b,
                                  const SqlValue&              val_b) {
    std::vector<SqlValue> pk_vals;
    pk_vals.reserve(tbl.primary_key.size());
    for (const auto& pkc : tbl.primary_key) {
        pk_vals.push_back(orig_row[require_col_index(tbl, pkc)]);
    }
    const std::string sql = "UPDATE " + quote_ident(tbl.name) + " SET " + quote_ident(col_a) + " = ?1, " +
                            quote_ident(col_b) + " = ?2 WHERE " +
                            build_cols_is_predicate(tbl.primary_key, 3) + ";";
    StmtHandle stmt(db, sql);
    bind_sql_value(db, stmt.get(), 1, val_a);
    bind_sql_value(db, stmt.get(), 2, val_b);
    for (std::size_t i = 0; i < pk_vals.size(); ++i) {
        bind_sql_value(db, stmt.get(), static_cast<int>(3 + i), pk_vals[i]);
    }
    stmt.step_done();
    if (sqlite3_changes(db) < 1) {
        throw std::runtime_error("PK 2-col UPDATE matched 0 rows on table " + tbl.name + "." + std::string(col_a));
    }
}

inline std::int64_t query_max_int_plus(sqlite3* db, std::string_view table, std::string_view col, std::int64_t delta) {
    const std::string sql = "SELECT COALESCE(MAX(" + quote_ident(col) + "), 0) FROM " + quote_ident(table) + ";";
    StmtHandle        stmt(db, sql);
    if (!stmt.step_row()) {
        return delta;
    }
    return sqlite3_column_int64(stmt.get(), 0) + delta;
}

inline std::vector<SqlValue> make_poisoned_row(const SqlTableSchema& tbl, std::vector<SqlValue> orig_row) {
    const auto set_if_present = [&](std::string_view col_name, SqlValue val) {
        for (std::size_t i = 0; i < tbl.columns.size(); ++i) {
            if (tbl.columns[i].name == col_name) {
                orig_row[i] = std::move(val);
            }
        }
    };
    if (tbl.name == "store_header") {
        set_if_present("format_version", SqlValue::int_val(-99));
        set_if_present("metadata_version", SqlValue::int_val(-99));
    } else if (tbl.name == "codec_profile") {
        set_if_present("container_version", SqlValue::int_val(-99));
    } else if (tbl.name == "owner" || tbl.name == "lineage" || tbl.name == "run") {
        set_if_present("ordinal", SqlValue::int_val(-99));
    } else if (tbl.name == "run_ref" || tbl.name == "lineage_ref" || tbl.name == "relation_ref") {
        set_if_present("sequence", SqlValue::int_val(999999));
        set_if_present("head_id", SqlValue::text_val("corpus-poisoned-head"));
    } else if (tbl.name == "run_segment" || tbl.name == "lineage_segment" || tbl.name == "relation_segment") {
        set_if_present("header", SqlValue::blob_val("\xff"));
    } else if (tbl.name == "effect_id_index" || tbl.name == "capsule_index" || tbl.name == "synthesis_head_index" ||
               tbl.name == "child_index") {
        set_if_present("sequence", SqlValue::int_val(-99));
    } else if (tbl.name == "generation_index") {
        set_if_present("lineage_segment_sequence", SqlValue::int_val(-99));
        set_if_present("run_segment_sequence", SqlValue::int_val(-99));
    } else if (tbl.name == "gc_state" || tbl.name == "segment_edge" || tbl.name == "reencoded_stream") {
        set_if_present("owner_ordinal", SqlValue::int_val(-99));
    } else if (tbl.name == "shared_blob" || tbl.name == "segment_blob_edge") {
        set_if_present("owner_ordinal", SqlValue::int_val(999999));
    } else if (tbl.name == "migration_state") {
        set_if_present("status", SqlValue::int_val(-99));
    }
    return orig_row;
}

inline PoisonProbeHook make_poison_hook(
    const SqlTableSchema&                tbl,
    std::optional<std::vector<SqlValue>> target_to_delete_in_mutated,
    std::vector<SqlValue>                orig_row,
    std::optional<std::vector<SqlValue>> extra_to_delete_in_mutated = std::nullopt) {
    PoisonProbeHook hook;
    hook.table     = tbl.name;
    hook.cache_key = tbl.name + ":" + format_pk_key(tbl, orig_row);
    if (target_to_delete_in_mutated.has_value()) {
        hook.cache_key += "|del=" + format_row_summary(tbl, *target_to_delete_in_mutated);
    }
    if (extra_to_delete_in_mutated.has_value()) {
        hook.cache_key += "|extra=" + format_row_summary(tbl, *extra_to_delete_in_mutated);
    }
    hook.apply_poison = [tbl,
                         del_row = std::move(target_to_delete_in_mutated),
                         extra_del_row = std::move(extra_to_delete_in_mutated),
                         poison_row = make_poisoned_row(tbl, std::move(orig_row))](
                            const std::filesystem::path& poison_db) {
        RawRwDb db(poison_db);
        exec_sql(db.get(), "PRAGMA foreign_keys = OFF;");
        if (del_row.has_value()) {
            delete_row_exact(db.get(), tbl, *del_row);
        }
        if (extra_del_row.has_value() && (!del_row.has_value() || *extra_del_row != *del_row)) {
            delete_row_exact(db.get(), tbl, *extra_del_row);
        }
        insert_row_values(db.get(), tbl, poison_row);
    };
    return hook;
}

inline PoisonProbeHook make_duplicate_row_poison_hook(
    const SqlTableSchema& tbl,
    std::vector<SqlValue> dup_row) {
    PoisonProbeHook hook;
    hook.table        = tbl.name;
    hook.cache_key    = "dup:" + tbl.name + ":" + format_row_summary(tbl, dup_row);
    auto poison_row   = make_poisoned_row(tbl, dup_row);
    hook.apply_poison = [tbl, del_dup = std::move(dup_row), poison_row = std::move(poison_row)](
                            const std::filesystem::path& poison_db) {
        RawRwDb db(poison_db);
        exec_sql(db.get(), "PRAGMA foreign_keys = OFF;");
        delete_row_exact(db.get(), tbl, del_dup);
        insert_row_values(db.get(), tbl, poison_row);
    };
    return hook;
}

inline std::string join_plain_cols(const std::vector<std::string>& cols) {
    std::string out;
    for (std::size_t i = 0; i < cols.size(); ++i) {
        if (i > 0) {
            out += ",";
        }
        out += cols[i];
    }
    return out;
}

}  // namespace detail_sql_mut

inline std::string describe_sql_operator_name(const InvariantEntry& invariant) {
    if (!invariant.sql.has_value()) {
        throw std::invalid_argument("describe_sql_operator_name requires a SqlSchema invariant");
    }
    const SqlConstraintTarget& t = *invariant.sql;
    switch (t.kind) {
        case SqlConstraintKind::RowPresent: return "RowPresent(" + t.table + ")";
        case SqlConstraintKind::PrimaryKey:
            return "PrimaryKey(" + t.table + ":" + detail_sql_mut::join_plain_cols(t.key_columns) + ")";
        case SqlConstraintKind::ColumnType:
            return "ColumnType(" + t.table + "." + t.column + ":" + t.declared_type + ")";
        case SqlConstraintKind::ColumnNotNull: return "ColumnNotNull(" + t.table + "." + t.column + ")";
        case SqlConstraintKind::ColumnUnique: return "ColumnUnique(" + t.table + "." + t.column + ")";
        case SqlConstraintKind::ColumnCheck: return "ColumnCheck(" + t.table + "." + t.column + ")";
        case SqlConstraintKind::CompositeUnique:
            return "CompositeUnique(" + t.table + ":" + detail_sql_mut::join_plain_cols(t.key_columns) + ")";
        case SqlConstraintKind::ForeignKey:
            return "ForeignKey(" + t.table + "." + detail_sql_mut::join_plain_cols(t.key_columns) + "->" +
                   t.ref_table + ")";
        case SqlConstraintKind::TableCheck: return "TableCheck(" + t.table + ":" + t.check_expr + ")";
    }
    throw std::runtime_error("unhandled SqlConstraintKind");
}

struct AppliedSqlMutation {
    MutationRecord                 record;
    PoisonProbeHook                poison_hook;
    std::optional<DatabaseRefusal> refused_by_db;
};

/// Mutates a clean database file on disk to violate exactly one declared SQL-schema invariant.
inline AppliedSqlMutation apply_sql_schema_mutation(const InvariantEntry&        invariant,
                                                    const std::filesystem::path& target_db) {
    if (invariant.source != InvariantSource::SqlSchema || !invariant.sql.has_value()) {
        throw std::invalid_argument("apply_sql_schema_mutation requires a SqlSchema invariant");
    }

    const SqlConstraintTarget&            target = *invariant.sql;
    const detail_sql_mut::SqlTableSchema& tbl    = detail_sql_mut::require_table_schema(target.table);
    detail_sql_mut::RawRwDb               db(target_db);
    detail_sql_mut::exec_sql(db.get(), "PRAGMA foreign_keys = OFF;");

    AppliedSqlMutation out;
    out.record.table = tbl.name;

    const auto run_stmt_checking_db_refusal = [&](auto&& fn) -> bool {
        try {
            fn();
            return true;
        } catch (const detail_sql_mut::SqliteStatementRefused& err) {
            out.refused_by_db = DatabaseRefusal{err.extended_errcode, err.sqlite_message};
            return false;
        }
    };

    switch (target.kind) {
        case SqlConstraintKind::RowPresent: {
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for RowPresent on table " + tbl.name);
            }
            const auto& row = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = "*";
            out.record.old_value = detail_sql_mut::format_row_summary(tbl, row);
            out.record.new_value = "<deleted>";
            if (!run_stmt_checking_db_refusal([&] { detail_sql_mut::delete_by_pk_values(db.get(), tbl, row); })) {
                return out;
            }
            out.poison_hook = detail_sql_mut::make_poison_hook(tbl, std::nullopt, row);
            return out;
        }

        case SqlConstraintKind::ForeignKey: {
            const detail_sql_mut::SqlFkSchema* fk = nullptr;
            for (const auto& candidate : tbl.foreign_keys) {
                if (candidate.ref_table == target.ref_table && candidate.columns == target.key_columns) {
                    fk = &candidate;
                    break;
                }
            }
            if (fk == nullptr || fk->columns.empty() || fk->ref_columns.empty()) {
                throw std::runtime_error("missing FK descriptor for " + invariant.id);
            }
            const std::string& fk_col  = fk->columns.back();
            const std::string& ref_col = fk->ref_columns.back();
            const std::size_t  cidx    = detail_sql_mut::require_col_index(tbl, fk_col);
            const auto         rows =
                detail_sql_mut::select_rows_ordered(db.get(), tbl, detail_sql_mut::quote_ident(fk_col) + " IS NOT NULL");
            if (rows.empty()) {
                throw std::runtime_error("no non-null rows available for ForeignKey on " + tbl.name + "." + fk_col);
            }
            const auto&                  row = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const detail_sql_mut::SqlValue new_val =
                (tbl.name == "segment_blob_edge" && fk->ref_table == "shared_blob")
                    ? detail_sql_mut::SqlValue::blob_val(std::string(32, '\xee'))
                    : detail_sql_mut::SqlValue::int_val(
                          detail_sql_mut::query_max_int_plus(db.get(), fk->ref_table, ref_col, 100));

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = fk_col;
            out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
            out.record.new_value = detail_sql_mut::describe_sql_value(new_val);

            auto updated_row = row;
            updated_row[cidx] = new_val;
            if (tbl.name == "segment_edge" && fk->ref_table != "owner") {
                const std::size_t dst_seq_idx = detail_sql_mut::require_col_index(tbl, "dst_sequence");
                updated_row[dst_seq_idx]      = new_val;
                if (!run_stmt_checking_db_refusal([&] {
                        detail_sql_mut::update_two_cols_by_pk(db.get(), tbl, row, "dst_sequence", new_val, fk_col,
                                                              new_val);
                    })) {
                    return out;
                }
            } else if (!run_stmt_checking_db_refusal([&] {
                           detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, fk_col, new_val);
                       })) {
                return out;
            }
            out.poison_hook = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
            return out;
        }

        case SqlConstraintKind::ColumnCheck: {
            std::string filter;
            if (tbl.name == "run_ref" && target.column == "sequence") {
                filter = detail_sql_mut::quote_ident("lease_segment_sequence") + " IS NULL AND " +
                         detail_sql_mut::quote_ident("latest_command_sequence") + " IS NULL";
            }
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl, filter);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for ColumnCheck on " + tbl.name + "." + target.column);
            }
            const auto&       row  = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const std::size_t cidx = detail_sql_mut::require_col_index(tbl, target.column);

            detail_sql_mut::SqlValue new_val;
            if (target.column == "digest" || target.column == "blob_digest") {
                new_val = detail_sql_mut::SqlValue::blob_val(std::string(1, '\x01'));
            } else if (target.column == "sequence" || target.column == "src_sequence" ||
                       target.column == "dst_sequence" || target.column == "head_sequence" ||
                       target.column == "initial_sequence" || target.column == "owner_ordinal" ||
                       target.column == "src_subject_ordinal" || target.column == "raw_bytes_len") {
                new_val = detail_sql_mut::SqlValue::int_val(0);
            } else if (target.column == "gc_epoch" || target.column == "pass_count" ||
                       target.column == "reencoded_runs" || target.column == "reencoded_lineages" ||
                       target.column == "reencoded_relations" || target.column == "skipped_live" ||
                       target.column == "skipped_seeded" || target.column == "max_rel_depth") {
                new_val = detail_sql_mut::SqlValue::int_val(-1);
            } else if (target.column == "write_format" || target.column == "src_stream_kind" ||
                       target.column == "dst_stream_kind" || target.column == "edge_kind" ||
                       target.column == "status" || target.column == "stream_kind") {
                new_val = detail_sql_mut::SqlValue::int_val(99);
            } else {
                new_val = detail_sql_mut::SqlValue::int_val(2);
            }

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = target.column;
            out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
            out.record.new_value = detail_sql_mut::describe_sql_value(new_val);

            if (!run_stmt_checking_db_refusal([&] {
                    detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, target.column, new_val);
                })) {
                return out;
            }

            auto updated_row  = row;
            updated_row[cidx] = new_val;
            out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
            return out;
        }

        case SqlConstraintKind::TableCheck: {
            std::optional<std::size_t> chk_idx;
            for (std::size_t ci = 0; ci < tbl.table_checks.size(); ++ci) {
                if (tbl.table_checks[ci] == target.check_expr) {
                    chk_idx = ci;
                    break;
                }
            }
            if (!chk_idx.has_value()) {
                throw std::runtime_error("unsupported TableCheck target: " + invariant.id);
            }
            if (tbl.name == "segment_edge") {
                std::int64_t kind_val = 0;
                std::string  ord_col;
                std::string  seq_col;
                if (target.check_expr.find("dst_run_ordinal") != std::string::npos) {
                    kind_val = 1;
                    ord_col  = "dst_run_ordinal";
                    seq_col  = "dst_run_sequence";
                } else if (target.check_expr.find("dst_relation_parent_ordinal") != std::string::npos) {
                    kind_val = 2;
                    ord_col  = "dst_relation_parent_ordinal";
                    seq_col  = "dst_relation_sequence";
                } else if (target.check_expr.find("dst_lineage_ordinal") != std::string::npos) {
                    kind_val = 3;
                    ord_col  = "dst_lineage_ordinal";
                    seq_col  = "dst_lineage_sequence";
                } else {
                    throw std::runtime_error("unsupported segment_edge TableCheck: " + invariant.id);
                }

                if (target.check_expr.find("IS NOT NULL AND") != std::string::npos) {
                    const std::string filter = detail_sql_mut::quote_ident("dst_stream_kind") + " = " +
                                               std::to_string(kind_val);
                    const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl, filter);
                    if (rows.empty()) {
                        throw std::runtime_error("no rows available for segment_edge TableCheck on " + invariant.id);
                    }
                    const auto&       row = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
                    const std::size_t oidx = detail_sql_mut::require_col_index(tbl, ord_col);
                    const std::size_t sidx = detail_sql_mut::require_col_index(tbl, seq_col);
                    out.record.key         = detail_sql_mut::format_pk_key(tbl, row);
                    out.record.column      = ord_col + "," + seq_col;
                    out.record.old_value   = detail_sql_mut::describe_sql_value(row[oidx]) + "," +
                                             detail_sql_mut::describe_sql_value(row[sidx]);
                    out.record.new_value   = "NULL,NULL";
                    if (!run_stmt_checking_db_refusal([&] {
                            detail_sql_mut::update_two_cols_by_pk(
                                db.get(), tbl, row, ord_col, detail_sql_mut::SqlValue::null_val(), seq_col,
                                detail_sql_mut::SqlValue::null_val());
                        })) {
                        return out;
                    }
                    auto updated_row  = row;
                    updated_row[oidx] = detail_sql_mut::SqlValue::null_val();
                    updated_row[sidx] = detail_sql_mut::SqlValue::null_val();
                    out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
                    return out;
                }

                const bool        is_null_pair = (target.check_expr.find("IS NULL) = (") != std::string::npos);
                const std::string filter       = detail_sql_mut::quote_ident("dst_stream_kind") +
                                           (is_null_pair ? " != " : " = ") + std::to_string(kind_val);
                const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl, filter);
                if (rows.empty()) {
                    throw std::runtime_error("no rows available for segment_edge TableCheck on " + invariant.id);
                }
                const auto&                    row  = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
                const std::string&             col_name = is_null_pair ? ord_col : seq_col;
                const std::size_t              cidx     = detail_sql_mut::require_col_index(tbl, col_name);
                const std::size_t              dseq_idx = detail_sql_mut::require_col_index(tbl, "dst_sequence");
                const detail_sql_mut::SqlValue new_val =
                    detail_sql_mut::SqlValue::int_val(is_null_pair ? 1 : (row[dseq_idx].i64 + 1));

                out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
                out.record.column    = col_name;
                out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
                out.record.new_value = detail_sql_mut::describe_sql_value(new_val);
                if (!run_stmt_checking_db_refusal([&] {
                        detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, col_name, new_val);
                    })) {
                    return out;
                }
                auto updated_row  = row;
                updated_row[cidx] = new_val;
                out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
                return out;
            }
            if (tbl.name == "reencoded_stream") {
                const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
                if (rows.empty()) {
                    throw std::runtime_error("no rows available for reencoded_stream TableCheck on " + invariant.id);
                }
                const auto& row      = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
                const std::size_t hidx = detail_sql_mut::require_col_index(tbl, "head_sequence");
                const std::size_t iidx = detail_sql_mut::require_col_index(tbl, "initial_sequence");
                const detail_sql_mut::SqlValue new_val = detail_sql_mut::SqlValue::int_val(row[hidx].i64 + 1);
                out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
                out.record.column    = "initial_sequence";
                out.record.old_value = detail_sql_mut::describe_sql_value(row[iidx]);
                out.record.new_value = detail_sql_mut::describe_sql_value(new_val);
                if (!run_stmt_checking_db_refusal([&] {
                        detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, "initial_sequence", new_val);
                    })) {
                    return out;
                }
                auto updated_row  = row;
                updated_row[iidx] = new_val;
                out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
                return out;
            }
            if (tbl.name == "shared_blob") {
                const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
                if (rows.empty()) {
                    throw std::runtime_error("no rows available for shared_blob TableCheck on " + invariant.id);
                }
                const auto&       row  = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
                const std::size_t ridx = detail_sql_mut::require_col_index(tbl, "raw_bytes_len");
                const detail_sql_mut::SqlValue new_val = detail_sql_mut::SqlValue::int_val(row[ridx].i64 + 1);
                out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
                out.record.column    = "raw_bytes_len";
                out.record.old_value = detail_sql_mut::describe_sql_value(row[ridx]);
                out.record.new_value = detail_sql_mut::describe_sql_value(new_val);
                if (!run_stmt_checking_db_refusal([&] {
                        detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, "raw_bytes_len", new_val);
                    })) {
                    return out;
                }
                auto updated_row  = row;
                updated_row[ridx] = new_val;
                out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
                return out;
            }
            if (tbl.name != "run_ref") {
                throw std::runtime_error("unsupported TableCheck target: " + invariant.id);
            }

            std::string filter;
            std::string col_name;
            bool        set_null = false;
            if (target.check_expr.find("lease_id") != std::string::npos) {
                col_name = "lease_segment_sequence";
                set_null = true;
                filter   = detail_sql_mut::quote_ident("lease_id") + " IS NOT NULL AND " +
                         detail_sql_mut::quote_ident("lease_segment_sequence") + " IS NOT NULL";
            } else if (target.check_expr.find("lease_segment_sequence") != std::string::npos) {
                col_name = "lease_segment_sequence";
                filter   = detail_sql_mut::quote_ident("lease_segment_sequence") + " IS NOT NULL";
            } else {
                col_name = "latest_command_sequence";
                filter   = detail_sql_mut::quote_ident("latest_command_sequence") + " IS NOT NULL";
            }

            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl, filter);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for TableCheck on " + invariant.id);
            }
            const auto&                    row     = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const std::size_t              seq_idx = detail_sql_mut::require_col_index(tbl, "sequence");
            const std::size_t              cidx    = detail_sql_mut::require_col_index(tbl, col_name);
            const detail_sql_mut::SqlValue new_val =
                set_null ? detail_sql_mut::SqlValue::null_val()
                         : detail_sql_mut::SqlValue::int_val(row[seq_idx].i64 + 5);

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = col_name;
            out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
            out.record.new_value = detail_sql_mut::describe_sql_value(new_val);

            if (!run_stmt_checking_db_refusal([&] {
                    detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, col_name, new_val);
                })) {
                return out;
            }

            auto updated_row  = row;
            updated_row[cidx] = new_val;
            out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
            return out;
        }

        case SqlConstraintKind::ColumnNotNull: {
            std::string filter;
            if (tbl.name == "run_ref" && target.column == "sequence") {
                filter = detail_sql_mut::quote_ident("lease_segment_sequence") + " IS NULL AND " +
                         detail_sql_mut::quote_ident("latest_command_sequence") + " IS NULL";
            }
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl, filter);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for ColumnNotNull on " + tbl.name + "." + target.column);
            }
            const auto&                    row     = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const std::size_t              cidx    = detail_sql_mut::require_col_index(tbl, target.column);
            const detail_sql_mut::SqlValue new_val = detail_sql_mut::SqlValue::null_val();

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = target.column;
            out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
            out.record.new_value = detail_sql_mut::describe_sql_value(new_val);

            if (!run_stmt_checking_db_refusal([&] {
                    detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, target.column, new_val);
                })) {
                return out;
            }

            auto updated_row  = row;
            updated_row[cidx] = new_val;
            out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
            return out;
        }

        case SqlConstraintKind::ColumnType: {
            auto rows = detail_sql_mut::select_rows_ordered(
                db.get(), tbl, detail_sql_mut::quote_ident(target.column) + " IS NOT NULL");
            if (rows.empty()) {
                rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
            }
            if (rows.empty()) {
                throw std::runtime_error("no rows available for ColumnType on " + tbl.name + "." + target.column);
            }
            const auto&       row  = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const std::size_t cidx = detail_sql_mut::require_col_index(tbl, target.column);

            detail_sql_mut::SqlValue new_val;
            if (tbl.name == "run_ref" &&
                (target.column == "lease_segment_sequence" || target.column == "latest_command_sequence")) {
                new_val = detail_sql_mut::SqlValue::float_val(0.5);
            } else if (target.declared_type == "INTEGER") {
                new_val = detail_sql_mut::SqlValue::text_val("corpus-wrong-type");
            } else if (target.declared_type == "TEXT") {
                new_val = detail_sql_mut::SqlValue::blob_val(std::string("\x01\x02", 2));
            } else {
                new_val = detail_sql_mut::SqlValue::int_val(12345);
            }

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = target.column;
            out.record.old_value = detail_sql_mut::describe_sql_value(row[cidx]);
            out.record.new_value = detail_sql_mut::describe_sql_value(new_val);

            if (!run_stmt_checking_db_refusal([&] {
                    detail_sql_mut::update_single_col_by_pk(db.get(), tbl, row, target.column, new_val);
                })) {
                return out;
            }

            auto updated_row  = row;
            updated_row[cidx] = new_val;
            out.poison_hook   = detail_sql_mut::make_poison_hook(tbl, std::move(updated_row), row);
            return out;
        }

        case SqlConstraintKind::ColumnUnique: {
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for ColumnUnique on " + tbl.name);
            }
            const auto&        row     = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            const std::size_t  ord_idx = detail_sql_mut::require_col_index(tbl, "ordinal");
            const std::size_t  cidx    = detail_sql_mut::require_col_index(tbl, target.column);
            const std::int64_t new_ord = detail_sql_mut::query_max_int_plus(db.get(), tbl.name, "ordinal", 1);

            auto dup_row     = row;
            dup_row[ord_idx] = detail_sql_mut::SqlValue::int_val(new_ord);

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = target.column;
            out.record.old_value = "unique(" + detail_sql_mut::describe_sql_value(row[cidx]) + ")";
            out.record.new_value = "dup(" + detail_sql_mut::format_pk_key(tbl, dup_row) + "," +
                                   detail_sql_mut::describe_sql_value(dup_row[cidx]) + ")";

            if (!run_stmt_checking_db_refusal([&] { detail_sql_mut::insert_row_values(db.get(), tbl, dup_row); })) {
                return out;
            }
            out.poison_hook = detail_sql_mut::make_duplicate_row_poison_hook(tbl, dup_row);
            return out;
        }

        case SqlConstraintKind::CompositeUnique: {
            std::optional<std::size_t> u_idx;
            for (std::size_t ui = 0; ui < tbl.uniques.size(); ++ui) {
                if (tbl.uniques[ui] == target.key_columns) {
                    u_idx = ui;
                    break;
                }
            }
            if (!u_idx.has_value()) {
                throw std::runtime_error("missing CompositeUnique descriptor for " + invariant.id);
            }
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for CompositeUnique on " + tbl.name);
            }
            const auto& row     = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            auto        dup_row = row;

            const bool contains_ordinal =
                std::find(target.key_columns.begin(), target.key_columns.end(), "ordinal") !=
                target.key_columns.end();
            const std::size_t ord_idx = detail_sql_mut::require_col_index(tbl, "ordinal");
            if (contains_ordinal) {
                const std::string id_col = tbl.name == "lineage" ? "lineage_id" : "run_id";
                const std::size_t id_idx = detail_sql_mut::require_col_index(tbl, id_col);
                dup_row[id_idx]          = detail_sql_mut::SqlValue::text_val(row[id_idx].bytes + "-uc-dup");
            } else {
                dup_row[ord_idx] = detail_sql_mut::SqlValue::int_val(
                    detail_sql_mut::query_max_int_plus(db.get(), tbl.name, "ordinal", 1));
            }
            if (tbl.name == "run") {
                dup_row[detail_sql_mut::require_col_index(tbl, "lineage_ordinal")] =
                    detail_sql_mut::SqlValue::null_val();
            }

            std::string ucols_str;
            std::string uvals_str;
            for (std::size_t i = 0; i < target.key_columns.size(); ++i) {
                if (i > 0) {
                    ucols_str += ",";
                    uvals_str += ",";
                }
                ucols_str += target.key_columns[i];
                uvals_str += detail_sql_mut::describe_sql_value(
                    row[detail_sql_mut::require_col_index(tbl, target.key_columns[i])]);
            }

            out.record.key       = detail_sql_mut::format_pk_key(tbl, row);
            out.record.column    = ucols_str;
            out.record.old_value = "unique(" + uvals_str + ")";
            out.record.new_value = "dup(" + detail_sql_mut::format_pk_key(tbl, dup_row) + ":" + uvals_str + ")";

            if (!run_stmt_checking_db_refusal([&] { detail_sql_mut::insert_row_values(db.get(), tbl, dup_row); })) {
                return out;
            }
            out.poison_hook = detail_sql_mut::make_duplicate_row_poison_hook(tbl, dup_row);
            return out;
        }

        case SqlConstraintKind::PrimaryKey: {
            const auto rows = detail_sql_mut::select_rows_ordered(db.get(), tbl);
            if (rows.empty()) {
                throw std::runtime_error("no rows available for PrimaryKey on " + tbl.name);
            }
            const auto& row     = rows[corpus_choice_index(invariant.id, kCorpusSqlMutationSeed, rows.size())];
            auto        dup_row = row;

            if (tbl.name == "owner") {
                const std::size_t sidx = detail_sql_mut::require_col_index(tbl, "owner_scope");
                dup_row[sidx]          = detail_sql_mut::SqlValue::text_val(row[sidx].bytes + "-pk-dup");
            } else if (tbl.name == "lineage" || tbl.name == "run") {
                const std::size_t oidx = detail_sql_mut::require_col_index(tbl, "owner_ordinal");
                detail_sql_mut::StmtHandle other_stmt(
                    db.get(), "SELECT ordinal FROM owner WHERE ordinal != ?1 ORDER BY ordinal LIMIT 1;");
                detail_sql_mut::bind_sql_value(db.get(), other_stmt.get(), 1, row[oidx]);
                if (!other_stmt.step_row()) {
                    throw std::runtime_error("need at least 2 owners to duplicate " + tbl.name + " PK cleanly");
                }
                dup_row[oidx] = detail_sql_mut::SqlValue::int_val(sqlite3_column_int64(other_stmt.get(), 0));
                const std::string id_col = tbl.name == "lineage" ? "lineage_id" : "run_id";
                const std::size_t id_idx = detail_sql_mut::require_col_index(tbl, id_col);
                dup_row[id_idx]          = detail_sql_mut::SqlValue::text_val(row[id_idx].bytes + "-pk-dup");
                if (tbl.name == "run") {
                    dup_row[detail_sql_mut::require_col_index(tbl, "lineage_ordinal")] =
                        detail_sql_mut::SqlValue::null_val();
                }
            }

            std::string pk_cols_str;
            for (std::size_t i = 0; i < tbl.primary_key.size(); ++i) {
                if (i > 0) {
                    pk_cols_str += ",";
                }
                pk_cols_str += tbl.primary_key[i];
            }
            const std::string pk_str = detail_sql_mut::format_pk_key(tbl, row);

            out.record.key       = pk_str;
            out.record.column    = pk_cols_str;
            out.record.old_value = "unique_pk(" + pk_str + ")";
            out.record.new_value = "dup_pk(" + detail_sql_mut::format_row_summary(tbl, dup_row) + ")";

            if (!run_stmt_checking_db_refusal([&] { detail_sql_mut::insert_row_values(db.get(), tbl, dup_row); })) {
                return out;
            }
            out.poison_hook = detail_sql_mut::make_duplicate_row_poison_hook(tbl, dup_row);
            return out;
        }
    }
    throw std::runtime_error("unhandled SqlConstraintKind");
}

}  // namespace neograph::program::detail::sqlite_v3::corpus

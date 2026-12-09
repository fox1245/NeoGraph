#include "sqlite_v3_writer.h"

#include "sqlite_statement_cache.h"
#include "sqlite_v3_error.h"

#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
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

    void exec_done() const {
        const int rc = sqlite3_step(statement_.get());
        if (rc != SQLITE_DONE) {
            throw std::runtime_error(sqlite3_errmsg(db_));
        }
    }

    [[nodiscard]] bool exec_done_or_fk_conflict() const {
        const int rc = sqlite3_step(statement_.get());
        if (rc == SQLITE_DONE) return true;
        const int ext = sqlite3_extended_errcode(db_);
        if (rc == SQLITE_CONSTRAINT && ext == SQLITE_CONSTRAINT_FOREIGNKEY) {
            return false;
        }
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

    enum class InsertStatus : std::uint8_t {
        Inserted,
        PrimaryKeyConflict,
        UniqueKeyConflict,
        ForeignKeyConflict,
    };

    [[nodiscard]] InsertStatus exec_insert() const {
        const int rc = sqlite3_step(statement_.get());
        if (rc == SQLITE_DONE) return InsertStatus::Inserted;
        const int ext = sqlite3_extended_errcode(db_);
        if (rc == SQLITE_CONSTRAINT) {
            if (ext == SQLITE_CONSTRAINT_PRIMARYKEY) return InsertStatus::PrimaryKeyConflict;
            if (ext == SQLITE_CONSTRAINT_UNIQUE) return InsertStatus::UniqueKeyConflict;
            if (ext == SQLITE_CONSTRAINT_FOREIGNKEY) return InsertStatus::ForeignKeyConflict;
        }
        throw std::runtime_error(sqlite3_errmsg(db_));
    }

private:
    sqlite3*        db_ = nullptr;
    PooledStatement statement_;
};

sqlite3_int64 to_i64(std::uint64_t value) {
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        throw SqliteV3Error(SqliteV3ErrorReason::IntegerOutOfRange,
                            "value exceeds signed 64-bit SQLite integer range");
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

void bind_i64(sqlite3* db, sqlite3_stmt* stmt, int idx, std::uint64_t value) {
    if (sqlite3_bind_int64(stmt, idx, to_i64(value)) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}

void bind_opt_i64(sqlite3* db, sqlite3_stmt* stmt, int idx, std::optional<std::uint64_t> value) {
    if (!value) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_i64(db, stmt, idx, *value);
    }
}

void bind_text(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view value) {
    const int   len = to_bind_size(value.size(), "text parameter");
    const char* ptr = value.empty() ? "" : value.data();
    // Safe: callers keep all bound string backing stores alive beyond step/ScopedStmt teardown.
    if (sqlite3_bind_text(stmt, idx, ptr, len, SQLITE_STATIC) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}
void bind_text(sqlite3*, sqlite3_stmt*, int, std::string&&) = delete;

void bind_opt_text(sqlite3* db, sqlite3_stmt* stmt, int idx, const std::optional<std::string>& value) {
    if (!value) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_text(db, stmt, idx, *value);
    }
}
void bind_opt_text(sqlite3*, sqlite3_stmt*, int, std::optional<std::string>&&) = delete;

void bind_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, std::string_view value) {
    const int   len = to_bind_size(value.size(), "blob parameter");
    const char* ptr = value.empty() ? "" : value.data();
    // Safe: callers keep all bound blob backing stores alive beyond step/ScopedStmt teardown.
    if (sqlite3_bind_blob(stmt, idx, ptr, len, SQLITE_STATIC) != SQLITE_OK) {
        throw std::runtime_error(sqlite3_errmsg(db));
    }
}
void bind_blob(sqlite3*, sqlite3_stmt*, int, std::string&&) = delete;

void bind_opt_blob(sqlite3* db, sqlite3_stmt* stmt, int idx, const std::optional<std::string>& value) {
    if (!value) {
        if (sqlite3_bind_null(stmt, idx) != SQLITE_OK) throw std::runtime_error(sqlite3_errmsg(db));
    } else {
        bind_blob(db, stmt, idx, *value);
    }
}
void bind_opt_blob(sqlite3*, sqlite3_stmt*, int, std::optional<std::string>&&) = delete;

memory_v3::StageVerdict refuse_ordinal(memory_v3::VerdictKind kind, memory_v3::OrdinalSpace space, std::uint64_t ordinal,
                                       std::string detail) {
    memory_v3::StageVerdict verdict;
    verdict.kind          = kind;
    verdict.ordinal_space = space;
    verdict.ordinal       = ordinal;
    verdict.detail        = std::move(detail);
    return verdict;
}

memory_v3::StageVerdict refuse_segment(memory_v3::VerdictKind kind, const record_v3::SegmentKey& key,
                                       std::string detail) {
    memory_v3::StageVerdict verdict;
    verdict.kind    = kind;
    verdict.segment = key;
    verdict.detail  = std::move(detail);
    return verdict;
}

memory_v3::StageVerdict refuse_index(memory_v3::VerdictKind kind, memory_v3::IndexKind index, std::string detail) {
    memory_v3::StageVerdict verdict;
    verdict.kind   = kind;
    verdict.index  = index;
    verdict.detail = std::move(detail);
    return verdict;
}

void collect_mismatch(std::vector<memory_v3::RefMismatch>& out, record_v3::StreamKind kind, std::uint64_t subject,
                      const std::optional<memory_v3::RefTuple>& expected,
                      const std::optional<memory_v3::RefTuple>& actual) {
    if (expected == actual) {
        return;
    }
    memory_v3::RefMismatch mismatch;
    mismatch.kind     = kind;
    mismatch.subject  = subject;
    mismatch.expected = expected;
    mismatch.actual   = actual;
    if (!expected || !actual) {
        mismatch.presence_differs = true;
    } else {
        mismatch.sequence_differs = expected->sequence != actual->sequence;
        mismatch.fence_differs    = expected->fence != actual->fence;
        mismatch.head_id_differs  = expected->head_id != actual->head_id;
    }
    out.push_back(std::move(mismatch));
}

void fire_step(const SqliteWriteOptions& options, SqliteWriteStep step) {
    if (options.on_step) {
        options.on_step(step);
    }
}

void require_single_change(sqlite3* db, std::string_view context) {
    if (sqlite3_changes(db) != 1) {
        throw std::runtime_error("unexpected SQLite row modification count during " + std::string(context));
    }
}

std::uint64_t stream_kind_sql_code(record_v3::StreamKind kind) {
    const auto* entry = record_v3::find_stream_kind(kind);
    if (!entry) {
        throw std::invalid_argument("unknown stream kind");
    }
    return entry->code;
}

std::optional<memory_v3::RefTuple> stage_tuple_at(const memory_v3::V3LayoutSource& source,
                                                  record_v3::StreamKind            kind,
                                                  std::uint64_t                    subject) {
    switch (kind) {
        case record_v3::StreamKind::Run: {
            const auto ref = source.run_ref(subject);
            if (!ref) return std::nullopt;
            return memory_v3::RefTuple{ref->sequence, ref->fence, ref->head_id};
        }
        case record_v3::StreamKind::Relation: {
            const auto ref = source.relation_ref(memory_v3::RelationSubject{subject});
            if (!ref) return std::nullopt;
            return memory_v3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
        }
        case record_v3::StreamKind::Lineage: {
            const auto ref = source.lineage_ref(subject);
            if (!ref) return std::nullopt;
            return memory_v3::RefTuple{ref->sequence, std::nullopt, ref->head_id};
        }
        case record_v3::StreamKind::CoreThread:
            break;
    }
    return std::nullopt;
}

memory_v3::StageVerdict ref_mismatch_for(const SqliteLayoutSource&               source,
                                         record_v3::StreamKind                   kind,
                                         std::uint64_t                           subject,
                                         const std::optional<memory_v3::RefTuple>& expected) {
    memory_v3::StageVerdict mismatches;
    mismatches.kind = memory_v3::VerdictKind::RefMismatch;
    collect_mismatch(mismatches.refs, kind, subject, expected, stage_tuple_at(source, kind, subject));
    if (mismatches.refs.empty()) {
        memory_v3::RefMismatch fallback;
        fallback.kind             = kind;
        fallback.subject          = subject;
        fallback.expected         = expected;
        fallback.actual           = expected;
        fallback.presence_differs = !expected.has_value();
        mismatches.refs.push_back(std::move(fallback));
    }
    mismatches.detail = "compare-and-swap ref move modified 0 rows";
    return mismatches;
}

void prevalidate_sqlite_stage_bindings(const memory_v3::V3StageState& staged) {
    const auto check_u64     = [](std::uint64_t v) { (void)to_i64(v); };
    const auto check_opt_u64 = [&](std::optional<std::uint64_t> v) {
        if (v) check_u64(*v);
    };
    const auto check_str     = [](std::string_view s, std::string_view what) { (void)to_bind_size(s.size(), what); };
    const auto check_opt_str = [&](const std::optional<std::string>& s, std::string_view what) {
        if (s) check_str(*s, what);
    };
    const auto check_ref_tuple = [&](const std::optional<memory_v3::RefTuple>& t) {
        if (!t) return;
        check_u64(t->sequence);
        check_opt_u64(t->fence);
        check_str(t->head_id, "ref head_id");
    };

    for (const auto& [scope, ordinal] : staged.new_owners) {
        check_str(scope, "owner_scope");
        check_u64(ordinal);
    }
    for (const auto& [key, ordinal] : staged.new_lineage_keys) {
        check_u64(key.owner);
        check_str(key.id, "lineage_id");
        check_u64(ordinal);
    }
    for (const auto& [ordinal, row] : staged.new_lineages) {
        check_u64(ordinal);
        check_u64(row.owner);
    }
    for (const auto& [key, ordinal] : staged.new_run_keys) {
        check_u64(key.owner);
        check_str(key.id, "run_id");
        check_u64(ordinal);
    }
    for (const auto& [ordinal, row] : staged.new_runs) {
        check_u64(ordinal);
        check_u64(row.owner);
        check_opt_u64(row.lineage);
    }
    for (const auto& [run_ord, lin_ord] : staged.lineage_sets) {
        check_u64(run_ord);
        check_u64(lin_ord);
    }
    for (const auto& [id, append] : staged.appends) {
        check_u64(id.subject);
        check_u64(append.key.subject);
        check_u64(append.key.sequence);
        if (append.record) {
            check_str(append.record->segment.header, "segment header");
            check_str(append.record->segment.body, "segment body");
            check_opt_str(append.record->peers_column, "segment peers");
            check_opt_u64(append.record->child_run_ordinal);
            check_opt_u64(append.record->generation_ordinal);
        }
    }
    for (const auto* digest_map : {&staged.effects, &staged.capsules, &staged.synthesis}) {
        for (const auto& [key, seq] : *digest_map) {
            check_u64(key.owner);
            check_u64(key.run);
            check_str(key.digest, "index digest");
            check_u64(seq);
        }
    }
    for (const auto& [key, locator] : staged.generations) {
        check_u64(key.owner);
        check_u64(key.lineage);
        check_u64(key.generation);
        check_u64(locator.lineage_segment_sequence);
        check_u64(locator.run_ordinal);
        check_u64(locator.run_segment_sequence);
    }
    for (const auto& key : staged.children) {
        check_u64(key.owner);
        check_u64(key.parent);
        check_u64(key.child);
        check_u64(key.sequence);
    }
    for (const auto& move : staged.run_moves) {
        check_u64(move.subject);
        check_ref_tuple(move.expected);
        check_u64(move.next.sequence);
        check_u64(move.next.fence);
        check_str(move.next.head_id, "run_ref head_id");
        check_opt_str(move.next.lease_id, "lease_id");
        check_opt_u64(move.next.lease_segment_sequence);
        check_opt_u64(move.next.latest_command_sequence);
    }
    for (const auto& move : staged.lineage_moves) {
        check_u64(move.subject);
        check_ref_tuple(move.expected);
        check_u64(move.next.sequence);
        check_str(move.next.head_id, "lineage_ref head_id");
    }
    for (const auto& move : staged.relation_moves) {
        check_u64(move.subject);
        check_ref_tuple(move.expected);
        check_u64(move.next.sequence);
        check_str(move.next.head_id, "relation_ref head_id");
    }
    for (const auto& read : staged.read_refs) {
        check_u64(read.subject);
        check_ref_tuple(read.expected);
    }
    for (const auto& edge : staged.edges) {
        check_u64(edge.owner);
        check_u64(edge.src.subject);
        check_u64(edge.src.sequence);
        check_u64(edge.dst.subject);
        check_u64(edge.dst.sequence);
    }
    for (const auto& [bkey, blob] : staged.shared_blobs) {
        check_u64(bkey.owner_ordinal);
        check_str(bkey.digest, "shared_blob key digest");
        check_u64(blob.owner_ordinal);
        check_str(blob.digest, "shared_blob digest");
        check_u64(blob.codec);
        check_u64(blob.raw_bytes_len);
        check_u64(blob.max_rel_depth);
        if (blob.body) {
            check_str(*blob.body, "shared_blob body");
        }
    }
    for (const memory_v3::SegmentBlobEdge& edge : staged.segment_blob_edges) {
        check_u64(edge.owner_ordinal);
        check_u64(edge.src_subject_ordinal);
        check_u64(edge.src_sequence);
        check_str(edge.blob_digest, "segment_blob_edge blob_digest");
    }
}

class PreCommitSeededLayout final : public memory_v3::V3LayoutSource {
public:
    explicit PreCommitSeededLayout(const memory_v3::V3LayoutSource& inner) noexcept : inner_(inner) {}

    [[nodiscard]] std::uint64_t serial() const noexcept override { return inner_.serial(); }
    [[nodiscard]] bool          has_external_writers() const noexcept override { return inner_.has_external_writers(); }
    [[nodiscard]] bool          validates_external_segment_existence() const noexcept override { return false; }
    [[nodiscard]] std::optional<std::uint64_t> data_version() const override { return inner_.data_version(); }
    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        return inner_.find_owner(owner_scope);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner, std::string_view run_id) const override {
        return inner_.find_run(owner, run_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        return inner_.find_lineage(owner, lineage_id);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        return inner_.run_owner(run_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        return inner_.lineage_owner(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        return inner_.run_lineage(run_ordinal);
    }
    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override { return inner_.has_owner(owner_ordinal); }
    [[nodiscard]] std::uint64_t next_ordinal(memory_v3::OrdinalSpace space) const override {
        return inner_.next_ordinal(space);
    }
    [[nodiscard]] std::optional<memory_v3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        return inner_.run_ref(run_ordinal);
    }
    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(
        memory_v3::RelationSubject subject) const override {
        return inner_.relation_ref(subject);
    }
    [[nodiscard]] std::optional<memory_v3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        return inner_.lineage_ref(lineage_ordinal);
    }
    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t, std::uint64_t,
                                                                 std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(std::uint64_t, std::uint64_t,
                                                               std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(std::uint64_t, std::uint64_t,
                                                                      std::string_view) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(std::uint64_t, std::uint64_t,
                                                                         std::uint64_t) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t, memory_v3::RelationSubject,
                                                               std::uint64_t) const override {
        return std::nullopt;
    }
    [[nodiscard]] bool has_child_row(std::uint64_t, memory_v3::RelationSubject, std::uint64_t,
                                     std::uint64_t) const override {
        return false;
    }
    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t, memory_v3::RelationSubject) const override {
        return {};
    }
    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey&) const override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t subject) const override {
        return inner_.first_sequence(kind, subject);
    }
    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        return inner_.head_sequence(kind, subject);
    }
    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t subject) const override {
        return inner_.head(kind, subject);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId> streams) const override {
        return inner_.open_write_source(streams);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey& target) const override {
        return inner_.open_point_read_source(target);
    }
    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_replay_source(
        memory_v3::StreamId stream) const override {
        return inner_.open_replay_source(stream);
    }
    [[nodiscard]] std::optional<memory_v3::ReencodedStreamInfo> reencoded_stream_info(
        memory_v3::StreamId stream) const override {
        return inner_.reencoded_stream_info(stream);
    }
    [[nodiscard]] std::optional<memory_v3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                           std::string_view digest) const override {
        return inner_.find_shared_blob(owner_ordinal, digest);
    }
    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                             record_v3::StreamKind src_stream_kind,
                                             std::uint64_t       src_subject_ordinal,
                                             std::uint64_t       src_sequence,
                                             std::string_view    blob_digest) const override {
        return inner_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                            blob_digest);
    }

private:
    const memory_v3::V3LayoutSource& inner_;
};

}  // namespace

SqlTransactionGuard::SqlTransactionGuard(sqlite3* db, bool manage) : db_(db) {
    if (manage) {
        begin_immediate();
    }
}

SqlTransactionGuard::~SqlTransactionGuard() {
    if (active_) {
        const std::string sql(schema::kRollbackSql);
        char*             err = nullptr;
        (void)sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err);
        sqlite3_free(err);
    }
}

void SqlTransactionGuard::begin_immediate() {
    if (active_) {
        throw SqliteV3Error(SqliteV3ErrorReason::TransactionAlreadyActive,
                            "SQLite transaction is already active");
    }
    exec_raw(schema::kBeginImmediateSql);
    active_ = true;
}

void SqlTransactionGuard::commit() {
    if (!active_) {
        throw SqliteV3Error(SqliteV3ErrorReason::TransactionNotActive,
                            "SQLite transaction is not active");
    }
    exec_raw(schema::kCommitSql);
    active_ = false;
}

void SqlTransactionGuard::rollback() {
    if (!active_) {
        throw SqliteV3Error(SqliteV3ErrorReason::TransactionNotActive,
                            "SQLite transaction is not active");
    }
    exec_raw(schema::kRollbackSql);
    active_ = false;
}

void SqlTransactionGuard::exec_raw(std::string_view sql) {
    // BEGIN, COMMIT and ROLLBACK are single statements: each is taken from the connection's cache like the others.
    const ScopedStmt stmt(db_, sql);
    stmt.exec_done();
}

memory_v3::StageVerdict validate_sqlite_stage(sqlite3* db, const SqliteStage& stage) {
    if (db == nullptr || stage.db() != db) {
        throw std::invalid_argument("invalid database handle for sqlite stage");
    }
    prevalidate_sqlite_stage_bindings(stage.state().staged);
    if (memory_v3::StageVerdict expectation_verdict =
            memory_v3::validate_v3_stage_expectations(stage.state().staged);
        !expectation_verdict.ok()) {
        return expectation_verdict;
    }
    const SqliteLayoutSource source(db, 0, stage.sql());
    return memory_v3::validate_v3_stage(source, stage.state().staged);
}

SqliteCommitResult commit_sqlite_stage(sqlite3* db, SqliteStage& stage, const SqliteWriteOptions& options) {
    if (db == nullptr || stage.db() != db) {
        throw std::invalid_argument("invalid database handle for sqlite stage");
    }
    if (stage.committed()) {
        throw std::invalid_argument("the stage was committed; a committed stage takes no further call");
    }
    if (options.sql != nullptr && stage.sql() != nullptr) {
        require_compatible_sqlite_v3_statements(*options.sql, *stage.sql(), "SqliteWriteOptions::sql vs stage");
    }
    const std::shared_ptr<const SqliteV3Statements> sql =
        options.sql != nullptr ? options.sql : (stage.sql() != nullptr ? stage.sql() : default_sqlite_v3_statements());
    if (const auto* sqlite_seeded = dynamic_cast<const SqliteLayoutSource*>(options.seeded_layout)) {
        if (sqlite_seeded->sql() != nullptr) {
            require_compatible_sqlite_v3_statements(*sql, *sqlite_seeded->sql(),
                                                    "commit SQL vs SqliteWriteOptions::seeded_layout");
        }
    }

    const auto rollback_unmanaged = [&] {
        if (options.manage_transaction) {
            return;
        }
        if (options.rollback_transaction) {
            options.rollback_transaction();
        } else if (sqlite3_get_autocommit(db) == 0) {
            const std::string copy(schema::kRollbackSql);
            char*             err = nullptr;
            if (sqlite3_exec(db, copy.c_str(), nullptr, nullptr, &err) != SQLITE_OK) {
                const std::string msg = err ? err : sqlite3_errmsg(db);
                sqlite3_free(err);
                throw std::runtime_error(msg);
            }
        }
    };

    try {
        prevalidate_sqlite_stage_bindings(stage.state().staged);
    } catch (...) {
        rollback_unmanaged();
        throw;
    }

    if (memory_v3::StageVerdict expectation_verdict =
            memory_v3::validate_v3_stage_expectations(stage.state().staged);
        !expectation_verdict.ok()) {
        rollback_unmanaged();
        return SqliteCommitResult{std::move(expectation_verdict)};
    }

    SqlTransactionGuard txn(db, options.manage_transaction);
    bool                rolled_back = false;
    const auto          rollback_tx = [&] {
        if (rolled_back) {
            return;
        }
        if (options.manage_transaction) {
            if (txn.active()) {
                txn.rollback();
            }
        } else {
            rollback_unmanaged();
        }
        rolled_back = true;
    };
    const auto refuse = [&](memory_v3::StageVerdict v) -> SqliteCommitResult {
        rollback_tx();
        return SqliteCommitResult{std::move(v)};
    };

    memory_v3::StageVerdict verdict;
    if (options.seeded_layout != nullptr) {
        const PreCommitSeededLayout pre_commit_layout(*options.seeded_layout);
        verdict = memory_v3::validate_v3_stage(pre_commit_layout, stage.state().staged);
    } else {
        verdict = validate_sqlite_stage(db, stage);
    }
    if (!verdict.ok()) {
        return refuse(std::move(verdict));
    }

    const SqliteLayoutSource       source(db, 0, sql);
    const SqliteStageState&        st     = stage.state();
    const memory_v3::V3StageState& staged = st.staged;

    const auto owner_of_run_or_fail = [&](std::uint64_t run_ord) -> std::uint64_t {
        if (const auto found = staged.new_runs.find(run_ord); found != staged.new_runs.end()) {
            return found->second.owner;
        }
        if (options.seeded_layout != nullptr) {
            if (const auto held = options.seeded_layout->run_owner(run_ord)) {
                return *held;
            }
        }
        if (const auto held = source.run_owner(run_ord)) {
            return *held;
        }
        throw std::runtime_error("missing owner for run ordinal during SQLite commit");
    };

    const auto owner_of_lineage_or_fail = [&](std::uint64_t lin_ord) -> std::uint64_t {
        if (const auto found = staged.new_lineages.find(lin_ord); found != staged.new_lineages.end()) {
            return found->second.owner;
        }
        if (options.seeded_layout != nullptr) {
            if (const auto held = options.seeded_layout->lineage_owner(lin_ord)) {
                return *held;
            }
        }
        if (const auto held = source.lineage_owner(lin_ord)) {
            return *held;
        }
        throw std::runtime_error("missing owner for lineage ordinal during SQLite commit");
    };

    // 1. Insert new ordinal rows (owner -> lineage -> run -> existing-run lineage updates) for FK integrity.
    if (!staged.new_owners.empty()) {
        std::vector<std::pair<std::uint64_t, std::string_view>> sorted_owners;
        sorted_owners.reserve(staged.new_owners.size());
        for (const auto& [scope, ordinal] : staged.new_owners) {
            sorted_owners.emplace_back(ordinal, std::string_view(scope));
        }
        std::sort(sorted_owners.begin(), sorted_owners.end(),
                  [](const auto& a, const auto& b) { return a.first < b.first; });
        const ScopedStmt stmt(db, sql->insert_owner);
        for (const auto& [ordinal, scope] : sorted_owners) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, ordinal);
            bind_text(db, stmt.get(), 2, scope);
            const auto insert_status = stmt.exec_insert();
            if (insert_status == ScopedStmt::InsertStatus::PrimaryKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalCounterMoved,
                                             memory_v3::OrdinalSpace::Owner, ordinal,
                                             "owner ordinal counter moved"));
            }
            if (insert_status == ScopedStmt::InsertStatus::UniqueKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalKeyTaken,
                                             memory_v3::OrdinalSpace::Owner, ordinal,
                                             "owner scope already exists"));
            }
        }
        const ScopedStmt gc_stmt(db, sql->insert_gc_state_if_absent);
        for (const auto& [ordinal, scope] : sorted_owners) {
            (void)scope;
            sqlite3_reset(gc_stmt.get());
            bind_i64(db, gc_stmt.get(), 1, ordinal);
            bind_i64(db, gc_stmt.get(), 2, 0);
            bind_i64(db, gc_stmt.get(), 3, 1);
            gc_stmt.exec_done();
        }
    }

    if (!staged.new_lineage_keys.empty()) {
        struct LinInsert {
            std::uint64_t    ordinal = 0;
            std::uint64_t    owner   = 0;
            std::string_view id;
        };
        std::vector<LinInsert> sorted_lineages;
        sorted_lineages.reserve(staged.new_lineage_keys.size());
        for (const auto& [key, ordinal] : staged.new_lineage_keys) {
            sorted_lineages.push_back(LinInsert{ordinal, key.owner, key.id});
        }
        std::sort(sorted_lineages.begin(), sorted_lineages.end(),
                  [](const auto& a, const auto& b) { return a.ordinal < b.ordinal; });
        const ScopedStmt stmt(db, sql->insert_lineage);
        for (const auto& row : sorted_lineages) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, row.ordinal);
            bind_i64(db, stmt.get(), 2, row.owner);
            bind_text(db, stmt.get(), 3, row.id);
            const auto insert_status = stmt.exec_insert();
            if (insert_status == ScopedStmt::InsertStatus::PrimaryKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalCounterMoved,
                                             memory_v3::OrdinalSpace::Lineage, row.ordinal,
                                             "lineage ordinal counter moved"));
            }
            if (insert_status == ScopedStmt::InsertStatus::UniqueKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalKeyTaken,
                                             memory_v3::OrdinalSpace::Lineage, row.ordinal,
                                             "lineage key already exists"));
            }
        }
    }

    if (!staged.new_run_keys.empty()) {
        struct RunInsert {
            std::uint64_t                ordinal = 0;
            std::uint64_t                owner   = 0;
            std::string_view             id;
            std::optional<std::uint64_t> lineage;
        };
        std::vector<RunInsert> sorted_runs;
        sorted_runs.reserve(staged.new_run_keys.size());
        for (const auto& [key, ordinal] : staged.new_run_keys) {
            const auto& row = staged.new_runs.at(ordinal);
            sorted_runs.push_back(RunInsert{ordinal, key.owner, key.id, row.lineage});
        }
        std::sort(sorted_runs.begin(), sorted_runs.end(),
                  [](const auto& a, const auto& b) { return a.ordinal < b.ordinal; });
        const ScopedStmt stmt(db, sql->insert_run);
        for (const auto& row : sorted_runs) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, row.ordinal);
            bind_i64(db, stmt.get(), 2, row.owner);
            bind_text(db, stmt.get(), 3, row.id);
            bind_opt_i64(db, stmt.get(), 4, row.lineage);
            const auto insert_status = stmt.exec_insert();
            if (insert_status == ScopedStmt::InsertStatus::PrimaryKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalCounterMoved,
                                             memory_v3::OrdinalSpace::Run, row.ordinal,
                                             "run ordinal counter moved"));
            }
            if (insert_status == ScopedStmt::InsertStatus::UniqueKeyConflict) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::OrdinalKeyTaken,
                                             memory_v3::OrdinalSpace::Run, row.ordinal,
                                             "run key already exists"));
            }
        }
    }

    if (!staged.lineage_sets.empty()) {
        const ScopedStmt stmt(db, sql->update_run_lineage);
        for (const auto& [run_ord, lin_ord] : staged.lineage_sets) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, lin_ord);
            bind_i64(db, stmt.get(), 2, run_ord);
            stmt.exec_done();
            if (sqlite3_changes(db) == 0) {
                return refuse(refuse_ordinal(memory_v3::VerdictKind::RunLineageOrdinalSet,
                                             memory_v3::OrdinalSpace::Run, run_ord,
                                             "run lineage_ordinal is already bound"));
            }
            require_single_change(db, "set_run_lineage");
        }
    }

    // 1b. Upsert deduplicated shared blobs before inserting referencing segments/edges, sorted by (owner_ordinal, digest).
    if (!staged.shared_blobs.empty()) {
        std::vector<const memory_v3::SharedBlobRow*> sorted_blobs;
        sorted_blobs.reserve(staged.shared_blobs.size());
        for (const auto& [bkey, blob] : staged.shared_blobs) {
            (void)bkey;
            sorted_blobs.push_back(&blob);
        }
        std::sort(sorted_blobs.begin(), sorted_blobs.end(),
                  [](const memory_v3::SharedBlobRow* a, const memory_v3::SharedBlobRow* b) {
                      return std::tie(a->owner_ordinal, a->digest) < std::tie(b->owner_ordinal, b->digest);
                  });
        const ScopedStmt stmt(db, sql->upsert_shared_blob);
        for (const memory_v3::SharedBlobRow* blob : sorted_blobs) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, blob->owner_ordinal);
            bind_blob(db, stmt.get(), 2, blob->digest);
            bind_i64(db, stmt.get(), 3, blob->codec);
            bind_i64(db, stmt.get(), 4, blob->raw_bytes_len);
            bind_i64(db, stmt.get(), 5, blob->max_rel_depth);
            bind_blob(db, stmt.get(), 6, *blob->body);
            stmt.exec_done();
        }
    }

    // 2. Append segments grouped by StreamKind.
    std::vector<const memory_v3::V3StagedAppend*> run_segments;
    std::vector<const memory_v3::V3StagedAppend*> lineage_segments;
    std::vector<const memory_v3::V3StagedAppend*> relation_segments;
    for (const auto& [id, append] : staged.appends) {
        switch (id.kind) {
            case record_v3::StreamKind::Run:
                run_segments.push_back(&append);
                break;
            case record_v3::StreamKind::Lineage:
                lineage_segments.push_back(&append);
                break;
            case record_v3::StreamKind::Relation:
                relation_segments.push_back(&append);
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
    }

    if (!run_segments.empty()) {
        const ScopedStmt stmt(db, sql->insert_run_segment);
        for (const auto* append : run_segments) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, owner_of_run_or_fail(append->key.subject));
            bind_i64(db, stmt.get(), 2, append->key.subject);
            bind_i64(db, stmt.get(), 3, append->key.sequence);
            bind_blob(db, stmt.get(), 4, append->record->segment.header);
            bind_blob(db, stmt.get(), 5, append->record->segment.body);
            bind_opt_blob(db, stmt.get(), 6, append->record->peers_column);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse(refuse_segment(memory_v3::VerdictKind::SegmentKeyTaken, append->key,
                                             "run segment already exists"));
            }
        }
        fire_step(options, SqliteWriteStep::AfterRunSegment);
    }

    if (!lineage_segments.empty()) {
        const ScopedStmt stmt(db, sql->insert_lineage_segment);
        for (const auto* append : lineage_segments) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, owner_of_lineage_or_fail(append->key.subject));
            bind_i64(db, stmt.get(), 2, append->key.subject);
            bind_i64(db, stmt.get(), 3, append->key.sequence);
            bind_opt_i64(db, stmt.get(), 4, append->record->generation_ordinal);
            bind_blob(db, stmt.get(), 5, append->record->segment.header);
            bind_blob(db, stmt.get(), 6, append->record->segment.body);
            bind_opt_blob(db, stmt.get(), 7, append->record->peers_column);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse(refuse_segment(memory_v3::VerdictKind::SegmentKeyTaken, append->key,
                                             "lineage segment already exists"));
            }
        }
        fire_step(options, SqliteWriteStep::AfterLineageSegment);
    }

    if (!relation_segments.empty()) {
        const ScopedStmt stmt(db, sql->insert_relation_segment);
        for (const auto* append : relation_segments) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, owner_of_run_or_fail(append->key.subject));
            bind_i64(db, stmt.get(), 2, append->key.subject);
            bind_i64(db, stmt.get(), 3, append->key.sequence);
            bind_opt_i64(db, stmt.get(), 4, append->record->child_run_ordinal);
            bind_blob(db, stmt.get(), 5, append->record->segment.header);
            bind_blob(db, stmt.get(), 6, append->record->segment.body);
            bind_opt_blob(db, stmt.get(), 7, append->record->peers_column);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse(refuse_segment(memory_v3::VerdictKind::SegmentKeyTaken, append->key,
                                             "relation segment already exists"));
            }
        }
        fire_step(options, SqliteWriteStep::AfterRelationSegment);
    }

    // 3. Insert index rows.
    const auto insert_digest_rows =
        [&](std::string_view sql, memory_v3::IndexKind index_kind,
            const std::map<memory_v3::V3RunDigestKey, std::uint64_t, memory_v3::V3KeyLess>& rows)
        -> std::optional<memory_v3::StageVerdict> {
        if (rows.empty()) return std::nullopt;
        const ScopedStmt stmt(db, sql);
        for (const auto& [key, seq] : rows) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, key.owner);
            bind_i64(db, stmt.get(), 2, key.run);
            bind_blob(db, stmt.get(), 3, key.digest);
            bind_i64(db, stmt.get(), 4, seq);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse_index(memory_v3::VerdictKind::UniqueKeyTaken, index_kind,
                                    "digest index key already exists");
            }
        }
        return std::nullopt;
    };
    if (auto conflict = insert_digest_rows(sql->insert_effect_id_index, memory_v3::IndexKind::EffectId,
                                           staged.effects)) {
        return refuse(std::move(*conflict));
    }
    if (auto conflict = insert_digest_rows(sql->insert_capsule_index, memory_v3::IndexKind::Capsule,
                                           staged.capsules)) {
        return refuse(std::move(*conflict));
    }
    if (auto conflict = insert_digest_rows(sql->insert_synthesis_head_index,
                                           memory_v3::IndexKind::SynthesisHead, staged.synthesis)) {
        return refuse(std::move(*conflict));
    }

    if (!staged.generations.empty()) {
        const ScopedStmt stmt(db, sql->insert_generation_index);
        for (const auto& [key, locator] : staged.generations) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, key.owner);
            bind_i64(db, stmt.get(), 2, key.lineage);
            bind_i64(db, stmt.get(), 3, key.generation);
            bind_i64(db, stmt.get(), 4, locator.lineage_segment_sequence);
            bind_i64(db, stmt.get(), 5, locator.run_ordinal);
            bind_i64(db, stmt.get(), 6, locator.run_segment_sequence);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse(refuse_index(memory_v3::VerdictKind::UniqueKeyTaken,
                                             memory_v3::IndexKind::Generation,
                                             "generation index key already exists"));
            }
        }
    }

    if (!staged.children.empty()) {
        const ScopedStmt stmt(db, sql->insert_child_index);
        for (const auto& key : staged.children) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, key.owner);
            bind_i64(db, stmt.get(), 2, key.parent);
            bind_i64(db, stmt.get(), 3, key.child);
            bind_i64(db, stmt.get(), 4, key.sequence);
            if (stmt.exec_insert() != ScopedStmt::InsertStatus::Inserted) {
                return refuse(refuse_index(memory_v3::VerdictKind::UniqueKeyTaken,
                                             memory_v3::IndexKind::Child,
                                             "child index key already exists"));
            }
        }
    }
    fire_step(options, SqliteWriteStep::AfterIndexRows);

    if (!staged.edges.empty()) {
        const ScopedStmt stmt(db, sql->insert_segment_edge);
        for (const memory_v3::SegmentEdge& edge : staged.edges) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, edge.owner);
            bind_i64(db, stmt.get(), 2, stream_kind_sql_code(edge.src.kind));
            bind_i64(db, stmt.get(), 3, edge.src.subject);
            bind_i64(db, stmt.get(), 4, edge.src.sequence);
            bind_i64(db, stmt.get(), 5, stream_kind_sql_code(edge.dst.kind));
            bind_i64(db, stmt.get(), 6, edge.dst.subject);
            bind_i64(db, stmt.get(), 7, edge.dst.sequence);
            bind_i64(db, stmt.get(), 8, static_cast<std::uint64_t>(edge.kind));
            bind_opt_i64(db, stmt.get(), 9,
                         edge.dst.kind == record_v3::StreamKind::Run ? std::optional(edge.dst.subject)
                                                                     : std::nullopt);
            bind_opt_i64(db, stmt.get(), 10,
                         edge.dst.kind == record_v3::StreamKind::Run ? std::optional(edge.dst.sequence)
                                                                     : std::nullopt);
            bind_opt_i64(db, stmt.get(), 11,
                         edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.subject)
                                                                          : std::nullopt);
            bind_opt_i64(db, stmt.get(), 12,
                         edge.dst.kind == record_v3::StreamKind::Relation ? std::optional(edge.dst.sequence)
                                                                          : std::nullopt);
            bind_opt_i64(db, stmt.get(), 13,
                         edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.subject)
                                                                         : std::nullopt);
            bind_opt_i64(db, stmt.get(), 14,
                         edge.dst.kind == record_v3::StreamKind::Lineage ? std::optional(edge.dst.sequence)
                                                                         : std::nullopt);
            const auto insert_status = stmt.exec_insert();
            if (insert_status == ScopedStmt::InsertStatus::ForeignKeyConflict) {
                return refuse(refuse_segment(memory_v3::VerdictKind::TargetCollected, edge.dst,
                                             "segment edge target was collected"));
            }
            if (insert_status != ScopedStmt::InsertStatus::Inserted) {
                throw std::runtime_error("unexpected SQLite conflict while inserting segment_edge");
            }
        }
    }

    // 3b. Insert segment_blob_edge rows sorted by (owner_ordinal, blob_digest, src_*).
    if (!staged.segment_blob_edges.empty()) {
        std::vector<const memory_v3::SegmentBlobEdge*> sorted_edges;
        sorted_edges.reserve(staged.segment_blob_edges.size());
        for (const memory_v3::SegmentBlobEdge& edge : staged.segment_blob_edges) {
            sorted_edges.push_back(&edge);
        }
        std::sort(sorted_edges.begin(), sorted_edges.end(),
                  [](const memory_v3::SegmentBlobEdge* a, const memory_v3::SegmentBlobEdge* b) {
                      return std::tie(a->owner_ordinal, a->blob_digest, a->src_stream_kind,
                                      a->src_subject_ordinal, a->src_sequence) <
                             std::tie(b->owner_ordinal, b->blob_digest, b->src_stream_kind,
                                      b->src_subject_ordinal, b->src_sequence);
                  });
        const ScopedStmt stmt(db, sql->insert_segment_blob_edge);
        for (const memory_v3::SegmentBlobEdge* edge : sorted_edges) {
            sqlite3_reset(stmt.get());
            bind_i64(db, stmt.get(), 1, edge->owner_ordinal);
            bind_i64(db, stmt.get(), 2, stream_kind_sql_code(edge->src_stream_kind));
            bind_i64(db, stmt.get(), 3, edge->src_subject_ordinal);
            bind_i64(db, stmt.get(), 4, edge->src_sequence);
            bind_blob(db, stmt.get(), 5, edge->blob_digest);
            const auto insert_status = stmt.exec_insert();
            if (insert_status == ScopedStmt::InsertStatus::ForeignKeyConflict) {
                return refuse(refuse_segment(
                    memory_v3::VerdictKind::RetryableConflict,
                    record_v3::SegmentKey{edge->src_stream_kind, edge->src_subject_ordinal, edge->src_sequence},
                    "shared blob referenced by segment_blob_edge was collected"));
            }
            if (insert_status != ScopedStmt::InsertStatus::Inserted) {
                throw std::runtime_error("unexpected SQLite conflict while inserting segment_blob_edge");
            }
        }
    }

    // 4. Execute compare-and-swap ref moves.
    if (options.before_cas) {
        options.before_cas(db);
    }
    if (!staged.run_moves.empty()) {
        for (const auto& move : staged.run_moves) {
            const std::uint64_t owner   = owner_of_run_or_fail(move.subject);
            const std::uint64_t fv2     = move.next.from_v2 ? 1u : 0u;
            int                 changes = 0;
            if (!move.expected) {
                if (!options.force_zero_row_cas) {
                    const ScopedStmt stmt(db, sql->insert_run_ref_if_absent);
                    bind_i64(db, stmt.get(), 1, owner);
                    bind_i64(db, stmt.get(), 2, move.subject);
                    bind_i64(db, stmt.get(), 3, move.next.sequence);
                    bind_i64(db, stmt.get(), 4, move.next.fence);
                    bind_text(db, stmt.get(), 5, move.next.head_id);
                    bind_opt_text(db, stmt.get(), 6, move.next.lease_id);
                    bind_opt_i64(db, stmt.get(), 7, move.next.lease_segment_sequence);
                    bind_opt_i64(db, stmt.get(), 8, move.next.latest_command_sequence);
                    bind_i64(db, stmt.get(), 9, fv2);
                    if (!stmt.exec_done_or_fk_conflict()) {
                        return refuse(refuse_segment(
                            memory_v3::VerdictKind::TargetCollected,
                            record_v3::SegmentKey{record_v3::StreamKind::Run, move.subject, move.next.sequence},
                            "run_ref target segment was collected"));
                    }
                    changes = sqlite3_changes(db);
                }
            } else {
                const ScopedStmt stmt(db, sql->update_run_ref_cas);
                bind_i64(db, stmt.get(), 1, owner);
                bind_i64(db, stmt.get(), 2, move.subject);
                bind_i64(db, stmt.get(), 3, move.next.sequence);
                bind_i64(db, stmt.get(), 4, move.next.fence);
                bind_text(db, stmt.get(), 5, move.next.head_id);
                bind_opt_text(db, stmt.get(), 6, move.next.lease_id);
                bind_opt_i64(db, stmt.get(), 7, move.next.lease_segment_sequence);
                bind_opt_i64(db, stmt.get(), 8, move.next.latest_command_sequence);
                bind_i64(db, stmt.get(), 9, fv2);
                bind_i64(db, stmt.get(), 10, options.force_zero_row_cas ? 0U : move.expected->sequence);
                bind_i64(db, stmt.get(), 11, *move.expected->fence);
                bind_text(db, stmt.get(), 12, move.expected->head_id);
                bind_i64(db, stmt.get(), 13, fv2);
                if (!stmt.exec_done_or_fk_conflict()) {
                    return refuse(refuse_segment(
                        memory_v3::VerdictKind::TargetCollected,
                        record_v3::SegmentKey{record_v3::StreamKind::Run, move.subject, move.next.sequence},
                        "run_ref target segment was collected"));
                }
                changes = sqlite3_changes(db);
            }
            if (changes == 0) {
                return refuse(ref_mismatch_for(source, record_v3::StreamKind::Run, move.subject, move.expected));
            }
            if (changes != 1) {
                throw std::runtime_error("unexpected SQLite row modification count during run_ref CAS move");
            }
        }
        fire_step(options, SqliteWriteStep::AfterRunRefMove);
    }

    const auto exec_simple_ref_moves =
        [&](const auto& moves, record_v3::StreamKind stream_kind, std::string_view insert_sql,
            std::string_view update_sql, auto owner_lookup, std::string_view ctx,
            SqliteWriteStep step) -> std::optional<memory_v3::StageVerdict> {
        if (moves.empty()) return std::nullopt;
        for (const auto& move : moves) {
            const std::uint64_t owner   = owner_lookup(move.subject);
            const std::uint64_t fv2     = move.next.from_v2 ? 1u : 0u;
            int                 changes = 0;
            if (!move.expected) {
                if (!options.force_zero_row_cas) {
                    const ScopedStmt stmt(db, insert_sql);
                    bind_i64(db, stmt.get(), 1, owner);
                    bind_i64(db, stmt.get(), 2, move.subject);
                    bind_i64(db, stmt.get(), 3, move.next.sequence);
                    bind_text(db, stmt.get(), 4, move.next.head_id);
                    bind_i64(db, stmt.get(), 5, fv2);
                    if (!stmt.exec_done_or_fk_conflict()) {
                        return refuse_segment(
                            memory_v3::VerdictKind::TargetCollected,
                            record_v3::SegmentKey{stream_kind, move.subject, move.next.sequence},
                            std::string(ctx) + " target segment was collected");
                    }
                    changes = sqlite3_changes(db);
                }
            } else {
                const ScopedStmt stmt(db, update_sql);
                bind_i64(db, stmt.get(), 1, owner);
                bind_i64(db, stmt.get(), 2, move.subject);
                bind_i64(db, stmt.get(), 3, move.next.sequence);
                bind_text(db, stmt.get(), 4, move.next.head_id);
                bind_i64(db, stmt.get(), 5, fv2);
                bind_i64(db, stmt.get(), 6, options.force_zero_row_cas ? 0U : move.expected->sequence);
                bind_text(db, stmt.get(), 7, move.expected->head_id);
                bind_i64(db, stmt.get(), 8, fv2);
                if (!stmt.exec_done_or_fk_conflict()) {
                    return refuse_segment(
                        memory_v3::VerdictKind::TargetCollected,
                        record_v3::SegmentKey{stream_kind, move.subject, move.next.sequence},
                        std::string(ctx) + " target segment was collected");
                }
                changes = sqlite3_changes(db);
            }
            if (changes == 0) {
                return ref_mismatch_for(source, stream_kind, move.subject, move.expected);
            }
            if (changes != 1) {
                throw std::runtime_error("unexpected SQLite row modification count during " + std::string(ctx));
            }
        }
        fire_step(options, step);
        return std::nullopt;
    };

    if (auto conflict = exec_simple_ref_moves(
            staged.lineage_moves, record_v3::StreamKind::Lineage, sql->insert_lineage_ref_if_absent,
            sql->update_lineage_ref_cas, owner_of_lineage_or_fail, "lineage_ref CAS move",
            SqliteWriteStep::AfterLineageRefMove)) {
        return refuse(std::move(*conflict));
    }
    if (auto conflict = exec_simple_ref_moves(
            staged.relation_moves, record_v3::StreamKind::Relation, sql->insert_relation_ref_if_absent,
            sql->update_relation_ref_cas, owner_of_run_or_fail, "relation_ref CAS move",
            SqliteWriteStep::AfterRelationRefMove)) {
        return refuse(std::move(*conflict));
    }

    if (options.before_read_set_check) {
        options.before_read_set_check(db);
    }
    if (!staged.read_refs.empty()) {
        const memory_v3::V3LayoutSource& read_ref_source =
            (!options.before_read_set_check && !options.before_cas && !options.manage_transaction &&
             options.seeded_layout != nullptr)
                ? *options.seeded_layout
                : static_cast<const memory_v3::V3LayoutSource&>(source);
        memory_v3::StageVerdict mismatches;
        mismatches.kind = memory_v3::VerdictKind::RefMismatch;
        for (const auto& read : staged.read_refs) {
            if (memory_v3::stage_moves_ref(staged, read.kind, read.subject)) {
                continue;
            }
            collect_mismatch(mismatches.refs, read.kind, read.subject, read.expected,
                             stage_tuple_at(read_ref_source, read.kind, read.subject));
        }
        if (!mismatches.refs.empty()) {
            mismatches.detail = std::to_string(mismatches.refs.size()) + " read ref(s) changed before commit";
            return refuse(std::move(mismatches));
        }
    }
    if (options.raise_store_write_format) {
        const ScopedStmt stmt(db, sql->raise_store_header_write_format);
        bind_i64(db, stmt.get(), 1, static_cast<std::uint64_t>(schema::kV3WriteFormat));
        stmt.exec_done();
    }

    fire_step(options, SqliteWriteStep::BeforeCommit);
    if (options.manage_transaction) {
        txn.commit();
        stage.complete_commit();
    }
    return SqliteCommitResult{std::move(verdict)};
}

SqliteCommitResult apply_sqlite_write_plan(sqlite3* db, const memory_v3::WritePlan& plan,
                                           const SqliteWriteOptions& options) {
    std::shared_ptr<const SqliteV3Statements> sql = options.sql;
    if (const auto* sqlite_seeded = dynamic_cast<const SqliteLayoutSource*>(options.seeded_layout)) {
        if (sql == nullptr) {
            sql = sqlite_seeded->sql();
        } else if (sqlite_seeded->sql() != nullptr) {
            require_compatible_sqlite_v3_statements(*sql, *sqlite_seeded->sql(),
                                                    "SqliteWriteOptions::sql vs seeded_layout");
        }
    }
    if (sql == nullptr) {
        sql = default_sqlite_v3_statements();
    }
    std::uint64_t serial = options.seeded_layout != nullptr ? options.seeded_layout->serial() : 0U;
    if (serial == 0U) {
        for (const auto& seg : plan.segments) {
            if (seg.kept != nullptr && seg.kept->layout_serial() != 0U) {
                serial = seg.kept->layout_serial();
                break;
            }
        }
    }
    SqliteStage stage = options.seeded_layout != nullptr
                            ? SqliteStage(db, *options.seeded_layout, serial, sql)
                            : SqliteStage(db, serial, sql);
    memory_v3::apply_v3_write_plan(stage, plan);
    return commit_sqlite_stage(db, stage, options);
}

}  // namespace neograph::program::detail::sqlite_v3

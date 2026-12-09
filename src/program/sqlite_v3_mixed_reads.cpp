#include "sqlite_v3_mixed_reads.h"

#include "command_publication_head.h"
#include "own_head_hints.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_segment.h"
#include "sqlite_statement_cache.h"
#include "sqlite_v3_error.h"
#include "transition_history_fold.h"

#include <neograph/hook_outbox.h>

#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace neograph::program::detail::sqlite_v3 {
namespace {

// A statement of the layout, taken from the connection's statement cache (prepared on the first use of its text).
class ScopedQuery final {
public:
    ScopedQuery(sqlite3* db, std::string_view sql) : db_(require_handle(db)), statement_(db_, sql) {}
    ScopedQuery(const ScopedQuery&)            = delete;
    ScopedQuery& operator=(const ScopedQuery&) = delete;

    void bind_text(int index, std::string_view value) {
        if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            throw SqliteV3Error(SqliteV3ErrorReason::BindLengthExceeded,
                                "SQLite v3 query parameter exceeds SQLite bind length limit");
        }
        const char* ptr = value.empty() ? "" : value.data();
        if (sqlite3_bind_text(statement_.get(), index, ptr, static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK) {
            throw std::runtime_error(std::string("SQLite bind text failed: ") + sqlite3_errmsg(db_));
        }
    }

    void bind_uint64(int index, std::uint64_t value) {
        if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            throw SqliteV3Error(SqliteV3ErrorReason::IntegerOutOfRange,
                                "SQLite v3 ordinal exceeds signed 64-bit integer range");
        }
        if (sqlite3_bind_int64(statement_.get(), index, static_cast<sqlite3_int64>(value)) != SQLITE_OK) {
            throw std::runtime_error(std::string("SQLite bind integer failed: ") + sqlite3_errmsg(db_));
        }
    }

    bool step_row() {
        const int rc = sqlite3_step(statement_.get());
        if (rc == SQLITE_ROW) return true;
        if (rc == SQLITE_DONE) return false;
        throw std::runtime_error(std::string("SQLite step failed: ") + sqlite3_errmsg(db_));
    }

    [[nodiscard]] std::optional<std::string> column_optional_text(int col) const {
        if (sqlite3_column_type(statement_.get(), col) == SQLITE_NULL) return std::nullopt;
        const auto* raw  = reinterpret_cast<const char*>(sqlite3_column_text(statement_.get(), col));
        const int   size = sqlite3_column_bytes(statement_.get(), col);
        if ((!raw && size != 0) || size < 0) {
            throw std::runtime_error("SQLite returned an invalid text column");
        }
        return std::string(raw ? raw : "", static_cast<std::size_t>(size));
    }

private:
    static sqlite3* require_handle(sqlite3* db) {
        if (db == nullptr) {
            throw std::invalid_argument("SQLite database handle must not be null");
        }
        return db;
    }

    sqlite3*        db_ = nullptr;
    PooledStatement statement_;
};

[[nodiscard]] std::shared_ptr<const SqliteV3Statements> resolve_mixed_sql(
    std::shared_ptr<const SqliteV3Statements> explicit_sql,
    const memory_v3::V3LayoutSource*          v3_layout,
    const EmptyV2Cache*                       empty_v2_cache,
    const SqliteV3Codec*                      v3_codec) {
    std::shared_ptr<const SqliteV3Statements> resolved = std::move(explicit_sql);
    const auto merge = [&](const std::shared_ptr<const SqliteV3Statements>& candidate, std::string_view label) {
        if (candidate == nullptr) {
            return;
        }
        if (resolved == nullptr) {
            resolved = candidate;
        } else {
            require_compatible_sqlite_v3_statements(*resolved, *candidate,
                                                    "SQLite mixed reads (" + std::string(label) + ")");
        }
    };
    if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(v3_layout)) {
        merge(sqlite_layout->sql(), "v3_layout");
    }
    if (v3_codec != nullptr) {
        merge(v3_codec->sql(), "v3_codec");
    }
    if (empty_v2_cache != nullptr) {
        merge(empty_v2_cache->sql(), "empty_v2_cache");
    }
    if (resolved == nullptr) {
        resolved = default_sqlite_v3_statements();
    }
    return resolved;
}

[[nodiscard]] bool legacy_row_exists(sqlite3*         db,
                                     std::string_view sql,
                                     std::string_view owner_scope,
                                     std::string_view key) {
    ScopedQuery query(db, sql);
    query.bind_text(1, owner_scope);
    query.bind_text(2, key);
    return query.step_row();
}

[[nodiscard]] constexpr bool is_v3_layout(SqliteStreamLayout layout) noexcept {
    return layout == SqliteStreamLayout::V3 || layout == SqliteStreamLayout::V3Seeded;
}

[[nodiscard]] SqliteStreamLayout choose_layout(bool             has_v2,
                                                 bool             has_v3,
                                                 bool             from_v2,
                                                 std::string_view kind,
                                                 std::string_view stream_id) {
    if (has_v2 && has_v3) {
        if (from_v2) return SqliteStreamLayout::V3Seeded;
        throw SqliteV3Error(
            SqliteV3ErrorReason::DualStreamLayout,
            "SQLite stream holds both legacy head and v3 ref for " + std::string(kind) + " '" +
                std::string(stream_id) + "'");
    }
    if (has_v3) {
        if (from_v2) {
            throw SqliteV3Error(
                SqliteV3ErrorReason::DualStreamLayout,
                "SQLite v2-seeded v3 ref is missing its legacy head for " + std::string(kind) + " '" +
                    std::string(stream_id) + "'");
        }
        return SqliteStreamLayout::V3;
    }
    if (has_v2) return SqliteStreamLayout::V2;
    return SqliteStreamLayout::Absent;
}

template <typename V3Fn, typename Arg>
decltype(auto) invoke_v3_dispatch(V3Fn&& v3_fn, Arg&& arg, SqliteStreamLayout layout) {
    if constexpr (std::is_invocable_v<V3Fn&, Arg, bool>) {
        return std::forward<V3Fn>(v3_fn)(std::forward<Arg>(arg), layout == SqliteStreamLayout::V3Seeded);
    } else {
        return std::forward<V3Fn>(v3_fn)(std::forward<Arg>(arg));
    }
}

[[nodiscard]] std::optional<std::string> lookup_id_by_ordinal(sqlite3*         db,
                                                              std::string_view sql,
                                                              std::uint64_t    ordinal) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    if (ordinal == 0) return std::nullopt;
    ScopedQuery query(db, sql);
    query.bind_uint64(1, ordinal);
    if (!query.step_row()) return std::nullopt;
    return query.column_optional_text(0);
}

[[nodiscard]] std::vector<ProgramContextPublication> verified_v3_context_publications(
    const memory_v3::V3Reader& reader,
    std::string_view           owner,
    std::string_view           run_id,
    std::uint64_t              after_sequence) {
    if (after_sequence == 0) {
        auto all = reader.context_publications(owner, run_id, 0);
        if (!transition::context_chain_is_intact(all)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        return all;
    }
    // A tail is checked from the epoch it follows: each epoch has to follow the one before it, and the first one the
    // newest epoch not after `after_sequence` (an append is valid against the epoch before it alone).
    auto tail = reader.context_publications_tail(owner, run_id, after_sequence);
    std::vector<ProgramContextPublication> previous;
    if (tail.before) previous.push_back(*tail.before);
    for (const auto& context : tail.publications) {
        if (!is_valid_program_context_history_append(previous, context)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        previous.assign(1, context);
    }
    return std::move(tail.publications);
}

[[nodiscard]] std::vector<HookOutboxEntry> verified_v3_hook_outbox_entries(
    const memory_v3::V3Reader& reader,
    std::string_view           owner,
    std::string_view           run_id) {
    const auto history = reader.histories_with_head(owner, run_id);
    if (!history) return {};
    if (!is_valid_program_hook_history_append({}, history->hooks, history->run_record)) {
        throw std::invalid_argument("Stored Program hook outbox history is corrupt");
    }
    return history->hooks;
}

[[nodiscard]] bool sqlite_allows_keep(sqlite3* db) noexcept {
    return db != nullptr && sqlite3_txn_state(db, nullptr) != SQLITE_TXN_WRITE;
}

class SqlReadTransactionGuard final {
public:
    explicit SqlReadTransactionGuard(sqlite3* db) : db_(db) {
        if (db_ == nullptr) {
            throw std::invalid_argument("SQLite database handle must not be null");
        }
        if (sqlite3_get_autocommit(db_) != 0) {
            ScopedQuery(db_, schema::kBeginDeferredSql).step_row();
            active_ = true;
        }
    }
    ~SqlReadTransactionGuard() noexcept {
        if (active_ && sqlite3_get_autocommit(db_) == 0) {
            const std::string sql(schema::kRollbackSql);
            char*             err = nullptr;
            (void)sqlite3_exec(db_, sql.c_str(), nullptr, nullptr, &err);
            sqlite3_free(err);
        }
    }
    SqlReadTransactionGuard(const SqlReadTransactionGuard&)            = delete;
    SqlReadTransactionGuard& operator=(const SqlReadTransactionGuard&) = delete;

    // A COMMIT that fails leaves the guard active, so that its destructor rolls the read transaction back and the
    // connection holds no snapshot after the call.
    void commit() {
        if (!active_) return;
        if (sqlite3_get_autocommit(db_) == 0) {
            ScopedQuery(db_, schema::kCommitSql).step_row();
        }
        active_ = false;
    }

private:
    sqlite3* db_     = nullptr;
    bool     active_ = false;
};

template <typename Fn>
decltype(auto) in_read_transaction(sqlite3* db, Fn&& fn) {
    SqlReadTransactionGuard tx(db);
    using Result = decltype(std::forward<Fn>(fn)());
    if constexpr (std::is_void_v<Result>) {
        std::forward<Fn>(fn)();
        tx.commit();
    } else {
        Result out = std::forward<Fn>(fn)();
        tx.commit();
        return out;
    }
}

[[nodiscard]] SqliteStreamLayout cached_or_route_run_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          run_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_run_route(owner_scope, run_id)) {
            return *cached;
        }
    }
    return route_run_stream(db, v3_layout, owner_scope, run_id, empty_v2_cache, known_data_version, std::move(sql));
}

[[nodiscard]] SqliteStreamLayout cached_or_route_lineage_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          lineage_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_lineage_route(owner_scope, lineage_id)) {
            return *cached;
        }
    }
    return route_lineage_stream(
        db, v3_layout, owner_scope, lineage_id, empty_v2_cache, known_data_version, std::move(sql));
}

[[nodiscard]] SqliteStreamLayout cached_or_route_relation_stream(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          parent_run_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_relation_route(owner_scope, parent_run_id)) {
            return *cached;
        }
    }
    return route_relation_stream(
        db, v3_layout, owner_scope, parent_run_id, empty_v2_cache, known_data_version, std::move(sql));
}

// Before anything of a read is decoded: a codec that keeps no frames reads the profile table on every read; one that keeps
// frames reads it again when the data version of the read's transaction (read through `layout`, the call's own view, so
// the readers of the call reuse it) is not the one the table was read under.
void prepare_profiles(SqliteV3Codec& codec, bool reload_on_v3, const memory_v3::V3LayoutSource& layout) {
    if (reload_on_v3) {
        codec.reload_profiles();
    } else if (codec.kept_budget_bytes() > 0 && layout.has_external_writers()) {
        codec.follow_data_version(layout.data_version());
    }
}

template <typename Fn>
decltype(auto) with_profile_reload_retry(SqliteV3Codec& codec, bool reload_on_v3,
                                         const memory_v3::V3LayoutSource& layout, Fn&& fn) {
    prepare_profiles(codec, reload_on_v3, layout);
    try {
        return fn();
    } catch (const record_v3::RecordV3Error& err) {
        if (reload_on_v3 || err.code() != record_v3::RecordV3ErrorCode::UnknownProfile) {
            throw;
        }
        codec.reload_profiles();
        return fn();
    }
}

// Runs `fn` on a reader of `layout` whose keeps (frames to keep, kept entries to touch) are held until `fn` returned: a
// check of the public call that `fn` makes after its reads (a context chain, a hook history) and that throws leaves the
// kept table as it was.
template <typename Fn>
decltype(auto) read_keeping_after_checks(const memory_v3::V3CodecEnv&    env,
                                         const memory_v3::V3LayoutSource& layout_source,
                                         SqliteStreamLayout               layout,
                                         Fn&                              fn) {
    memory_v3::V3ReadKeepScope keeps(env);
    const memory_v3::V3Reader  reader(keeps.env(), layout_source);
    using Result = decltype(invoke_v3_dispatch(fn, reader, layout));
    if constexpr (std::is_void_v<Result>) {
        invoke_v3_dispatch(fn, reader, layout);
        keeps.commit();
    } else {
        Result out = invoke_v3_dispatch(fn, reader, layout);
        keeps.commit();
        return out;
    }
}

class SingleHeadLayoutView final : public memory_v3::V3LayoutSource {
public:
    SingleHeadLayoutView(const memory_v3::V3LayoutSource& fallback,
                         sqlite3*                         db,
                         std::string_view                 owner_scope,
                         std::uint64_t                    owner_ordinal)
        : fallback_(fallback),
          sqlite_layout_(dynamic_cast<const SqliteLayoutSource*>(&fallback)),
          db_(db),
          owner_scope_(owner_scope),
          owner_ordinal_(owner_ordinal) {}

    void set_run(std::string_view                             run_id,
                 std::uint64_t                                run_ordinal,
                 std::optional<std::uint64_t>                 run_lineage,
                 std::optional<std::string_view>              lineage_id,
                 const memory_v3::RunRef&                     ref,
                 std::optional<std::uint64_t>                 first_sequence = std::nullopt) {
        run_id_      = std::string(run_id);
        run_ordinal_ = run_ordinal;
        run_lineage_ = run_lineage;
        if (lineage_id) {
            lineage_id_ = std::string(*lineage_id);
        }
        run_ref_            = ref;
        run_first_sequence_ = first_sequence;
    }

    void set_lineage(std::string_view                                 lineage_id,
                     std::uint64_t                                    lineage_ordinal,
                     const memory_v3::LineageRef&                     ref,
                     std::optional<std::uint64_t>                     head_gen_ordinal,
                     std::optional<memory_v3::GenerationLocator>      head_gen_locator,
                     std::optional<std::uint64_t>                     first_sequence = std::nullopt) {
        lineage_id_              = std::string(lineage_id);
        lineage_ordinal_         = lineage_ordinal;
        lineage_ref_             = ref;
        head_generation_ordinal_ = head_gen_ordinal;
        head_generation_locator_ = head_gen_locator;
        lineage_first_sequence_  = first_sequence;
    }

    void set_relation(std::string_view                  parent_run_id,
                      std::uint64_t                     parent_run_ordinal,
                      const memory_v3::RelationRef&     ref,
                      std::optional<std::uint64_t>      first_sequence = std::nullopt) {
        relation_parent_id_      = std::string(parent_run_id);
        run_ordinal_             = parent_run_ordinal;
        relation_ref_            = ref;
        relation_first_sequence_ = first_sequence;
    }

    [[nodiscard]] std::uint64_t                serial() const noexcept override { return fallback_.serial(); }
    [[nodiscard]] bool                         has_external_writers() const noexcept override {
        return fallback_.has_external_writers();
    }

    [[nodiscard]] std::optional<std::uint64_t> data_version() const override {
        if (!data_version_known_) {
            data_version_       = fallback_.data_version();
            data_version_known_ = true;
        }
        return data_version_;
    }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        if (owner_scope == owner_scope_) return owner_ordinal_;
        return fallback_.find_owner(owner_scope);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner,
                                                        std::string_view run_id) const override {
        if (owner == owner_ordinal_) {
            if (run_id_ && run_id == *run_id_) return run_ordinal_;
            if (relation_parent_id_ && run_id == *relation_parent_id_) return run_ordinal_;
            for (const auto& [key, row] : rows_) {
                (void)key;
                if (row && row->child_run_id && *row->child_run_id == run_id) {
                    return row->columns.child_run_ordinal;
                }
            }
        }
        return fallback_.find_run(owner, run_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        if (owner == owner_ordinal_ && lineage_id_ && lineage_id == *lineage_id_) {
            if (lineage_ordinal_) return lineage_ordinal_;
            if (run_lineage_) return run_lineage_;
        }
        return fallback_.find_lineage(owner, lineage_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        if (run_ordinal_ && run_ordinal == *run_ordinal_) return owner_ordinal_;
        for (const auto& [key, row] : rows_) {
            (void)key;
            if (row && row->columns.child_run_ordinal == run_ordinal) return owner_ordinal_;
        }
        return fallback_.run_owner(run_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        if (lineage_ordinal_ && lineage_ordinal == *lineage_ordinal_) return owner_ordinal_;
        if (run_lineage_ && lineage_ordinal == *run_lineage_) return owner_ordinal_;
        return fallback_.lineage_owner(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        if (run_ordinal_ && run_ordinal == *run_ordinal_) return run_lineage_;
        return fallback_.run_lineage(run_ordinal);
    }

    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override {
        if (owner_ordinal == owner_ordinal_) return true;
        return fallback_.has_owner(owner_ordinal);
    }

    [[nodiscard]] std::uint64_t next_ordinal(memory_v3::OrdinalSpace space) const override {
        return fallback_.next_ordinal(space);
    }

    [[nodiscard]] std::optional<memory_v3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        if (run_ordinal_ && run_ordinal == *run_ordinal_ && run_ref_) return run_ref_;
        return fallback_.run_ref(run_ordinal);
    }

    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(
        memory_v3::RelationSubject subject) const override {
        if (run_ordinal_ && subject.ordinal == *run_ordinal_ && relation_ref_) return relation_ref_;
        return fallback_.relation_ref(subject);
    }

    [[nodiscard]] std::optional<memory_v3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        if (lineage_ordinal_ && lineage_ordinal == *lineage_ordinal_ && lineage_ref_) return lineage_ref_;
        return fallback_.lineage_ref(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner,
                                                                 std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override {
        return fallback_.effect_id_segment(owner, run, effect_id_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(
        std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const override {
        return fallback_.capsule_segment(owner, source_run, lineage_head_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override {
        return fallback_.synthesis_head_segment(owner, run, head_id_digest);
    }

    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override {
        if (owner == owner_ordinal_ && lineage_ordinal_ && lineage == *lineage_ordinal_ && head_generation_ordinal_ &&
            generation_ordinal == *head_generation_ordinal_) {
            return head_generation_locator_;
        }
        return fallback_.generation(owner, lineage, generation_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner,
                                                             memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        if (owner == owner_ordinal_) {
            for (const auto& [key, row] : rows_) {
                if (key.kind == record_v3::StreamKind::Relation && key.subject == parent.ordinal && row &&
                    row->columns.child_run_ordinal == child_run) {
                    return row->has_child_row ? std::optional<std::uint64_t>(key.sequence) : std::nullopt;
                }
            }
        }
        return fallback_.child_segment(owner, parent, child_run);
    }

    [[nodiscard]] bool has_child_row(std::uint64_t owner,
                                     memory_v3::RelationSubject parent,
                                     std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        if (owner == owner_ordinal_) {
            const record_v3::SegmentKey key{record_v3::StreamKind::Relation, parent.ordinal, relation_segment_sequence};
            if (const auto it = rows_.find(key); it != rows_.end()) {
                if (it->second && it->second->columns.child_run_ordinal == child_run) {
                    return it->second->has_child_row;
                }
            }
        }
        return fallback_.has_child_row(owner, parent, child_run, relation_segment_sequence);
    }

    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, memory_v3::RelationSubject parent) const override {
        return fallback_.children_of(owner, parent);
    }

    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey& key) const override {
        if (is_local_subject(key)) {
            const auto& row = ensure_row(key);
            return row ? std::optional<memory_v3::StoredSegmentColumns>(row->columns) : std::nullopt;
        }
        return fallback_.segment_columns(key);
    }

    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t           subject) const override {
        switch (kind) {
            case record_v3::StreamKind::Run:
                if (run_ordinal_ && subject == *run_ordinal_ && run_ref_) {
                    if (!run_first_sequence_) run_first_sequence_ = fallback_.first_sequence(kind, subject);
                    return run_first_sequence_;
                }
                break;
            case record_v3::StreamKind::Relation:
                if (run_ordinal_ && subject == *run_ordinal_ && relation_ref_) {
                    if (!relation_first_sequence_) relation_first_sequence_ = fallback_.first_sequence(kind, subject);
                    return relation_first_sequence_;
                }
                break;
            case record_v3::StreamKind::Lineage:
                if (lineage_ordinal_ && subject == *lineage_ordinal_ && lineage_ref_) {
                    if (!lineage_first_sequence_) lineage_first_sequence_ = fallback_.first_sequence(kind, subject);
                    return lineage_first_sequence_;
                }
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
        return fallback_.first_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        switch (kind) {
            case record_v3::StreamKind::Run:
                if (run_ordinal_ && subject == *run_ordinal_ && run_ref_) return run_ref_->sequence;
                break;
            case record_v3::StreamKind::Relation:
                if (run_ordinal_ && subject == *run_ordinal_ && relation_ref_) return relation_ref_->sequence;
                break;
            case record_v3::StreamKind::Lineage:
                if (lineage_ordinal_ && subject == *lineage_ordinal_ && lineage_ref_) return lineage_ref_->sequence;
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
        return fallback_.head_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<record_v3::StreamHead> head(record_v3::StreamKind kind,
                                                            std::uint64_t subject) const override {
        const auto seq = head_sequence(kind, subject);
        if (!seq) return std::nullopt;
        const record_v3::SegmentKey key{kind, subject, *seq};
        if (is_local_subject(key)) {
            const auto& row = ensure_row(key);
            if (!row) return std::nullopt;
            return record_v3::StreamHead{*seq, record_v3::decode_segment_header(row->stored.segment.header)};
        }
        return fallback_.head(kind, subject);
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_write_source(
        std::span<const memory_v3::StreamId> streams) const override {
        return fallback_.open_write_source(streams);
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_point_read_source(
        const record_v3::SegmentKey& target) const override {
        if (is_local_subject(target)) {
            return std::make_unique<PointSource>(*this, target);
        }
        return fallback_.open_point_read_source(target);
    }

    [[nodiscard]] std::unique_ptr<record_v3::SegmentSource> open_replay_source(
        memory_v3::StreamId stream) const override {
        return fallback_.open_replay_source(stream);
    }

    [[nodiscard]] std::optional<memory_v3::ReencodedStreamInfo> reencoded_stream_info(
        memory_v3::StreamId stream) const override {
        return fallback_.reencoded_stream_info(stream);
    }

    [[nodiscard]] std::optional<memory_v3::SharedBlobRow> find_shared_blob(std::uint64_t    owner_ordinal,
                                                                           std::string_view digest) const override {
        return fallback_.find_shared_blob(owner_ordinal, digest);
    }

    [[nodiscard]] bool has_segment_blob_edge(std::uint64_t       owner_ordinal,
                                             record_v3::StreamKind src_stream_kind,
                                             std::uint64_t       src_subject_ordinal,
                                             std::uint64_t       src_sequence,
                                             std::string_view    blob_digest) const override {
        return fallback_.has_segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence,
                                               blob_digest);
    }

private:
    class PointSource final : public record_v3::SegmentSource {
    public:
        PointSource(const SingleHeadLayoutView& view, record_v3::SegmentKey target)
            : view_(view), target_(target), direct_keys_{target} {}

        [[nodiscard]] std::uint64_t stream_first_sequence(record_v3::StreamKind kind,
                                                          std::uint64_t           subject) const override {
            return view_.first_sequence(kind, subject).value_or(1);
        }

        std::vector<std::optional<record_v3::StoredSegment>> fetch(
            std::span<const record_v3::SegmentKey> keys) override {
            if (!peers_expanded_ && view_.is_local_subject(target_)) {
                peers_expanded_ = true;
                const auto& trow = view_.ensure_row(target_);
                if (trow && trow->stored.peers) {
                    for (const auto& peer : record_v3::decode_transaction_peers(*trow->stored.peers)) {
                        direct_keys_.emplace(peer.kind, peer.subject, peer.sequence);
                    }
                }
            }
            std::vector<record_v3::SegmentKey> local_keys;
            std::vector<record_v3::SegmentKey> non_local_keys;
            for (const auto& key : keys) {
                if (view_.is_local_subject(key)) {
                    local_keys.push_back(key);
                } else {
                    non_local_keys.push_back(key);
                }
            }
            view_.ensure_rows(local_keys);
            std::vector<std::optional<record_v3::StoredSegment>> non_local_results;
            std::size_t                                          non_local_idx = 0;
            if (!non_local_keys.empty()) {
                if (!fallback_source_) {
                    fallback_source_ = view_.fallback_.open_point_read_source(target_);
                }
                non_local_results = fallback_source_->fetch(non_local_keys);
            }
            std::vector<std::optional<record_v3::StoredSegment>> out;
            out.reserve(keys.size());
            for (const auto& key : keys) {
                if (view_.is_local_subject(key)) {
                    const auto& row = view_.ensure_row(key);
                    if (row) {
                        if (view_.sqlite_layout_ != nullptr) {
                            view_.sqlite_layout_->record_segment_fetch(direct_keys_.count(key) == 0);
                        }
                        out.push_back(row->stored);
                    } else {
                        out.emplace_back(std::nullopt);
                    }
                } else {
                    out.push_back(non_local_idx < non_local_results.size() ? std::move(non_local_results[non_local_idx++])
                                                                           : std::optional<record_v3::StoredSegment>{});
                }
            }
            return out;
        }

    private:
        const SingleHeadLayoutView&             view_;
        record_v3::SegmentKey                   target_;
        std::set<record_v3::SegmentKey>         direct_keys_;
        bool                                    peers_expanded_ = false;
        std::unique_ptr<record_v3::SegmentSource> fallback_source_;
    };

    [[nodiscard]] bool is_local_subject(const record_v3::SegmentKey& key) const noexcept {
        switch (key.kind) {
            case record_v3::StreamKind::Run:
                return run_ordinal_ && key.subject == *run_ordinal_;
            case record_v3::StreamKind::Relation:
                return run_ordinal_ && key.subject == *run_ordinal_;
            case record_v3::StreamKind::Lineage:
                return lineage_ordinal_ && key.subject == *lineage_ordinal_;
            case record_v3::StreamKind::CoreThread:
                return false;
        }
        return false;
    }

    void ensure_rows(std::span<const record_v3::SegmentKey> keys) const {
        if (keys.empty()) return;
        std::vector<record_v3::SegmentKey> batch;
        batch.reserve(keys.size() + 1);
        for (const auto& key : keys) {
            if (rows_.find(key) == rows_.end() &&
                std::find(batch.begin(), batch.end(), key) == batch.end()) {
                batch.push_back(key);
            }
            if (run_ordinal_ && run_ref_ &&
                key == record_v3::SegmentKey{record_v3::StreamKind::Run, *run_ordinal_, run_ref_->sequence} &&
                lineage_ordinal_ && lineage_ref_) {
                const record_v3::SegmentKey lin_key{
                    record_v3::StreamKind::Lineage, *lineage_ordinal_, lineage_ref_->sequence};
                if (rows_.find(lin_key) == rows_.end() &&
                    std::find(batch.begin(), batch.end(), lin_key) == batch.end()) {
                    batch.push_back(lin_key);
                }
            }
        }
        if (batch.empty()) return;
        if (!fetcher_) {
            const auto fetcher_sql =
                sqlite_layout_ != nullptr ? sqlite_layout_->sql() : default_sqlite_v3_statements();
            fetcher_.emplace(db_, static_cast<std::int64_t>(owner_ordinal_), fetcher_sql);
        }
        auto fetched = fetcher_->fetch(batch);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            rows_.emplace(batch[i], i < fetched.size() ? std::move(fetched[i]) : std::optional<FetchedSegmentRow>{});
        }
    }

    [[nodiscard]] const std::optional<FetchedSegmentRow>& ensure_row(const record_v3::SegmentKey& key) const {
        if (const auto it = rows_.find(key); it != rows_.end()) {
            return it->second;
        }
        ensure_rows(std::span<const record_v3::SegmentKey>(&key, 1));
        return rows_.at(key);
    }

    const memory_v3::V3LayoutSource&                                   fallback_;
    mutable bool                                                       data_version_known_ = false;
    mutable std::optional<std::uint64_t>                               data_version_;
    const SqliteLayoutSource*                                          sqlite_layout_ = nullptr;
    sqlite3*                                                           db_            = nullptr;
    std::string                                                        owner_scope_;
    std::uint64_t                                                      owner_ordinal_ = 0;
    std::optional<std::string>                                         run_id_;
    std::optional<std::uint64_t>                                       run_ordinal_;
    std::optional<std::uint64_t>                                       run_lineage_;
    std::optional<memory_v3::RunRef>                                   run_ref_;
    mutable std::optional<std::uint64_t>                               run_first_sequence_;
    std::optional<std::string>                                         lineage_id_;
    std::optional<std::uint64_t>                                       lineage_ordinal_;
    std::optional<memory_v3::LineageRef>                               lineage_ref_;
    mutable std::optional<std::uint64_t>                               lineage_first_sequence_;
    std::optional<std::uint64_t>                                       head_generation_ordinal_;
    std::optional<memory_v3::GenerationLocator>                        head_generation_locator_;
    std::optional<std::string>                                         relation_parent_id_;
    std::optional<memory_v3::RelationRef>                              relation_ref_;
    mutable std::optional<std::uint64_t>                               relation_first_sequence_;
    mutable std::optional<SqliteColumnSegmentFetcher>                  fetcher_;
    mutable std::map<record_v3::SegmentKey, std::optional<FetchedSegmentRow>> rows_;
};

// The layout of one read transaction: it answers the refs the routing read for the call, and reads the data version once
// for the call (every reader of the call, and the profile check before them, sees that one value). Without an owner it
// only forwards, keeping the data version.
class RoutedRefLayoutView final : public memory_v3::V3LayoutSource {
public:
    explicit RoutedRefLayoutView(const memory_v3::V3LayoutSource& inner) : inner_(inner) {}
    RoutedRefLayoutView(const memory_v3::V3LayoutSource& inner,
                        std::string_view                 owner_scope,
                        std::uint64_t                    owner_ordinal)
        : inner_(inner), owner_scope_(owner_scope), owner_ordinal_(owner_ordinal) {}

    void set_owner(std::string_view owner_scope, std::uint64_t owner_ordinal) {
        owner_scope_   = std::string(owner_scope);
        owner_ordinal_ = owner_ordinal;
    }

    void set_run(std::string_view             run_id,
                 std::uint64_t                ordinal,
                 memory_v3::RunRef            ref,
                 std::optional<std::uint64_t> first_sequence = std::nullopt) {
        run_id_             = std::string(run_id);
        run_ordinal_        = ordinal;
        run_ref_            = std::move(ref);
        run_first_sequence_ = first_sequence;
    }

    void set_lineage(std::string_view             lineage_id,
                     std::uint64_t                ordinal,
                     memory_v3::LineageRef        ref,
                     std::optional<std::uint64_t> first_sequence = std::nullopt) {
        lineage_id_             = std::string(lineage_id);
        lineage_ordinal_        = ordinal;
        lineage_ref_            = std::move(ref);
        lineage_first_sequence_ = first_sequence;
    }

    void set_relation(std::string_view             parent_run_id,
                      std::uint64_t                ordinal,
                      memory_v3::RelationRef       ref,
                      std::optional<std::uint64_t> first_sequence = std::nullopt) {
        relation_parent_id_      = std::string(parent_run_id);
        relation_ordinal_        = ordinal;
        relation_ref_            = std::move(ref);
        relation_first_sequence_ = first_sequence;
    }

    [[nodiscard]] std::uint64_t                serial() const noexcept override { return inner_.serial(); }
    [[nodiscard]] bool                         has_external_writers() const noexcept override {
        return inner_.has_external_writers();
    }

    [[nodiscard]] std::optional<std::uint64_t> data_version() const override {
        if (!data_version_known_) {
            data_version_       = inner_.data_version();
            data_version_known_ = true;
        }
        return data_version_;
    }

    [[nodiscard]] std::optional<std::uint64_t> find_owner(std::string_view owner_scope) const override {
        if (owner_ordinal_ && owner_scope == owner_scope_) return owner_ordinal_;
        return inner_.find_owner(owner_scope);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_run(std::uint64_t owner,
                                                        std::string_view run_id) const override {
        if (owner_ordinal_ && owner == *owner_ordinal_) {
            if (run_id_ && run_id == *run_id_) return run_ordinal_;
            if (relation_parent_id_ && run_id == *relation_parent_id_) return relation_ordinal_;
        }
        return inner_.find_run(owner, run_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> find_lineage(std::uint64_t owner,
                                                            std::string_view lineage_id) const override {
        if (owner_ordinal_ && owner == *owner_ordinal_ && lineage_id_ && lineage_id == *lineage_id_) {
            return lineage_ordinal_;
        }
        return inner_.find_lineage(owner, lineage_id);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_owner(std::uint64_t run_ordinal) const override {
        if ((run_ordinal_ && run_ordinal == *run_ordinal_) ||
            (relation_ordinal_ && run_ordinal == *relation_ordinal_)) {
            return owner_ordinal_;
        }
        return inner_.run_owner(run_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> lineage_owner(std::uint64_t lineage_ordinal) const override {
        if (lineage_ordinal_ && lineage_ordinal == *lineage_ordinal_) return owner_ordinal_;
        return inner_.lineage_owner(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> run_lineage(std::uint64_t run_ordinal) const override {
        return inner_.run_lineage(run_ordinal);
    }

    [[nodiscard]] bool has_owner(std::uint64_t owner_ordinal) const override {
        if (owner_ordinal_ && owner_ordinal == *owner_ordinal_) return true;
        return inner_.has_owner(owner_ordinal);
    }

    [[nodiscard]] std::uint64_t next_ordinal(memory_v3::OrdinalSpace space) const override {
        return inner_.next_ordinal(space);
    }

    [[nodiscard]] std::optional<memory_v3::RunRef> run_ref(std::uint64_t run_ordinal) const override {
        if (run_ordinal_ && run_ordinal == *run_ordinal_ && run_ref_) return run_ref_;
        return inner_.run_ref(run_ordinal);
    }

    [[nodiscard]] std::optional<memory_v3::RelationRef> relation_ref(
        memory_v3::RelationSubject subject) const override {
        if (relation_ordinal_ && subject.ordinal == *relation_ordinal_ && relation_ref_) return relation_ref_;
        return inner_.relation_ref(subject);
    }

    [[nodiscard]] std::optional<memory_v3::LineageRef> lineage_ref(std::uint64_t lineage_ordinal) const override {
        if (lineage_ordinal_ && lineage_ordinal == *lineage_ordinal_ && lineage_ref_) return lineage_ref_;
        return inner_.lineage_ref(lineage_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> effect_id_segment(std::uint64_t owner, std::uint64_t run,
                                                                 std::string_view effect_id_digest) const override {
        return inner_.effect_id_segment(owner, run, effect_id_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> capsule_segment(
        std::uint64_t owner, std::uint64_t source_run, std::string_view lineage_head_digest) const override {
        return inner_.capsule_segment(owner, source_run, lineage_head_digest);
    }

    [[nodiscard]] std::optional<std::uint64_t> synthesis_head_segment(
        std::uint64_t owner, std::uint64_t run, std::string_view head_id_digest) const override {
        return inner_.synthesis_head_segment(owner, run, head_id_digest);
    }

    [[nodiscard]] std::optional<memory_v3::GenerationLocator> generation(
        std::uint64_t owner, std::uint64_t lineage, std::uint64_t generation_ordinal) const override {
        return inner_.generation(owner, lineage, generation_ordinal);
    }

    [[nodiscard]] std::optional<std::uint64_t> child_segment(std::uint64_t owner,
                                                             memory_v3::RelationSubject parent,
                                                             std::uint64_t child_run) const override {
        return inner_.child_segment(owner, parent, child_run);
    }

    [[nodiscard]] bool has_child_row(std::uint64_t owner, memory_v3::RelationSubject parent, std::uint64_t child_run,
                                     std::uint64_t relation_segment_sequence) const override {
        return inner_.has_child_row(owner, parent, child_run, relation_segment_sequence);
    }

    [[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> children_of(
        std::uint64_t owner, memory_v3::RelationSubject parent) const override {
        return inner_.children_of(owner, parent);
    }

    [[nodiscard]] std::optional<memory_v3::StoredSegmentColumns> segment_columns(
        const record_v3::SegmentKey& key) const override {
        return inner_.segment_columns(key);
    }

    [[nodiscard]] std::optional<std::uint64_t> first_sequence(record_v3::StreamKind kind,
                                                              std::uint64_t           subject) const override {
        switch (kind) {
            case record_v3::StreamKind::Run:
                if (run_ordinal_ && subject == *run_ordinal_ && run_ref_) {
                    if (!run_first_sequence_) run_first_sequence_ = inner_.first_sequence(kind, subject);
                    return run_first_sequence_;
                }
                break;
            case record_v3::StreamKind::Relation:
                if (relation_ordinal_ && subject == *relation_ordinal_ && relation_ref_) {
                    if (!relation_first_sequence_) relation_first_sequence_ = inner_.first_sequence(kind, subject);
                    return relation_first_sequence_;
                }
                break;
            case record_v3::StreamKind::Lineage:
                if (lineage_ordinal_ && subject == *lineage_ordinal_ && lineage_ref_) {
                    if (!lineage_first_sequence_) lineage_first_sequence_ = inner_.first_sequence(kind, subject);
                    return lineage_first_sequence_;
                }
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
        return inner_.first_sequence(kind, subject);
    }

    [[nodiscard]] std::optional<std::uint64_t> head_sequence(record_v3::StreamKind kind,
                                                             std::uint64_t subject) const override {
        switch (kind) {
            case record_v3::StreamKind::Run:
                if (run_ordinal_ && subject == *run_ordinal_ && run_ref_) return run_ref_->sequence;
                break;
            case record_v3::StreamKind::Relation:
                if (relation_ordinal_ && subject == *relation_ordinal_ && relation_ref_) return relation_ref_->sequence;
                break;
            case record_v3::StreamKind::Lineage:
                if (lineage_ordinal_ && subject == *lineage_ordinal_ && lineage_ref_) return lineage_ref_->sequence;
                break;
            case record_v3::StreamKind::CoreThread:
                break;
        }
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
    const memory_v3::V3LayoutSource&        inner_;
    mutable bool                            data_version_known_ = false;
    mutable std::optional<std::uint64_t>    data_version_;
    std::string                             owner_scope_;
    std::optional<std::uint64_t>            owner_ordinal_;
    std::optional<std::string>              run_id_;
    std::optional<std::uint64_t>            run_ordinal_;
    std::optional<memory_v3::RunRef>        run_ref_;
    mutable std::optional<std::uint64_t>    run_first_sequence_;
    std::optional<std::string>              lineage_id_;
    std::optional<std::uint64_t>            lineage_ordinal_;
    std::optional<memory_v3::LineageRef>    lineage_ref_;
    mutable std::optional<std::uint64_t>    lineage_first_sequence_;
    std::optional<std::string>              relation_parent_id_;
    std::optional<std::uint64_t>            relation_ordinal_;
    std::optional<memory_v3::RelationRef>   relation_ref_;
    mutable std::optional<std::uint64_t>    relation_first_sequence_;
};

template <typename Ref>
struct RoutedStreamInfo {
    SqliteStreamLayout           layout = SqliteStreamLayout::Absent;
    std::optional<std::uint64_t> owner_ordinal;
    std::optional<std::uint64_t> subject_ordinal;
    std::optional<Ref>           ref;
    std::optional<std::uint64_t> first_sequence;
};

[[nodiscard]] RoutedStreamInfo<memory_v3::RunRef> route_run_with_ref(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          run_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) throw std::invalid_argument("SQLite database handle must not be null");
    if (owner_scope.empty() || run_id.empty()) return {};
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_run_route(owner_scope, run_id)) {
            return {*cached, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
        }
    }
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(db, resolved_sql->select_v2_run_head_exists, owner_scope, run_id));
    RoutedStreamInfo<memory_v3::RunRef> out;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        out.owner_ordinal = owner_ord;
        if (const auto run_ord = v3_layout.find_run(*owner_ord, run_id)) {
            out.subject_ordinal = run_ord;
            out.ref             = v3_layout.run_ref(*run_ord);
        }
    }
    out.layout = choose_layout(has_v2, out.ref.has_value(), out.ref ? out.ref->from_v2 : false, "run", run_id);
    if (out.ref) {
        out.first_sequence = out.ref->from_v2
                                 ? (out.subject_ordinal ? v3_layout.first_sequence(record_v3::StreamKind::Run, *out.subject_ordinal)
                                                        : std::nullopt)
                                 : std::nullopt;
    }
    return out;
}

[[nodiscard]] RoutedStreamInfo<memory_v3::LineageRef> route_lineage_with_ref(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          lineage_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) throw std::invalid_argument("SQLite database handle must not be null");
    if (owner_scope.empty() || lineage_id.empty()) return {};
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_lineage_route(owner_scope, lineage_id)) {
            return {*cached, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
        }
    }
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(db, resolved_sql->select_v2_lineage_head_exists, owner_scope, lineage_id));
    RoutedStreamInfo<memory_v3::LineageRef> out;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        out.owner_ordinal = owner_ord;
        if (const auto lin_ord = v3_layout.find_lineage(*owner_ord, lineage_id)) {
            out.subject_ordinal = lin_ord;
            out.ref             = v3_layout.lineage_ref(*lin_ord);
        }
    }
    out.layout =
        choose_layout(has_v2, out.ref.has_value(), out.ref ? out.ref->from_v2 : false, "lineage", lineage_id);
    if (out.ref) {
        out.first_sequence =
            out.ref->from_v2
                ? (out.subject_ordinal ? v3_layout.first_sequence(record_v3::StreamKind::Lineage, *out.subject_ordinal)
                                       : std::nullopt)
                : std::optional<std::uint64_t>(1);
    }
    return out;
}

[[nodiscard]] RoutedStreamInfo<memory_v3::RelationRef> route_relation_with_ref(
    sqlite3*                                  db,
    const memory_v3::V3LayoutSource&          v3_layout,
    const SqliteStreamRouteCache*             route_cache,
    std::string_view                          owner_scope,
    std::string_view                          parent_run_id,
    const EmptyV2Cache*                       empty_v2_cache,
    std::optional<std::uint64_t>              known_data_version,
    std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) throw std::invalid_argument("SQLite database handle must not be null");
    if (owner_scope.empty() || parent_run_id.empty()) return {};
    if (route_cache != nullptr) {
        if (const auto cached = route_cache->cached_relation_route(owner_scope, parent_run_id)) {
            return {*cached, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
        }
    }
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(
                         db, resolved_sql->select_v2_relation_head_exists, owner_scope, parent_run_id));
    RoutedStreamInfo<memory_v3::RelationRef> out;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        out.owner_ordinal = owner_ord;
        if (const auto parent_ord = v3_layout.find_run(*owner_ord, parent_run_id)) {
            out.subject_ordinal = parent_ord;
            out.ref             = v3_layout.relation_ref(memory_v3::RelationSubject{*parent_ord});
        }
    }
    out.layout =
        choose_layout(has_v2, out.ref.has_value(), out.ref ? out.ref->from_v2 : false, "relation", parent_run_id);
    if (out.ref) {
        out.first_sequence =
            out.ref->from_v2
                ? (out.subject_ordinal ? v3_layout.first_sequence(record_v3::StreamKind::Relation, *out.subject_ordinal)
                                       : std::nullopt)
                : std::nullopt;
    }
    return out;
}

template <typename V3Fn, typename V2Fn>
decltype(auto) dispatch_routed_run_head(const SqliteLayoutSource& sqlite_layout,
                                        sqlite3*                  db,
                                        SqliteV3Codec&            codec,
                                        bool                      keep_cold_reads,
                                        bool                      reload_profiles_on_v3,
                                        std::string_view          owner,
                                        std::string_view          run_id,
                                        V3Fn&&                    v3_fn,
                                        V2Fn&&                    v2_fn) {
    using Result = decltype(invoke_v3_dispatch(
        v3_fn, std::declval<const memory_v3::V3Reader&>(), SqliteStreamLayout::V3));
    if (owner.empty() || run_id.empty()) return Result{};
    return in_read_transaction(db, [&]() -> Result {
        const auto routed = sqlite_layout.read_routed_run_head(owner, run_id);
        const auto layout = choose_layout(
            routed.has_v2, routed.ref.has_value(), routed.ref ? routed.ref->from_v2 : false, "run", run_id);
        if (layout == SqliteStreamLayout::Absent) return Result{};
        if (layout == SqliteStreamLayout::V2) return std::forward<V2Fn>(v2_fn)();
        SingleHeadLayoutView view(sqlite_layout, db, owner, *routed.owner_ordinal);
        view.set_run(run_id, *routed.run_ordinal, routed.lineage_ordinal,
                     routed.lineage_id ? std::optional<std::string_view>(*routed.lineage_id) : std::nullopt,
                     *routed.ref, routed.first_sequence);
        if (routed.lineage_ordinal && routed.lineage_id && routed.lineage_ref &&
            (!routed.lineage_has_v2 || routed.lineage_ref->from_v2)) {
            const bool head_gen_matches =
                routed.head_generation_locator &&
                routed.head_generation_locator->lineage_segment_sequence == routed.lineage_ref->sequence;
            view.set_lineage(*routed.lineage_id, *routed.lineage_ordinal, *routed.lineage_ref,
                             head_gen_matches ? routed.head_generation_ordinal : std::nullopt,
                             head_gen_matches ? routed.head_generation_locator : std::nullopt,
                             routed.lineage_first_sequence);
        }
        return with_profile_reload_retry(codec, reload_profiles_on_v3, view, [&] {
            return read_keeping_after_checks(
                codec.env(keep_cold_reads && sqlite_allows_keep(db)), view, layout, v3_fn);
        });
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) dispatch_routed_lineage_head(const SqliteLayoutSource& sqlite_layout,
                                            sqlite3*                  db,
                                            SqliteV3Codec&            codec,
                                            bool                      keep_cold_reads,
                                            bool                      reload_profiles_on_v3,
                                            std::string_view          owner,
                                            std::string_view          lineage_id,
                                            V3Fn&&                    v3_fn,
                                            V2Fn&&                    v2_fn) {
    using Result = decltype(invoke_v3_dispatch(
        v3_fn, std::declval<const memory_v3::V3Reader&>(), SqliteStreamLayout::V3));
    if (owner.empty() || lineage_id.empty()) return Result{};
    return in_read_transaction(db, [&]() -> Result {
        const auto routed = sqlite_layout.read_routed_lineage_head(owner, lineage_id);
        const auto layout = choose_layout(
            routed.has_v2, routed.ref.has_value(), routed.ref ? routed.ref->from_v2 : false, "lineage", lineage_id);
        if (layout == SqliteStreamLayout::Absent) return Result{};
        if (layout == SqliteStreamLayout::V2) return std::forward<V2Fn>(v2_fn)();
        SingleHeadLayoutView view(sqlite_layout, db, owner, *routed.owner_ordinal);
        view.set_lineage(lineage_id, *routed.lineage_ordinal, *routed.ref, routed.head_generation_ordinal,
                         routed.head_generation_locator, routed.first_sequence);
        return with_profile_reload_retry(codec, reload_profiles_on_v3, view, [&] {
            return read_keeping_after_checks(
                codec.env(keep_cold_reads && sqlite_allows_keep(db)), view, layout, v3_fn);
        });
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) dispatch_routed_relation_head(const SqliteLayoutSource& sqlite_layout,
                                             sqlite3*                  db,
                                             SqliteV3Codec&            codec,
                                             bool                      keep_cold_reads,
                                             bool                      reload_profiles_on_v3,
                                             std::string_view          owner,
                                             std::string_view          parent_run_id,
                                             V3Fn&&                    v3_fn,
                                             V2Fn&&                    v2_fn) {
    using Result = decltype(invoke_v3_dispatch(
        v3_fn, std::declval<const memory_v3::V3Reader&>(), SqliteStreamLayout::V3));
    if (owner.empty() || parent_run_id.empty()) return Result{};
    return in_read_transaction(db, [&]() -> Result {
        const auto routed = sqlite_layout.read_routed_relation_head(owner, parent_run_id);
        const auto layout = choose_layout(
            routed.has_v2, routed.ref.has_value(), routed.ref ? routed.ref->from_v2 : false, "relation", parent_run_id);
        if (layout == SqliteStreamLayout::Absent) return Result{};
        if (layout == SqliteStreamLayout::V2) return std::forward<V2Fn>(v2_fn)();
        SingleHeadLayoutView view(sqlite_layout, db, owner, *routed.owner_ordinal);
        view.set_relation(parent_run_id, *routed.parent_run_ordinal, *routed.ref, routed.first_sequence);
        return with_profile_reload_retry(codec, reload_profiles_on_v3, view, [&] {
            return read_keeping_after_checks(
                codec.env(keep_cold_reads && sqlite_allows_keep(db)), view, layout, v3_fn);
        });
    });
}

template <typename V3Fn>
decltype(auto) invoke_v3_reads_with_retry(SqliteV3Codec&                        codec,
                                          const memory_v3::V3LayoutSource&      layout,
                                          std::string_view                      owner_scope,
                                          bool                                  keep_cold_reads,
                                          bool                                  reload_profiles_on_v3,
                                          std::unique_ptr<memory_v3::V3Reads>&  slot,
                                          V3Fn&&                                v3_fn,
                                          memory_v3::PendingKeepBatch*          deferred_keeps = nullptr) {
    const auto make_env = [&]() {
        return deferred_keeps != nullptr ? codec.deferred_write_eval_env(deferred_keeps)
                                         : codec.env(keep_cold_reads);
    };
    const auto get_reads = [&]() -> memory_v3::V3Reads& {
        prepare_profiles(codec, reload_profiles_on_v3, layout);
        if (!slot) {
            slot = std::make_unique<memory_v3::V3Reads>(make_env(), layout, owner_scope);
        }
        return *slot;
    };
    // A read that throws (a refusal of the stored bytes, or a check of the caller's on what was read) drops the reads and
    // what they remembered of the run, so that nothing a failing read filled answers a later one.
    try {
        return std::forward<V3Fn>(v3_fn)(get_reads());
    } catch (const record_v3::RecordV3Error& err) {
        if (reload_profiles_on_v3 || err.code() != record_v3::RecordV3ErrorCode::UnknownProfile) {
            slot.reset();
            throw;
        }
        codec.reload_profiles();
        slot = std::make_unique<memory_v3::V3Reads>(make_env(), layout, owner_scope);
        try {
            return std::forward<V3Fn>(v3_fn)(*slot);
        } catch (...) {
            slot.reset();
            throw;
        }
    } catch (...) {
        slot.reset();
        throw;
    }
}

template <typename Result>
Result make_absent_dispatch_result() {
    if constexpr (std::is_void_v<Result>) {
        return;
    } else if constexpr (std::is_default_constructible_v<Result>) {
        return Result{};
    } else if constexpr (std::is_same_v<Result,
                                        transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>>) {
        return Result(std::vector<ProgramJavaScriptCommandJournalEntry>{});
    } else if constexpr (std::is_same_v<Result, transition::Borrowed<std::vector<ProgramContextPublication>>>) {
        return Result(std::vector<ProgramContextPublication>{});
    } else if constexpr (std::is_same_v<Result, transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>>) {
        return Result(std::vector<ProgramChildSynthesisRecord>{});
    } else {
        return Result(std::vector<HookOutboxEntry>{});
    }
}

std::vector<ProgramChildRelation> union_child_relations_impl(
    sqlite3*                                  db,
    const SqliteV2ReadBackend&                v2,
    SqliteV3Codec&                            v3_codec,
    const memory_v3::V3LayoutSource&          v3_layout,
    std::string_view                          owner_scope,
    std::string_view                          parent_run_id,
    bool                                      open_only,
    bool                                      keep_cold_reads,
    bool                                      reload_profiles_on_v3,
    bool                                      prefer_v3_routing,
    const EmptyV2Cache*                       empty_v2_cache = nullptr,
    std::shared_ptr<const SqliteV3Statements> sql            = {}) {
    if (owner_scope.empty() || parent_run_id.empty()) return {};
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, &v3_codec);
    if (!prefer_v3_routing && resolved_sql->legacy_v2_enabled) {
        if (auto fast = v2.child_relations_if_no_v3(owner_scope, parent_run_id, open_only); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return in_read_transaction(db, [&]() -> std::vector<ProgramChildRelation> {
        RoutedRefLayoutView                call_layout(v3_layout);
        const std::optional<std::uint64_t> owner_ord = v3_layout.find_owner(owner_scope);
        const std::optional<std::uint64_t> parent_ord =
            owner_ord ? v3_layout.find_run(*owner_ord, parent_run_id) : std::nullopt;
        const std::optional<memory_v3::RelationRef> rel_ref =
            parent_ord ? v3_layout.relation_ref(memory_v3::RelationSubject{*parent_ord}) : std::nullopt;
        const bool is_seeded = rel_ref && rel_ref->from_v2;
        if (owner_ord && parent_ord && rel_ref) {
            call_layout.set_owner(owner_scope, *owner_ord);
            const auto first_seq = is_seeded
                                       ? v3_layout.first_sequence(record_v3::StreamKind::Relation, *parent_ord)
                                       : std::optional<std::uint64_t>{};
            call_layout.set_relation(parent_run_id, *parent_ord, *rel_ref, first_seq);
        }
        const auto throw_missing_seeded_v2 = [&]() {
            throw SqliteV3Error(SqliteV3ErrorReason::DualStreamLayout,
                                "SQLite v2-seeded v3 ref is missing its legacy head for relation '" +
                                    std::string(parent_run_id) + "'");
        };
        const bool keep = keep_cold_reads && sqlite_allows_keep(db);
        const auto read_v3_only = [&]() -> std::vector<ProgramChildRelation> {
            if (is_seeded) throw_missing_seeded_v2();
            auto v3_rows = with_profile_reload_retry(v3_codec, reload_profiles_on_v3, call_layout, [&] {
                const memory_v3::V3Reader v3_reader(v3_codec.env(keep), call_layout);
                return v3_reader.child_relations(owner_scope, parent_run_id, open_only);
            });
            std::sort(v3_rows.begin(), v3_rows.end(),
                      [](const ProgramChildRelation& lhs, const ProgramChildRelation& rhs) {
                          if (lhs.ordinal() != rhs.ordinal()) return lhs.ordinal() < rhs.ordinal();
                          return lhs.child_run_id() < rhs.child_run_id();
                      });
            return v3_rows;
        };
        if (!resolved_sql->legacy_v2_enabled) {
            return read_v3_only();
        }
        if (empty_v2_cache != nullptr && keep) {
            const auto dv = call_layout.data_version();
            if (empty_v2_cache->all_v2_tables_empty(db, dv)) {
                return read_v3_only();
            }
        }
        if (is_seeded && !legacy_row_exists(db, resolved_sql->select_v2_relation_head_exists, owner_scope, parent_run_id)) {
            throw_missing_seeded_v2();
        }
        auto v2_rows = v2.child_relations(owner_scope, parent_run_id, false);
        auto v3_rows = with_profile_reload_retry(v3_codec, reload_profiles_on_v3, call_layout, [&] {
            const memory_v3::V3Reader v3_reader(v3_codec.env(keep), call_layout);
            return v3_reader.child_relations(owner_scope, parent_run_id, false);
        });

        std::map<std::string, ProgramChildRelation, std::less<>> merged;
        for (auto& row : v2_rows) {
            const std::string key = row.child_run_id();
            merged.insert_or_assign(key, std::move(row));
        }
        for (auto& row : v3_rows) {
            const auto existing = merged.find(row.child_run_id());
            if (existing != merged.end() && is_seeded && row.row_version() <= existing->second.row_version()) {
                throw std::invalid_argument(
                    "Stored seeded v3 child relation row version did not advance past legacy v2 row");
            }
            if (existing == merged.end() || row.row_version() >= existing->second.row_version()) {
                const std::string key = row.child_run_id();
                merged.insert_or_assign(key, std::move(row));
            }
        }

        std::vector<ProgramChildRelation> out;
        out.reserve(merged.size());
        for (auto& [child_id, row] : merged) {
            (void)child_id;
            if (!open_only || row.is_open()) {
                out.push_back(std::move(row));
            }
        }
        std::sort(out.begin(), out.end(), [](const ProgramChildRelation& lhs, const ProgramChildRelation& rhs) {
            if (lhs.ordinal() != rhs.ordinal()) return lhs.ordinal() < rhs.ordinal();
            return lhs.child_run_id() < rhs.child_run_id();
        });
        return out;
    });
}

template <typename Entry, typename BoundaryFn, typename LoadV2RunFn, typename RunCountFn, typename V2ListFn,
          typename SeqFn>
[[nodiscard]] std::vector<Entry> splice_v3_seeded_counted_tail(std::uint64_t            after_sequence,
                                                               memory_v3::HistoryReason reason,
                                                               std::string_view         label,
                                                               BoundaryFn&&             boundary_fn,
                                                               LoadV2RunFn&&            load_v2_run,
                                                               RunCountFn&&             run_count_fn,
                                                               V2ListFn&&               v2_list_fn,
                                                               SeqFn&&                  seq_fn) {
    auto v3_tail = boundary_fn();
    if (!v3_tail.reached_first_v3) {
        return std::move(v3_tail.entries);
    }
    const auto v2_run = load_v2_run();
    if (!v2_run || !v3_tail.earliest_before || run_count_fn(*v2_run) != *v3_tail.earliest_before) {
        throw memory_v3::HistoryCorrupt(
            reason,
            "v2 run head " + std::string(label) + " count does not match the first v3 segment boundary");
    }
    if (*v3_tail.earliest_before <= after_sequence) {
        return std::move(v3_tail.entries);
    }
    auto v2_entries = v2_list_fn();
    const std::uint64_t expected_count = *v3_tail.earliest_before - after_sequence;
    if (v2_entries.size() != expected_count) {
        throw memory_v3::HistoryCorrupt(
            reason,
            "v2 " + std::string(label) + " before v3 seam do not match the expected sequence range");
    }
    for (std::size_t i = 0; i < v2_entries.size(); ++i) {
        if (seq_fn(v2_entries[i]) != after_sequence + i + 1) {
            throw memory_v3::HistoryCorrupt(
                reason,
                "v2 " + std::string(label) + " before v3 seam are not contiguous");
        }
    }
    v2_entries.insert(v2_entries.end(),
                      std::make_move_iterator(v3_tail.entries.begin()),
                      std::make_move_iterator(v3_tail.entries.end()));
    return v2_entries;
}

struct ReaderSeededHistories {
    std::optional<ProgramRunRecord>                   run_record;
    std::vector<ProgramContextPublication>            contexts;
    std::vector<ProgramChildSynthesisRecord>          syntheses;
    std::vector<HookOutboxEntry>                      hooks;
    std::vector<ProgramJavaScriptCommandJournalEntry> commands;
    std::set<std::string, std::less<>>                invalid_hook_invocations;
};

[[nodiscard]] ReaderSeededHistories load_reader_seeded_histories(const memory_v3::V3Reader& reader,
                                                                 const SqliteV2ReadBackend& v2,
                                                                 std::string_view           owner,
                                                                 std::string_view           run_id,
                                                                 bool                       check_hook_transitions) {
    const auto v2_head = v2.run_publication_head(owner, run_id);
    if (!v2_head) {
        throw memory_v3::StoredSegmentCorrupt(
            memory_v3::CorruptReason::NoTableRow, "seeded v3 run is missing its v2 head");
    }
    ReaderSeededHistories out;
    out.contexts  = v2.context_publications(owner, run_id, 0);
    out.syntheses = v2.child_syntheses(owner, run_id);
    out.commands  = v2.javascript_commands(owner, run_id, 0);
    transition::HookHeadFold fold;
    for (const auto& entry : v2.hook_outbox_entries(owner, run_id)) {
        fold.append(entry);
    }
    const auto head_run = reader.splice_seeded_histories(
        owner, run_id, v2_head->journal_record, check_hook_transitions,
        out.contexts, out.syntheses, fold, out.commands, out.invalid_hook_invocations);
    if (!head_run) {
        throw memory_v3::StoredSegmentCorrupt(
            memory_v3::CorruptReason::NoTableRow, "seeded v3 run has no head segment");
    }
    out.run_record = *head_run;
    out.hooks      = std::move(fold).heads();
    return out;
}

}  // namespace

SqliteStreamLayout route_run_stream(sqlite3*                                  db,
                                    const memory_v3::V3LayoutSource&          v3_layout,
                                    std::string_view                          owner_scope,
                                    std::string_view                          run_id,
                                    const EmptyV2Cache*                       empty_v2_cache,
                                    std::optional<std::uint64_t>              known_data_version,
                                    std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    if (owner_scope.empty() || run_id.empty()) return SqliteStreamLayout::Absent;
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(db, resolved_sql->select_v2_run_head_exists, owner_scope, run_id));
    std::optional<memory_v3::RunRef> ref;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        if (const auto run_ord = v3_layout.find_run(*owner_ord, run_id)) {
            ref = v3_layout.run_ref(*run_ord);
        }
    }
    return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "run", run_id);
}

SqliteStreamLayout route_lineage_stream(sqlite3*                                  db,
                                        const memory_v3::V3LayoutSource&          v3_layout,
                                        std::string_view                          owner_scope,
                                        std::string_view                          lineage_id,
                                        const EmptyV2Cache*                       empty_v2_cache,
                                        std::optional<std::uint64_t>              known_data_version,
                                        std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    if (owner_scope.empty() || lineage_id.empty()) return SqliteStreamLayout::Absent;
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(db, resolved_sql->select_v2_lineage_head_exists, owner_scope, lineage_id));
    std::optional<memory_v3::LineageRef> ref;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        if (const auto lin_ord = v3_layout.find_lineage(*owner_ord, lineage_id)) {
            ref = v3_layout.lineage_ref(*lin_ord);
        }
    }
    return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "lineage", lineage_id);
}

SqliteStreamLayout route_relation_stream(sqlite3*                                  db,
                                         const memory_v3::V3LayoutSource&          v3_layout,
                                         std::string_view                          owner_scope,
                                         std::string_view                          parent_run_id,
                                         const EmptyV2Cache*                       empty_v2_cache,
                                         std::optional<std::uint64_t>              known_data_version,
                                         std::shared_ptr<const SqliteV3Statements> sql) {
    if (db == nullptr) {
        throw std::invalid_argument("SQLite database handle must not be null");
    }
    if (owner_scope.empty() || parent_run_id.empty()) return SqliteStreamLayout::Absent;
    const auto resolved_sql = resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, nullptr);
    const bool has_v2 =
        !resolved_sql->legacy_v2_enabled
            ? false
            : ((empty_v2_cache != nullptr && known_data_version.has_value() &&
                empty_v2_cache->all_v2_tables_empty(db, known_data_version))
                   ? false
                   : legacy_row_exists(
                         db, resolved_sql->select_v2_relation_head_exists, owner_scope, parent_run_id));
    std::optional<memory_v3::RelationRef> ref;
    if (const auto owner_ord = v3_layout.find_owner(owner_scope)) {
        if (const auto parent_ord = v3_layout.find_run(*owner_ord, parent_run_id)) {
            ref = v3_layout.relation_ref(memory_v3::RelationSubject{*parent_ord});
        }
    }
    return choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "relation", parent_run_id);
}

std::optional<std::string> lookup_run_id_by_ordinal(sqlite3*                                  db,
                                                    std::uint64_t                             run_ordinal,
                                                    std::shared_ptr<const SqliteV3Statements> sql) {
    if (sql == nullptr) {
        throw std::invalid_argument("lookup_run_id_by_ordinal requires non-null SqliteV3Statements");
    }
    return lookup_id_by_ordinal(db, sql->select_run_id_by_ordinal, run_ordinal);
}

std::optional<std::string> lookup_lineage_id_by_ordinal(sqlite3*                                  db,
                                                        std::uint64_t                             lineage_ordinal,
                                                        std::shared_ptr<const SqliteV3Statements> sql) {
    if (sql == nullptr) {
        throw std::invalid_argument("lookup_lineage_id_by_ordinal requires non-null SqliteV3Statements");
    }
    return lookup_id_by_ordinal(db, sql->select_lineage_id_by_ordinal, lineage_ordinal);
}

std::vector<ProgramChildRelation> union_child_relations(const SqliteV2ReadBackend&                v2,
                                                        SqliteV3Codec&                            v3_codec,
                                                        const memory_v3::V3LayoutSource&          v3_layout,
                                                        std::string_view                          owner_scope,
                                                        std::string_view                          parent_run_id,
                                                        bool                                      open_only,
                                                        std::shared_ptr<const SqliteV3Statements> sql) {
    return union_child_relations_impl(v3_codec.db(), v2, v3_codec, v3_layout, owner_scope, parent_run_id, open_only,
                                      true, true, false, nullptr, std::move(sql));
}

SqliteMixedReader::SqliteMixedReader(sqlite3*                                  db,
                                     const SqliteV2ReadBackend&                v2,
                                     SqliteV3Codec&                            v3_codec,
                                     const memory_v3::V3LayoutSource&          v3_layout,
                                     detail::RunRecordCache*                   run_record_cache,
                                     bool                                      keep_cold_reads,
                                     bool                                      reload_profiles_on_v3,
                                     bool                                      prefer_v3_routing,
                                     const SqliteStreamRouteCache*             route_cache,
                                     const EmptyV2Cache*                       empty_v2_cache,
                                     std::shared_ptr<const SqliteV3Statements> sql,
                                     memory_v3::PendingKeepBatch*              deferred_keeps)
    : db_(db),
      v2_(v2),
      v3_codec_(v3_codec),
      v3_layout_(v3_layout),
      run_record_cache_(run_record_cache),
      keep_cold_reads_(keep_cold_reads && sqlite_allows_keep(db)),
      reload_profiles_on_v3_(reload_profiles_on_v3),
      prefer_v3_routing_(prefer_v3_routing),
      route_cache_(route_cache),
      empty_v2_cache_(empty_v2_cache),
      sql_(resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, &v3_codec)),
      deferred_keeps_(deferred_keeps) {
    if (db_ == nullptr) {
        throw std::invalid_argument("SqliteMixedReader requires a non-null sqlite3 handle");
    }
}

bool SqliteMixedReader::effective_keep_cold_reads() const noexcept {
    return keep_cold_reads_ && sqlite_allows_keep(db_);
}

memory_v3::V3CodecEnv SqliteMixedReader::make_v3_env() const noexcept {
    return deferred_keeps_ != nullptr ? v3_codec_.deferred_write_eval_env(deferred_keeps_)
                                      : v3_codec_.env(effective_keep_cold_reads());
}

memory_v3::V3Reader SqliteMixedReader::v3_reader() const {
    if (reload_profiles_on_v3_) {
        v3_codec_.reload_profiles();
    }
    return memory_v3::V3Reader(make_v3_env(), v3_layout_);
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReader::dispatch_run(std::string_view owner,
                                               std::string_view run_id,
                                               V3Fn&&           v3_fn,
                                               V2Fn&&           v2_fn) const {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner.empty() || run_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        RoutedRefLayoutView view(v3_layout_);
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
        const auto routed =
            route_run_with_ref(db_, v3_layout_, route_cache_, owner, run_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(routed.layout)) {
            if (routed.owner_ordinal && routed.subject_ordinal && routed.ref) {
                view.set_owner(owner, *routed.owner_ordinal);
                view.set_run(run_id, *routed.subject_ordinal, *routed.ref, routed.first_sequence);
            }
            return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                return read_keeping_after_checks(make_v3_env(), view, routed.layout, v3_fn);
            });
        }
        if (routed.layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReader::dispatch_lineage(std::string_view owner,
                                                   std::string_view lineage_id,
                                                   V3Fn&&           v3_fn,
                                                   V2Fn&&           v2_fn) const {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner.empty() || lineage_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        RoutedRefLayoutView view(v3_layout_);
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
        const auto routed =
            route_lineage_with_ref(db_, v3_layout_, route_cache_, owner, lineage_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(routed.layout)) {
            if (routed.owner_ordinal && routed.subject_ordinal && routed.ref) {
                view.set_owner(owner, *routed.owner_ordinal);
                view.set_lineage(lineage_id, *routed.subject_ordinal, *routed.ref, routed.first_sequence);
            }
            return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                return read_keeping_after_checks(make_v3_env(), view, routed.layout, v3_fn);
            });
        }
        if (routed.layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReader::dispatch_relation(std::string_view owner,
                                                    std::string_view parent_run_id,
                                                    V3Fn&&           v3_fn,
                                                    V2Fn&&           v2_fn) const {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner.empty() || parent_run_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        RoutedRefLayoutView view(v3_layout_);
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
        const auto routed = route_relation_with_ref(
            db_, v3_layout_, route_cache_, owner, parent_run_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(routed.layout)) {
            if (routed.owner_ordinal && routed.subject_ordinal && routed.ref) {
                view.set_owner(owner, *routed.owner_ordinal);
                view.set_relation(parent_run_id, *routed.subject_ordinal, *routed.ref, routed.first_sequence);
            }
            return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                return read_keeping_after_checks(make_v3_env(), view, routed.layout, v3_fn);
            });
        }
        if (routed.layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

std::optional<ProgramRunPublicationHead> SqliteMixedReader::run_publication_head(
    std::string_view owner, std::string_view run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) {
        auto head = r.run_publication_head(owner, run_id);
        if (run_record_cache_ != nullptr) {
            if (!head) {
                run_record_cache_->erase(owner, run_id);
            } else {
                head->run_record = run_record_cache_->intern(owner, run_id, head->run_record);
            }
        }
        return head;
    };
    const auto read_v2 = [&] { return v2_.run_publication_head(owner, run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_run_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner, run_id,
                read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.run_publication_head_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(owner, run_id, read_v3, read_v2);
}

std::optional<ProgramCommandPublicationHead> SqliteMixedReader::command_publication_head(
    std::string_view owner, std::string_view run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r, bool is_seeded) {
        auto head = r.command_publication_head(owner, run_id);
        if (is_seeded && head && !head->latest_command) {
            if (auto v2_head = v2_.command_publication_head(owner, run_id); v2_head && v2_head->latest_command) {
                head->latest_command = std::move(v2_head->latest_command);
                detail::validate_command_publication_head(*head, owner, run_id);
            }
        }
        if (run_record_cache_ != nullptr) {
            if (!head) {
                run_record_cache_->erase(owner, run_id);
            } else {
                head->run_record = run_record_cache_->intern(owner, run_id, head->run_record);
            }
        }
        return head;
    };
    const auto read_v2 = [&] { return v2_.command_publication_head(owner, run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_run_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner, run_id,
                read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.command_publication_head_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(owner, run_id, read_v3, read_v2);
}

std::optional<ProgramRunRecord> SqliteMixedReader::run(std::string_view owner, std::string_view run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) {
        auto record = r.run(owner, run_id);
        if (run_record_cache_ != nullptr) {
            if (!record) {
                run_record_cache_->erase(owner, run_id);
            } else {
                *record = run_record_cache_->intern(owner, run_id, *record);
            }
        }
        return record;
    };
    const auto read_v2 = [&] { return v2_.run(owner, run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_run_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner, run_id,
                read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.run_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(owner, run_id, read_v3, read_v2);
}

std::optional<ProgramJournalRecord> SqliteMixedReader::latest(std::string_view owner, std::string_view run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) { return r.latest(owner, run_id); };
    const auto read_v2 = [&] { return v2_.latest(owner, run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_run_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner, run_id,
                read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.latest_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(owner, run_id, read_v3, read_v2);
}

std::vector<ProgramEvent> SqliteMixedReader::events(
    std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.events_if_no_v3(owner, run_id, after_sequence); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return r.events(owner, run_id, after_sequence);
            return splice_v3_seeded_counted_tail<ProgramEvent>(
                after_sequence, memory_v3::HistoryReason::EventSequence, "event",
                [&] { return r.events_with_boundary(owner, run_id, after_sequence); },
                [&] { return v2_.run(owner, run_id); },
                [](const ProgramRunRecord& rec) { return rec.event_sequence(); },
                [&] { return v2_.events(owner, run_id, after_sequence); },
                [](const ProgramEvent& ev) { return ev.sequence; });
        },
        [&] { return v2_.events(owner, run_id, after_sequence); });
}

std::vector<ProgramEffectOutboxEntry> SqliteMixedReader::effects(
    std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.effects_if_no_v3(owner, run_id, after_sequence); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return r.effects(owner, run_id, after_sequence);
            return splice_v3_seeded_counted_tail<ProgramEffectOutboxEntry>(
                after_sequence, memory_v3::HistoryReason::EffectSequence, "effect",
                [&] { return r.effects_with_boundary(owner, run_id, after_sequence); },
                [&] { return v2_.run(owner, run_id); },
                [](const ProgramRunRecord& rec) { return rec.effect_sequence(); },
                [&] { return v2_.effects(owner, run_id, after_sequence); },
                [](const ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
        },
        [&] { return v2_.effects(owner, run_id, after_sequence); });
}

std::vector<ProgramJavaScriptCommandJournalEntry> SqliteMixedReader::javascript_commands(
    std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.javascript_commands_if_no_v3(owner, run_id, after_sequence); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return r.javascript_commands(owner, run_id, after_sequence);
            auto v3_tail = r.javascript_commands_with_boundary(owner, run_id, after_sequence);
            if (!v3_tail.reached_first_v3) return std::move(v3_tail.commands);
            auto v2_all = v2_.javascript_commands(owner, run_id, 0);
            const std::uint64_t expected_next = v2_all.empty() ? 1 : v2_all.back().sequence() + 1;
            if (v3_tail.earliest_sequence && *v3_tail.earliest_sequence != expected_next) {
                throw memory_v3::HistoryCorrupt(
                    memory_v3::HistoryReason::CommandSequence,
                    "v3 seeded commands do not follow the v2 command sequence");
            }
            std::vector<ProgramJavaScriptCommandJournalEntry> out;
            for (auto& cmd : v2_all) {
                if (cmd.sequence() > after_sequence) out.push_back(std::move(cmd));
            }
            out.insert(out.end(),
                       std::make_move_iterator(v3_tail.commands.begin()),
                       std::make_move_iterator(v3_tail.commands.end()));
            return out;
        },
        [&] { return v2_.javascript_commands(owner, run_id, after_sequence); });
}

std::vector<ProgramContextPublication> SqliteMixedReader::context_publications(
    std::string_view owner, std::string_view run_id, std::uint64_t after_sequence) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.context_publications_if_no_v3(owner, run_id, after_sequence); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return verified_v3_context_publications(r, owner, run_id, after_sequence);
            auto histories = load_reader_seeded_histories(r, v2_, owner, run_id, false);
            if (!transition::context_chain_is_intact(histories.contexts)) {
                throw std::invalid_argument("Stored Program context history is not contiguous");
            }
            std::vector<ProgramContextPublication> out;
            for (auto& ctx : histories.contexts) {
                if (ctx.epoch.sequence() > after_sequence) out.push_back(std::move(ctx));
            }
            return out;
        },
        [&] { return v2_.context_publications(owner, run_id, after_sequence); });
}

std::vector<ProgramChildSynthesisRecord> SqliteMixedReader::child_syntheses(
    std::string_view owner, std::string_view run_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.child_syntheses_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return r.child_syntheses(owner, run_id);
            return load_reader_seeded_histories(r, v2_, owner, run_id, false).syntheses;
        },
        [&] { return v2_.child_syntheses(owner, run_id); });
}

std::vector<HookOutboxEntry> SqliteMixedReader::hook_outbox_entries(
    std::string_view owner, std::string_view run_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.hook_outbox_entries_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (!is_seeded) return verified_v3_hook_outbox_entries(r, owner, run_id);
            auto histories = load_reader_seeded_histories(r, v2_, owner, run_id, false);
            if (!histories.run_record ||
                !is_valid_program_hook_history_append({}, histories.hooks, *histories.run_record)) {
                throw std::invalid_argument("Stored Program hook outbox history is corrupt");
            }
            return std::move(histories.hooks);
        },
        [&] { return v2_.hook_outbox_entries(owner, run_id); });
}

void SqliteMixedReader::verify_stored_history(std::string_view owner, std::string_view run_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (!v2_.verify_stored_history_if_no_v3(owner, run_id).has_v3_stream) return;
    }
    dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (is_seeded) {
                (void)splice_v3_seeded_counted_tail<ProgramEvent>(
                    0, memory_v3::HistoryReason::EventSequence, "event",
                    [&] { return r.events_with_boundary(owner, run_id, 0); },
                    [&] { return v2_.run(owner, run_id); },
                    [](const ProgramRunRecord& rec) { return rec.event_sequence(); },
                    [&] { return v2_.events(owner, run_id, 0); },
                    [](const ProgramEvent& ev) { return ev.sequence; });
                (void)splice_v3_seeded_counted_tail<ProgramEffectOutboxEntry>(
                    0, memory_v3::HistoryReason::EffectSequence, "effect",
                    [&] { return r.effects_with_boundary(owner, run_id, 0); },
                    [&] { return v2_.run(owner, run_id); },
                    [](const ProgramRunRecord& rec) { return rec.effect_sequence(); },
                    [&] { return v2_.effects(owner, run_id, 0); },
                    [](const ProgramEffectOutboxEntry& eff) { return eff.sequence(); });
                const auto histories = load_reader_seeded_histories(r, v2_, owner, run_id, true);
                if (!transition::context_chain_is_intact(histories.contexts)) {
                    throw std::invalid_argument("Stored Program context history is not contiguous");
                }
                if (!histories.run_record || !histories.invalid_hook_invocations.empty() ||
                    !is_valid_program_hook_history_append({}, histories.hooks, *histories.run_record)) {
                    throw std::invalid_argument("Stored Program hook outbox history is corrupt");
                }
                memory_v3::verify_v3_run_shared_blobs(v3_codec_.env(false), v3_layout_, owner, run_id,
                                                      histories.run_record ? &*histories.run_record : nullptr);
                return;
            }
            const auto history = r.histories_with_head(owner, run_id);
            if (!history) return;
            if (!transition::context_chain_is_intact(history->contexts)) {
                throw std::invalid_argument("Stored Program context history is not contiguous");
            }
            if (!is_valid_program_hook_history_append({}, history->hooks, history->run_record)) {
                throw std::invalid_argument("Stored Program hook outbox history is corrupt");
            }
            memory_v3::verify_v3_run_shared_blobs(v3_codec_.env(false), v3_layout_, owner, run_id,
                                                  &history->run_record);
        },
        [&] { v2_.verify_stored_history(owner, run_id); });
}

std::optional<MigrationPlan> SqliteMixedReader::migration_plan(
    std::string_view owner, std::string_view run_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.migration_plan_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (is_seeded) return v2_.migration_plan(owner, run_id);
            return r.migration_plan(owner, run_id);
        },
        [&] { return v2_.migration_plan(owner, run_id); });
}

std::optional<ProgramRunLineage> SqliteMixedReader::lineage(
    std::string_view owner, std::string_view lineage_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) { return r.lineage(owner, lineage_id); };
    const auto read_v2 = [&] { return v2_.lineage(owner, lineage_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_lineage_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner,
                lineage_id, read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.lineage_if_no_v3(owner, lineage_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_lineage(owner, lineage_id, read_v3, read_v2);
}

std::optional<ProgramRunLineage> SqliteMixedReader::run_lineage(
    std::string_view owner, std::string_view run_id) const {
    if (owner.empty() || run_id.empty()) return std::nullopt;
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return in_read_transaction(db_, [&]() -> std::optional<ProgramRunLineage> {
                const auto routed   = sqlite_layout->read_routed_run_head(owner, run_id);
                const auto r_layout = choose_layout(
                    routed.has_v2, routed.ref.has_value(), routed.ref ? routed.ref->from_v2 : false, "run", run_id);
                if (r_layout == SqliteStreamLayout::Absent) return std::nullopt;
                if (is_v3_layout(r_layout)) {
                    if (routed.lineage_ordinal) {
                        const auto lin_layout = choose_layout(
                            routed.lineage_has_v2, routed.lineage_ref.has_value(),
                            routed.lineage_ref ? routed.lineage_ref->from_v2 : false, "lineage",
                            routed.lineage_id ? std::string_view(*routed.lineage_id) : std::string_view{});
                        if (lin_layout == SqliteStreamLayout::V2 && routed.lineage_id) {
                            return v2_.lineage(owner, *routed.lineage_id);
                        }
                        const bool keep = effective_keep_cold_reads();
                        if (routed.lineage_id && routed.lineage_ref) {
                            SingleHeadLayoutView view(*sqlite_layout, db_, owner, *routed.owner_ordinal);
                            view.set_run(run_id, *routed.run_ordinal, routed.lineage_ordinal, *routed.lineage_id,
                                         *routed.ref, routed.first_sequence);
                            const bool head_gen_matches =
                                routed.head_generation_locator &&
                                routed.head_generation_locator->lineage_segment_sequence == routed.lineage_ref->sequence;
                            view.set_lineage(*routed.lineage_id, *routed.lineage_ordinal, *routed.lineage_ref,
                                             head_gen_matches ? routed.head_generation_ordinal : std::nullopt,
                                             head_gen_matches ? routed.head_generation_locator : std::nullopt,
                                             routed.lineage_first_sequence);
                            return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                                return memory_v3::V3Reader(make_v3_env(), view).run_lineage(owner, run_id);
                            });
                        }
                        const RoutedRefLayoutView call_layout(v3_layout_);
                        return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, call_layout, [&] {
                            return memory_v3::V3Reader(make_v3_env(), call_layout).run_lineage(owner, run_id);
                        });
                    }
                    if (r_layout != SqliteStreamLayout::V3Seeded) return std::nullopt;
                }
                const auto lin_id = v2_.run_lineage_id(owner, run_id);
                if (!lin_id) return std::nullopt;
                RoutedRefLayoutView view(v3_layout_);
                const auto known_dv =
                    (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
                const auto lin_routed = route_lineage_with_ref(
                    db_, v3_layout_, route_cache_, owner, *lin_id, empty_v2_cache_, known_dv, sql_);
                if (is_v3_layout(lin_routed.layout)) {
                    if (lin_routed.owner_ordinal && lin_routed.subject_ordinal && lin_routed.ref) {
                        view.set_owner(owner, *lin_routed.owner_ordinal);
                        view.set_lineage(*lin_id, *lin_routed.subject_ordinal, *lin_routed.ref,
                                         lin_routed.first_sequence);
                    }
                    return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                        return memory_v3::V3Reader(make_v3_env(), view).lineage(owner, *lin_id);
                    });
                }
                return v2_.run_lineage(owner, run_id);
            });
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.run_lineage_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return in_read_transaction(db_, [&]() -> std::optional<ProgramRunLineage> {
        RoutedRefLayoutView view(v3_layout_);
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
        const auto run_routed =
            route_run_with_ref(db_, v3_layout_, route_cache_, owner, run_id, empty_v2_cache_, known_dv, sql_);
        if (run_routed.layout == SqliteStreamLayout::Absent) return std::nullopt;
        if (is_v3_layout(run_routed.layout)) {
            const auto owner_ord = run_routed.owner_ordinal ? run_routed.owner_ordinal : v3_layout_.find_owner(owner);
            const auto run_ord   = (run_routed.subject_ordinal && owner_ord == run_routed.owner_ordinal)
                                       ? run_routed.subject_ordinal
                                       : (owner_ord ? v3_layout_.find_run(*owner_ord, run_id) : std::nullopt);
            const auto lin_ord   = run_ord ? v3_layout_.run_lineage(*run_ord) : std::nullopt;
            if (lin_ord) {
                auto lin_id = route_cache_ != nullptr ? route_cache_->cached_lineage_id(*lin_ord) : std::nullopt;
                if (!lin_id) lin_id = lookup_lineage_id_by_ordinal(db_, *lin_ord, sql_);
                if (lin_id) {
                    const auto lin_routed = route_lineage_with_ref(
                        db_, v3_layout_, route_cache_, owner, *lin_id, empty_v2_cache_, known_dv, sql_);
                    if (is_v3_layout(lin_routed.layout)) {
                        if (lin_routed.owner_ordinal && lin_routed.subject_ordinal && lin_routed.ref) {
                            view.set_owner(owner, *lin_routed.owner_ordinal);
                            view.set_lineage(*lin_id, *lin_routed.subject_ordinal, *lin_routed.ref,
                                             lin_routed.first_sequence);
                        }
                        return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                            if (lin_routed.owner_ordinal && lin_routed.subject_ordinal && lin_routed.ref) {
                                return memory_v3::V3Reader(make_v3_env(), view).lineage(owner, *lin_id);
                            }
                            return memory_v3::V3Reader(make_v3_env(), view).run_lineage(owner, run_id);
                        });
                    }
                    if (lin_routed.layout == SqliteStreamLayout::V2) return v2_.lineage(owner, *lin_id);
                }
                return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                    return memory_v3::V3Reader(make_v3_env(), view).run_lineage(owner, run_id);
                });
            }
            if (run_routed.layout != SqliteStreamLayout::V3Seeded) return std::nullopt;
        }

        const auto lin_id = v2_.run_lineage_id(owner, run_id);
        if (!lin_id) return std::nullopt;
        const auto lin_routed =
            route_lineage_with_ref(db_, v3_layout_, route_cache_, owner, *lin_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(lin_routed.layout)) {
            if (lin_routed.owner_ordinal && lin_routed.subject_ordinal && lin_routed.ref) {
                view.set_owner(owner, *lin_routed.owner_ordinal);
                view.set_lineage(*lin_id, *lin_routed.subject_ordinal, *lin_routed.ref, lin_routed.first_sequence);
            }
            return with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                return memory_v3::V3Reader(make_v3_env(), view).lineage(owner, *lin_id);
            });
        }
        return v2_.run_lineage(owner, run_id);
    });
}

std::optional<ProgramRunLineage> SqliteMixedReader::lineage_head(
    std::string_view owner, std::string_view lineage_id, std::string_view head_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.lineage_head_if_no_v3(owner, lineage_id, head_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_lineage(
        owner, lineage_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (head_id.empty()) return std::optional<ProgramRunLineage>{};
            if (auto found = r.lineage_head(owner, lineage_id, head_id)) return found;
            return is_seeded ? v2_.lineage_head(owner, lineage_id, head_id)
                             : std::optional<ProgramRunLineage>{};
        },
        [&] { return v2_.lineage_head(owner, lineage_id, head_id); });
}

std::optional<ProgramRunGeneration> SqliteMixedReader::generation(
    std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.generation_if_no_v3(owner, lineage_id, generation); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_lineage(
        owner, lineage_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (generation == 0) return std::optional<ProgramRunGeneration>{};
            if (auto found = r.generation(owner, lineage_id, generation)) return found;
            return is_seeded ? v2_.generation(owner, lineage_id, generation)
                             : std::optional<ProgramRunGeneration>{};
        },
        [&] { return v2_.generation(owner, lineage_id, generation); });
}

std::optional<ProgramTransitionPublication> SqliteMixedReader::generation_initial_publication(
    std::string_view owner, std::string_view lineage_id, std::uint64_t generation) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.generation_initial_publication_if_no_v3(owner, lineage_id, generation);
            !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_lineage(
        owner, lineage_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (generation == 0) return std::optional<ProgramTransitionPublication>{};
            if (auto found = r.generation_initial_publication(owner, lineage_id, generation)) return found;
            return is_seeded ? v2_.generation_initial_publication(owner, lineage_id, generation)
                             : std::optional<ProgramTransitionPublication>{};
        },
        [&] { return v2_.generation_initial_publication(owner, lineage_id, generation); });
}

std::optional<GraphMigrationCapsule> SqliteMixedReader::graph_migration_capsule(
    std::string_view owner, std::string_view run_id, std::string_view source_lineage_head_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.graph_migration_capsule_if_no_v3(owner, run_id, source_lineage_head_id);
            !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (source_lineage_head_id.empty()) return std::optional<GraphMigrationCapsule>{};
            if (auto found = r.graph_migration_capsule(owner, run_id, source_lineage_head_id)) return found;
            return is_seeded ? v2_.graph_migration_capsule(owner, run_id, source_lineage_head_id)
                             : std::optional<GraphMigrationCapsule>{};
        },
        [&] { return v2_.graph_migration_capsule(owner, run_id, source_lineage_head_id); });
}

std::optional<ProgramExecutionLease> SqliteMixedReader::execution_lease(
    std::string_view owner, std::string_view run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) { return r.execution_lease(owner, run_id); };
    const auto read_v2 = [&] { return v2_.execution_lease(owner, run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_run_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner, run_id,
                read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.execution_lease_if_no_v3(owner, run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_run(owner, run_id, read_v3, read_v2);
}

std::optional<ProgramChildRelationHead> SqliteMixedReader::child_relation_head(
    std::string_view owner, std::string_view parent_run_id) const {
    const auto read_v3 = [&](const memory_v3::V3Reader& r) {
        return r.child_relation_head(owner, parent_run_id);
    };
    const auto read_v2 = [&] { return v2_.child_relation_head(owner, parent_run_id); };
    if (prefer_v3_routing_) {
        if (const auto* sqlite_layout = dynamic_cast<const SqliteLayoutSource*>(&v3_layout_)) {
            return dispatch_routed_relation_head(
                *sqlite_layout, db_, v3_codec_, effective_keep_cold_reads(), reload_profiles_on_v3_, owner,
                parent_run_id, read_v3, read_v2);
        }
    }
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.child_relation_head_if_no_v3(owner, parent_run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_relation(owner, parent_run_id, read_v3, read_v2);
}

std::optional<ProgramChildRelation> SqliteMixedReader::child_relation(
    std::string_view owner, std::string_view parent_run_id, std::string_view child_run_id) const {
    if (!prefer_v3_routing_ && sql_->legacy_v2_enabled) {
        if (auto fast = v2_.child_relation_if_no_v3(owner, parent_run_id, child_run_id); !fast.has_v3_stream) {
            return std::move(fast.value);
        }
    }
    return dispatch_relation(
        owner, parent_run_id,
        [&](const memory_v3::V3Reader& r, bool is_seeded) {
            if (child_run_id.empty()) return std::optional<ProgramChildRelation>{};
            if (auto found = r.child_relation(owner, parent_run_id, child_run_id)) return found;
            return is_seeded ? v2_.child_relation(owner, parent_run_id, child_run_id)
                             : std::optional<ProgramChildRelation>{};
        },
        [&] { return v2_.child_relation(owner, parent_run_id, child_run_id); });
}

std::vector<ProgramChildRelation> SqliteMixedReader::child_relations(
    std::string_view owner, std::string_view parent_run_id, bool open_only) const {
    return union_child_relations_impl(db_, v2_, v3_codec_, v3_layout_, owner, parent_run_id, open_only,
                                      effective_keep_cold_reads(), reload_profiles_on_v3_, prefer_v3_routing_,
                                      empty_v2_cache_, sql_);
}

bool SqliteMixedReader::writer_is_stale(
    std::string_view owner, std::string_view run_id, std::uint64_t expected_fence) const {
    return dispatch_run(
        owner, run_id,
        [&](const memory_v3::V3Reader& r) { return r.writer_is_stale(owner, run_id, expected_fence); },
        [&] {
            if (const auto rec = v2_.run(owner, run_id)) {
                return transition::writer_fence_is_below_stored(expected_fence, rec->continuation().fence);
            }
            return false;
        });
}

std::optional<memory_v3::CurrentRun> SqliteMixedReader::v3_current_run(
    std::string_view owner, std::string_view run_id, std::string_view request_journal_id,
    bool with_migration_plan) const {
    if (owner.empty() || run_id.empty()) return std::nullopt;
    return in_read_transaction(db_, [&]() -> std::optional<memory_v3::CurrentRun> {
        RoutedRefLayoutView view(v3_layout_);
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? view.data_version() : std::optional<std::uint64_t>{};
        const auto routed =
            route_run_with_ref(db_, v3_layout_, route_cache_, owner, run_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(routed.layout)) {
            if (routed.owner_ordinal && routed.subject_ordinal && routed.ref) {
                view.set_owner(owner, *routed.owner_ordinal);
                view.set_run(run_id, *routed.subject_ordinal, *routed.ref, routed.first_sequence);
            }
            const bool is_seeded  = (routed.layout == SqliteStreamLayout::V3Seeded);
            auto       current    = with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, view, [&] {
                return memory_v3::V3Reader(make_v3_env(), view)
                    .current_run(owner, run_id, request_journal_id, with_migration_plan && !is_seeded);
            });
            if (is_seeded && current && with_migration_plan) {
                current->migration_plan = v2_.migration_plan(owner, run_id);
            }
            return current;
        }
        return std::nullopt;
    });
}

SqliteMixedReads::SqliteMixedReads(sqlite3*                                  db,
                                   std::string_view                          owner_scope,
                                   transition::TransitionReads&              v2_reads,
                                   SqliteV3Codec&                            v3_codec,
                                   const memory_v3::V3LayoutSource&          v3_layout,
                                   detail::GenerationCache*                  generations,
                                   bool                                      keep_cold_reads,
                                   bool                                      reload_profiles_on_v3,
                                   const SqliteStreamRouteCache*             route_cache,
                                   const EmptyV2Cache*                       empty_v2_cache,
                                   std::shared_ptr<const SqliteV3Statements> sql,
                                   memory_v3::PendingKeepBatch*              deferred_keeps)
    : db_(db),
      owner_scope_(owner_scope),
      v2_reads_(v2_reads),
      v3_codec_(v3_codec),
      v3_layout_(v3_layout),
      generations_(generations),
      keep_cold_reads_(keep_cold_reads && sqlite_allows_keep(db)),
      reload_profiles_on_v3_(reload_profiles_on_v3),
      route_cache_(route_cache),
      empty_v2_cache_(empty_v2_cache),
      sql_(resolve_mixed_sql(std::move(sql), &v3_layout, empty_v2_cache, &v3_codec)),
      deferred_keeps_(deferred_keeps) {
    if (db_ == nullptr) {
        throw std::invalid_argument("SqliteMixedReads requires a non-null sqlite3 handle");
    }
}

SqliteMixedReads::~SqliteMixedReads() = default;

bool SqliteMixedReads::effective_keep_cold_reads() const noexcept {
    return keep_cold_reads_ && sqlite_allows_keep(db_);
}

memory_v3::V3CodecEnv SqliteMixedReads::make_v3_env() const noexcept {
    return deferred_keeps_ != nullptr ? v3_codec_.deferred_write_eval_env(deferred_keeps_)
                                      : v3_codec_.env(effective_keep_cold_reads());
}

void SqliteMixedReads::seed_latest_command(
    std::string_view run_id, std::optional<ProgramJavaScriptCommandJournalEntry> command) {
    seeded_latest_commands_.insert_or_assign(std::string(run_id), std::move(command));
}

void SqliteMixedReads::seed_vouched_history(
    std::string_view run_id, std::shared_ptr<const detail::OwnHeadHints::VouchedRunHistory> vouched) {
    seeded_vouched_.insert_or_assign(std::string(run_id), std::move(vouched));
}

memory_v3::V3Reads& SqliteMixedReads::ensure_v3_reads() {
    prepare_profiles(v3_codec_, reload_profiles_on_v3_, v3_layout_);
    if (!v3_reads_) {
        v3_reads_ = std::make_unique<memory_v3::V3Reads>(
            deferred_keeps_ != nullptr ? v3_codec_.deferred_write_eval_env(deferred_keeps_)
                                       : v3_codec_.env(keep_cold_reads_),
            v3_layout_, owner_scope_);
    }
    return *v3_reads_;
}

const SqliteMixedReads::SeededHistories& SqliteMixedReads::ensure_seeded_histories(std::string_view run_id) {
    if (const auto it = seeded_histories_.find(run_id); it != seeded_histories_.end()) {
        return it->second;
    }
    const auto v2_run     = v2_reads_.run_record(run_id, transition::TransitionReads::Lock::None);
    const auto v2_journal = v2_reads_.journal_record(run_id, transition::TransitionReads::Lock::None);
    if (!v2_run || !v2_journal) {
        throw memory_v3::StoredSegmentCorrupt(
            memory_v3::CorruptReason::NoTableRow, "seeded v3 run is missing its v2 head record");
    }
    const auto  v2_contexts_guard = v2_reads_.context_history(run_id);
    const auto& v2_contexts       = v2_contexts_guard.get();
    if (!transition::context_chain_is_intact(v2_contexts)) {
        throw std::invalid_argument("Stored Program context history is not contiguous");
    }
    const auto  v2_syntheses_guard = v2_reads_.synthesis_heads(run_id);
    const auto& v2_syntheses       = v2_syntheses_guard.get();
    const auto  v2_hooks_guard     = v2_reads_.hook_heads(run_id, *v2_run);
    const auto& v2_hooks           = v2_hooks_guard.get();
    const auto  v2_commands_guard  = v2_reads_.command_log(run_id);
    const auto& v2_commands        = v2_commands_guard.get();
    transition::HookHeadFold base_fold;
    for (const auto& entry : v2_hooks) {
        base_fold.append(entry);
    }
    SeededHistories built = with_profile_reload_retry(v3_codec_, reload_profiles_on_v3_, v3_layout_, [&] {
        SeededHistories candidate;
        candidate.contexts  = v2_contexts;
        candidate.syntheses = v2_syntheses;
        candidate.commands  = v2_commands;
        transition::HookHeadFold fold = base_fold;
        const memory_v3::V3Reader reader(make_v3_env(), v3_layout_);
        const auto head_run = reader.splice_seeded_histories(
            owner_scope_, run_id, *v2_journal, true, candidate.contexts, candidate.syntheses, fold,
            candidate.commands, candidate.invalid_hook_invocations);
        if (!head_run) {
            throw memory_v3::StoredSegmentCorrupt(
                memory_v3::CorruptReason::NoTableRow, "seeded v3 run has no head segment");
        }
        candidate.run_record     = *head_run;
        candidate.hooks          = std::move(fold).heads();
        candidate.context_intact = transition::context_chain_is_intact(candidate.contexts);
        return candidate;
    });
    return seeded_histories_.emplace(std::string(run_id), std::move(built)).first->second;
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReads::dispatch_run(std::string_view run_id, V3Fn&& v3_fn, V2Fn&& v2_fn) {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner_scope_.empty() || run_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? v3_layout_.data_version() : std::optional<std::uint64_t>{};
        const auto layout = cached_or_route_run_stream(
            db_, v3_layout_, route_cache_, owner_scope_, run_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(layout)) {
            return invoke_v3_reads_with_retry(
                v3_codec_, v3_layout_, owner_scope_, keep_cold_reads_, reload_profiles_on_v3_, v3_reads_,
                [&](memory_v3::V3Reads& v3) { return invoke_v3_dispatch(v3_fn, v3, layout); }, deferred_keeps_);
        }
        if (layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReads::dispatch_lineage(std::string_view lineage_id, V3Fn&& v3_fn, V2Fn&& v2_fn) {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner_scope_.empty() || lineage_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? v3_layout_.data_version() : std::optional<std::uint64_t>{};
        const auto layout = cached_or_route_lineage_stream(
            db_, v3_layout_, route_cache_, owner_scope_, lineage_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(layout)) {
            return invoke_v3_reads_with_retry(
                v3_codec_, v3_layout_, owner_scope_, keep_cold_reads_, reload_profiles_on_v3_, v3_reads_,
                [&](memory_v3::V3Reads& v3) { return invoke_v3_dispatch(v3_fn, v3, layout); }, deferred_keeps_);
        }
        if (layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

template <typename V3Fn, typename V2Fn>
decltype(auto) SqliteMixedReads::dispatch_relation(std::string_view parent_run_id, V3Fn&& v3_fn, V2Fn&& v2_fn) {
    using Result = decltype(std::forward<V2Fn>(v2_fn)());
    if (owner_scope_.empty() || parent_run_id.empty()) {
        return make_absent_dispatch_result<Result>();
    }
    return in_read_transaction(db_, [&]() -> Result {
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? v3_layout_.data_version() : std::optional<std::uint64_t>{};
        const auto layout = cached_or_route_relation_stream(
            db_, v3_layout_, route_cache_, owner_scope_, parent_run_id, empty_v2_cache_, known_dv, sql_);
        if (is_v3_layout(layout)) {
            return invoke_v3_reads_with_retry(
                v3_codec_, v3_layout_, owner_scope_, keep_cold_reads_, reload_profiles_on_v3_, v3_reads_,
                [&](memory_v3::V3Reads& v3) { return invoke_v3_dispatch(v3_fn, v3, layout); }, deferred_keeps_);
        }
        if (layout == SqliteStreamLayout::Absent) {
            return make_absent_dispatch_result<Result>();
        }
        return std::forward<V2Fn>(v2_fn)();
    });
}

std::optional<GraphMigrationCapsule> SqliteMixedReads::graph_migration_capsule(
    std::string_view run_id, std::string_view lineage_head_id) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (lineage_head_id.empty()) return std::optional<GraphMigrationCapsule>{};
            if (auto found = v3.graph_migration_capsule(run_id, lineage_head_id)) return found;
            return is_seeded ? v2_reads_.graph_migration_capsule(run_id, lineage_head_id)
                             : std::optional<GraphMigrationCapsule>{};
        },
        [&] { return v2_reads_.graph_migration_capsule(run_id, lineage_head_id); });
}

bool SqliteMixedReads::effect_id_published(std::string_view run_id, std::string_view effect_id) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (v3.effect_id_published(run_id, effect_id)) return true;
            return is_seeded ? v2_reads_.effect_id_published(run_id, effect_id) : false;
        },
        [&] { return v2_reads_.effect_id_published(run_id, effect_id); });
}

transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> SqliteMixedReads::command_log(
    std::string_view run_id) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (is_seeded) {
                return transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
                    ensure_seeded_histories(run_id).commands);
            }
            return v3.command_log(run_id);
        },
        [&] { return v2_reads_.command_log(run_id); });
}

std::optional<ProgramJavaScriptCommandJournalEntry> SqliteMixedReads::latest_command(std::string_view run_id) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    const auto count = [this](bool seeded) noexcept {
        if (history_reads_) ++(seeded ? history_reads_->latest_commands_seeded : history_reads_->latest_commands_read);
    };
#endif
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (const auto it = seeded_latest_commands_.find(run_id);
                it != seeded_latest_commands_.end()) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
                count(true);
#endif
                return it->second;
            }
#if defined(NEOGRAPH_PROGRAM_TESTING)
            count(false);
#endif
            if (auto found = v3.latest_command(run_id)) return found;
            return is_seeded ? v2_reads_.latest_command(run_id)
                             : std::optional<ProgramJavaScriptCommandJournalEntry>{};
        },
#if defined(NEOGRAPH_PROGRAM_TESTING)
        [&] {
            count(false);
            return v2_reads_.latest_command(run_id);
        });
#else
        [&] { return v2_reads_.latest_command(run_id); });
#endif
}

std::optional<ProgramRunRecord> SqliteMixedReads::run_record(std::string_view run_id, Lock lock) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3) { return v3.run_record(run_id, lock); },
        [&] { return v2_reads_.run_record(run_id, lock); });
}

std::optional<ProgramRunLineage> SqliteMixedReads::lineage_head(std::string_view lineage_id, Lock lock) {
    return dispatch_lineage(
        lineage_id,
        [&](memory_v3::V3Reads& v3) { return v3.lineage_head(lineage_id, lock); },
        [&] { return v2_reads_.lineage_head(lineage_id, lock); });
}

std::optional<ProgramRunGeneration> SqliteMixedReads::generation(
    std::string_view lineage_id, std::uint64_t ordinal) {
    if (ordinal == 0 ||
        ordinal > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return std::nullopt;
    }
    return dispatch_lineage(
        lineage_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (generations_ != nullptr) {
                if (auto cached = generations_->get(owner_scope_, lineage_id, ordinal)) {
                    return cached;
                }
            }
            auto loaded = v3.generation(lineage_id, ordinal);
            if (!loaded && is_seeded) {
                return v2_reads_.generation(lineage_id, ordinal);
            }
            if (loaded && effective_keep_cold_reads() && generations_ != nullptr) {
                generations_->put(owner_scope_, lineage_id, ordinal, *loaded);
            }
            return loaded;
        },
        [&] { return v2_reads_.generation(lineage_id, ordinal); });
}

std::optional<std::string> SqliteMixedReads::run_lineage_id(std::string_view run_id) {
    if (owner_scope_.empty() || run_id.empty()) return std::nullopt;
    return in_read_transaction(db_, [&]() -> std::optional<std::string> {
        const auto known_dv =
            (empty_v2_cache_ != nullptr) ? v3_layout_.data_version() : std::optional<std::uint64_t>{};
        const auto run_layout = cached_or_route_run_stream(
            db_, v3_layout_, route_cache_, owner_scope_, run_id, empty_v2_cache_, known_dv, sql_);
        if (run_layout == SqliteStreamLayout::Absent) return std::nullopt;
        if (is_v3_layout(run_layout)) {
            const auto owner_ord = v3_layout_.find_owner(owner_scope_);
            const auto run_ord   = owner_ord ? v3_layout_.find_run(*owner_ord, run_id) : std::nullopt;
            const auto lin_ord   = run_ord ? v3_layout_.run_lineage(*run_ord) : std::nullopt;
            if (lin_ord) {
                auto lin_id = route_cache_ != nullptr ? route_cache_->cached_lineage_id(*lin_ord) : std::nullopt;
                if (!lin_id) lin_id = lookup_lineage_id_by_ordinal(db_, *lin_ord, sql_);
                if (lin_id) {
                    const auto lin_layout = cached_or_route_lineage_stream(
                        db_, v3_layout_, route_cache_, owner_scope_, *lin_id, empty_v2_cache_, known_dv, sql_);
                    if (lin_layout == SqliteStreamLayout::V2) return lin_id;
                }
                return invoke_v3_reads_with_retry(
                    v3_codec_, v3_layout_, owner_scope_, keep_cold_reads_, reload_profiles_on_v3_, v3_reads_,
                    [&](memory_v3::V3Reads& v3) { return v3.run_lineage_id(run_id); }, deferred_keeps_);
            }
            if (run_layout != SqliteStreamLayout::V3Seeded) return std::nullopt;
        }

        const auto lin_id = v2_reads_.run_lineage_id(run_id);
        if (lin_id) {
            (void)cached_or_route_lineage_stream(
                db_, v3_layout_, route_cache_, owner_scope_, *lin_id, empty_v2_cache_, known_dv, sql_);
        }
        return lin_id;
    });
}

transition::Borrowed<std::vector<ProgramContextPublication>> SqliteMixedReads::context_history(
    std::string_view run_id) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (history_reads_) ++history_reads_->context_histories;
#endif
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (is_seeded) {
                return transition::Borrowed<std::vector<ProgramContextPublication>>(
                    ensure_seeded_histories(run_id).contexts);
            }
            return v3.context_history(run_id);
        },
        [&] { return v2_reads_.context_history(run_id); });
}

transition::TransitionReads::LatestContextPublication SqliteMixedReads::latest_context_publication(
    std::string_view run_id) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) -> transition::TransitionReads::LatestContextPublication {
            const auto it = seeded_vouched_.find(run_id);
            if (it != seeded_vouched_.end() && it->second && it->second->context_known) {
                return {true, it->second->latest_context};
            }
            if (is_seeded) {
                const auto& histories = ensure_seeded_histories(run_id);
                if (!histories.context_intact) return {false, std::nullopt};
                if (histories.contexts.empty()) return {true, std::nullopt};
                return {true, histories.contexts.back()};
            }
            return v3.latest_context_publication(run_id);
        },
        [&] { return v2_reads_.latest_context_publication(run_id); });
}

bool SqliteMixedReads::context_history_is_intact(const std::vector<ProgramContextPublication>& history) {
    return transition::context_chain_is_intact(history);
}

transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> SqliteMixedReads::synthesis_heads(
    std::string_view run_id) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (is_seeded) {
                return transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(
                    ensure_seeded_histories(run_id).syntheses);
            }
            return v3.synthesis_heads(run_id);
        },
        [&] { return v2_reads_.synthesis_heads(run_id); });
}

transition::Borrowed<std::vector<HookOutboxEntry>> SqliteMixedReads::hook_heads(
    std::string_view run_id, const ProgramRunRecord& run) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
    if (history_reads_) ++history_reads_->hook_heads;
#endif
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (is_seeded) {
                const auto& histories = ensure_seeded_histories(run_id);
                if (!histories.invalid_hook_invocations.empty()) {
                    throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
                }
                for (const auto& entry : histories.hooks) {
                    validate_program_hook_outbox_entry(entry, run);
                }
                return transition::Borrowed<std::vector<HookOutboxEntry>>(histories.hooks);
            }
            const auto entries = v3.hook_heads(run_id, run);
            if (!is_valid_program_hook_history_append({}, entries.get(), run)) {
                throw std::invalid_argument("Stored Program hook outbox history is corrupt");
            }
            return entries;
        },
        [&] { return v2_reads_.hook_heads(run_id, run); });
}

std::optional<HookOutboxEntry> SqliteMixedReads::hook_head_for_invocation(
    std::string_view run_id, std::string_view invocation_id, const ProgramRunRecord& run) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            std::optional<HookOutboxEntry> entry;
            const auto                     it = seeded_vouched_.find(run_id);
            if (it != seeded_vouched_.end() && it->second && it->second->hooks_known) {
                const auto found = it->second->hook_heads.find(std::string(invocation_id));
                if (found == it->second->hook_heads.end()) return std::optional<HookOutboxEntry>{};
                entry = found->second;
            } else if (is_seeded) {
                const auto& histories = ensure_seeded_histories(run_id);
                if (histories.invalid_hook_invocations.contains(invocation_id)) {
                    throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
                }
                const auto& hooks = histories.hooks;
                const auto  found = std::lower_bound(
                    hooks.begin(), hooks.end(), invocation_id,
                    [](const HookOutboxEntry& candidate, std::string_view id) {
                        return candidate.data().invocation.id() < id;
                    });
                if (found == hooks.end() || found->data().invocation.id() != invocation_id) {
                    return std::optional<HookOutboxEntry>{};
                }
                entry = *found;
            } else {
                entry = v3.hook_head_for_invocation(run_id, invocation_id, run);
            }
            if (entry) validate_program_hook_outbox_entry(*entry, run);
            return entry;
        },
        [&] { return v2_reads_.hook_head_for_invocation(run_id, invocation_id, run); });
}

std::optional<ProgramJournalRecord> SqliteMixedReads::journal_record(std::string_view run_id, Lock lock) {
    return dispatch_run(
        run_id,
        [&](memory_v3::V3Reads& v3) { return v3.journal_record(run_id, lock); },
        [&] { return v2_reads_.journal_record(run_id, lock); });
}

std::optional<ProgramChildRelationHead> SqliteMixedReads::relation_head(
    std::string_view parent_run_id, Lock lock) {
    return dispatch_relation(
        parent_run_id,
        [&](memory_v3::V3Reads& v3) { return v3.relation_head(parent_run_id, lock); },
        [&] { return v2_reads_.relation_head(parent_run_id, lock); });
}

std::optional<ProgramChildRelation> SqliteMixedReads::relation_row(
    std::string_view parent_run_id, std::string_view child_run_id, Lock lock) {
    return dispatch_relation(
        parent_run_id,
        [&](memory_v3::V3Reads& v3, bool is_seeded) {
            if (child_run_id.empty()) return std::optional<ProgramChildRelation>{};
            if (auto found = v3.relation_row(parent_run_id, child_run_id, lock)) return found;
            return is_seeded ? v2_reads_.relation_row(parent_run_id, child_run_id, lock)
                             : std::optional<ProgramChildRelation>{};
        },
        [&] { return v2_reads_.relation_row(parent_run_id, child_run_id, lock); });
}

}  // namespace neograph::program::detail::sqlite_v3

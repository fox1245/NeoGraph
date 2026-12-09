#pragma once

#include "sqlite_v3_corpus_support.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace neograph::program::detail::sqlite_v3::corpus {

/// Structured ground-truth diff produced by a database mutation operator.
struct MutationRecord {
    std::string table;
    std::string key;
    std::string column;
    std::string old_value;
    std::string new_value;
};

/// Outcome classification of one corpus entry against one mutated store.
enum class MatrixOutcomeKind : std::uint8_t {
    RefusedExpected,
    RefusedOtherReason,
    NotLookedAt,
    Accepted,
};

struct MatrixCell {
    MatrixOutcomeKind kind = MatrixOutcomeKind::NotLookedAt;
    TypedReason       other_reason{};

    friend bool operator==(const MatrixCell& lhs, const MatrixCell& rhs) {
        if (lhs.kind != rhs.kind) {
            return false;
        }
        if (lhs.kind != MatrixOutcomeKind::RefusedOtherReason) {
            return true;
        }
        return lhs.other_reason == rhs.other_reason;
    }
};

struct PoisonProbeHook {
    std::string                                        table;
    std::function<void(const std::filesystem::path&)>  apply_poison;
    std::string                                        cache_key{};
};

/// Thread-safe memoization of poison-probe outcomes keyed by `(poison_target, entry)`.
class PoisonProbeCache final {
public:
    std::optional<bool> lookup(std::string_view key, CorpusEntry entry) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto                  it = entries_.find(compose_key(key, entry));
        if (it == entries_.end()) {
            return std::nullopt;
        }
        return it->second;
    }

    void store(std::string_view key, CorpusEntry entry, bool has_finding) {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_[compose_key(key, entry)] = has_finding;
    }

private:
    static std::string compose_key(std::string_view key, CorpusEntry entry) {
        return std::string(key) + "#" + std::string(entry_name(entry));
    }

    mutable std::mutex          mutex_;
    std::map<std::string, bool> entries_;
};

struct ExpectedCaseMatrixRow {
    std::string_view                                 case_id;
    std::array<MatrixCell, kAllCorpusEntries.size()> cells{};
};

/// Classification of a stored-state case whose expected reason did not fire across any entry.
enum class KnownGapKind : std::uint8_t {
    RealGap,
    ProductQuestion,
};

struct KnownGapRow {
    std::string_view case_id;
    std::string_view operator_name;
    std::string_view entries;
    std::string_view observed_outcome;
    KnownGapKind     kind = KnownGapKind::RealGap;
};

struct DatabaseRefusal {
    int         extended_errcode = 0;
    std::string message;
};

struct RefusedByDatabaseRow {
    std::string_view case_id;
    std::string_view operator_name;
    int              sqlite_extended_errcode = 0;
    std::string_view sqlite_error;

    friend constexpr bool operator==(const RefusedByDatabaseRow& lhs,
                                     const RefusedByDatabaseRow& rhs) noexcept = default;
};

inline std::string_view matrix_outcome_name(MatrixOutcomeKind kind) noexcept {
    switch (kind) {
        case MatrixOutcomeKind::RefusedExpected: return "RefusedExpected";
        case MatrixOutcomeKind::RefusedOtherReason: return "RefusedOtherReason";
        case MatrixOutcomeKind::NotLookedAt: return "NotLookedAt";
        case MatrixOutcomeKind::Accepted: return "Accepted";
    }
    return "Unknown";
}

inline std::string format_matrix_cell(const MatrixCell& cell) {
    switch (cell.kind) {
        case MatrixOutcomeKind::RefusedExpected: return "R";
        case MatrixOutcomeKind::NotLookedAt: return "N";
        case MatrixOutcomeKind::Accepted: return "A";
        case MatrixOutcomeKind::RefusedOtherReason:
            return "O(" + describe_typed_reason(cell.other_reason) + ")";
    }
    return "?";
}

namespace detail_matrix {

inline bool table_trace_applies(std::string_view table, const EntryReadTrace& trace) {
    if (table == "lineage_segment" && !trace.saw_named_read_on("lineage_ref") &&
        !trace.saw_named_read_on("generation_index")) {
        return false;
    }
    if (table == "relation_segment" && !trace.saw_named_read_on("relation_ref") &&
        !trace.saw_named_read_on("child_index")) {
        return false;
    }
    return trace.saw_named_read_on(table);
}

inline void clean_sqlite_sidecars(const std::filesystem::path& db_path) {
    for (const std::string_view suffix : {"-wal", "-shm", "-journal"}) {
        std::error_code ec;
        std::filesystem::remove(db_path.string() + std::string(suffix), ec);
    }
}

}  // namespace detail_matrix

/// Evaluates one `entry` against `mutated_db` and classifies whether `expected_reason` fired,
/// another reason fired, the entry never read the target row/table, or the damage was accepted.
inline MatrixCell evaluate_entry_cell_for_reason(const CleanCorpusStore&      baseline,
                                                 const TypedReason&           expected_reason,
                                                 const std::filesystem::path& mutated_db,
                                                 CorpusEntry                  entry,
                                                 const PoisonProbeHook&       poison_hook,
                                                 const std::filesystem::path& scratch_dir,
                                                 PoisonProbeCache*            poison_cache = nullptr) {
    EntryReadTrace trace;
    const EntryResult res = run_entry_on_store(baseline, mutated_db, entry, scratch_dir, &trace);
    if (res.has_finding) {
        if (res.reason == expected_reason ||
            (res.outer_sqlite_reason.has_value() && TypedReason{*res.outer_sqlite_reason} == expected_reason)) {
            return MatrixCell{MatrixOutcomeKind::RefusedExpected, {}};
        }
        return MatrixCell{MatrixOutcomeKind::RefusedOtherReason, res.reason};
    }

    if (!detail_matrix::table_trace_applies(poison_hook.table, trace)) {
        return MatrixCell{MatrixOutcomeKind::NotLookedAt, {}};
    }

    if (!poison_hook.apply_poison) {
        return MatrixCell{MatrixOutcomeKind::Accepted, {}};
    }

    if (!poison_hook.cache_key.empty() && poison_cache != nullptr) {
        if (const auto cached = poison_cache->lookup(poison_hook.cache_key, entry); cached.has_value()) {
            return *cached ? MatrixCell{MatrixOutcomeKind::Accepted, {}}
                           : MatrixCell{MatrixOutcomeKind::NotLookedAt, {}};
        }
    }

    std::filesystem::create_directories(scratch_dir);
    const std::filesystem::path poison_db =
        scratch_dir / (std::string(entry_name(entry)) + "-poison.db");
    std::filesystem::copy_file(mutated_db, poison_db, std::filesystem::copy_options::overwrite_existing);
    detail_matrix::clean_sqlite_sidecars(poison_db);
    poison_hook.apply_poison(poison_db);

    const EntryResult poison_res = run_entry_on_store(
        baseline, poison_db, entry, scratch_dir / (std::string(entry_name(entry)) + "-poison-run"), nullptr);
    if (!poison_hook.cache_key.empty() && poison_cache != nullptr) {
        poison_cache->store(poison_hook.cache_key, entry, poison_res.has_finding);
    }
    if (poison_res.has_finding) {
        return MatrixCell{MatrixOutcomeKind::Accepted, {}};
    }
    return MatrixCell{MatrixOutcomeKind::NotLookedAt, {}};
}

/// Evaluates one `entry` against `mutated_db` for an `InvariantEntry` from `corpus_inventory()`.
inline MatrixCell evaluate_entry_cell(const CleanCorpusStore&      baseline,
                                      const InvariantEntry&        invariant,
                                      const std::filesystem::path& mutated_db,
                                      CorpusEntry                  entry,
                                      const PoisonProbeHook&       poison_hook,
                                      const std::filesystem::path& scratch_dir,
                                      PoisonProbeCache*            poison_cache = nullptr) {
    return evaluate_entry_cell_for_reason(
        baseline, invariant.expected_reason, mutated_db, entry, poison_hook, scratch_dir, poison_cache);
}

}  // namespace neograph::program::detail::sqlite_v3::corpus

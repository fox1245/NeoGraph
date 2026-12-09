#pragma once

#include "canonical_json.h"
#include "record_v3_typed.h"

#include <neograph/program/child_relation.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/run_record.h>
#include <neograph/program/transition_store.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace neograph::program::detail::record_v3 {

class VouchedText;

[[nodiscard]] inline VouchedText vouch_publication(const ProgramTransitionPublication& publication);
[[nodiscard]] inline VouchedText vouch_run_record(const ProgramRunRecord& record);
[[nodiscard]] inline VouchedText vouch_journal_record(const ProgramJournalRecord& record);
[[nodiscard]] inline VouchedText vouch_run_generation(const ProgramRunGeneration& generation);
[[nodiscard]] inline VouchedText vouch_run_lineage(const ProgramRunLineage& lineage);
[[nodiscard]] inline VouchedText vouch_execution_lease(const ProgramExecutionLease& lease);
[[nodiscard]] inline VouchedText vouch_safe_point_capsule(const GraphMigrationCapsule& capsule);
[[nodiscard]] inline VouchedText vouch_child_relation(const ProgramChildRelation& relation);
[[nodiscard]] inline VouchedText vouch_child_relation_head(const ProgramChildRelationHead& head);

/// Canonical JSON text produced or verified by a typed Program record. Callers obtain one only through the typed
/// mint functions below; when minted from a publication root it also records the bound journal record identifier.
class VouchedText {
public:
    VouchedText(const VouchedText&)            = default;
    VouchedText& operator=(const VouchedText&) = default;

    VouchedText(VouchedText&& other) noexcept
        : text_(std::move(other.text_)),
          publication_journal_record_id_(std::exchange(other.publication_journal_record_id_, std::nullopt)),
          canonical_slices_(std::exchange(other.canonical_slices_, false)),
          parsed_(std::move(other.parsed_)) {}

    VouchedText& operator=(VouchedText&& other) noexcept {
        if (this != &other) {
            text_                          = std::move(other.text_);
            publication_journal_record_id_ = std::exchange(other.publication_journal_record_id_, std::nullopt);
            canonical_slices_              = std::exchange(other.canonical_slices_, false);
            parsed_                        = std::move(other.parsed_);
        }
        return *this;
    }

    [[nodiscard]] std::string_view text() const noexcept { return text_; }

    /// True when `text()` was produced directly by canonical typed serializers
    /// so every embedded record object slice is already in canonical JSON form.
    [[nodiscard]] bool has_canonical_slices() const noexcept { return canonical_slices_; }

    [[nodiscard]] const neograph::json* parsed() const noexcept { return parsed_.get(); }

    void preparse_best_effort(std::shared_ptr<std::atomic<std::size_t>> counter = nullptr) noexcept {
        if (parsed_ != nullptr || text_.empty()) {
            if (counter) counter->fetch_sub(1, std::memory_order_relaxed);
            return;
        }
        try {
            auto slot = std::make_shared<ParsedSlot>(
                ParsedSlot{neograph::detail::parse_vouched_json(text_), std::move(counter)});
            parsed_ = std::shared_ptr<const neograph::json>(slot, &slot->value);
        } catch (...) {
            if (counter) counter->fetch_sub(1, std::memory_order_relaxed);
            parsed_.reset();
        }
    }

    void clear_parsed() noexcept { parsed_.reset(); }

    [[nodiscard]] std::optional<std::string_view> publication_journal_record_id() const noexcept {
        if (!publication_journal_record_id_) return std::nullopt;
        return std::string_view(*publication_journal_record_id_);
    }

private:
    friend VouchedText vouch_publication(const ProgramTransitionPublication& publication);
    friend VouchedText vouch_run_record(const ProgramRunRecord& record);
    friend VouchedText vouch_journal_record(const ProgramJournalRecord& record);
    friend VouchedText vouch_run_generation(const ProgramRunGeneration& generation);
    friend VouchedText vouch_run_lineage(const ProgramRunLineage& lineage);
    friend VouchedText vouch_execution_lease(const ProgramExecutionLease& lease);
    friend VouchedText vouch_safe_point_capsule(const GraphMigrationCapsule& capsule);
    friend VouchedText vouch_child_relation(const ProgramChildRelation& relation);
    friend VouchedText vouch_child_relation_head(const ProgramChildRelationHead& head);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    friend struct VouchedTextTestAccess;
#endif

    explicit VouchedText(std::string text,
                         std::optional<std::string> publication_journal_record_id = std::nullopt,
                         bool canonical_slices = false) noexcept
        : text_(std::move(text)),
          publication_journal_record_id_(std::move(publication_journal_record_id)),
          canonical_slices_(canonical_slices) {}

    struct ParsedSlot {
        neograph::json                            value;
        std::shared_ptr<std::atomic<std::size_t>> counter;
        ~ParsedSlot() {
            if (counter) counter->fetch_sub(1, std::memory_order_relaxed);
        }
    };

    std::string                          text_;
    std::optional<std::string>           publication_journal_record_id_;
    bool                                 canonical_slices_ = false;
    std::shared_ptr<const neograph::json> parsed_;
};

inline VouchedText vouch_publication(const ProgramTransitionPublication& publication) {
    std::string canonical = publication.serialize_canonical();
    return VouchedText(std::move(canonical), publication.journal_record.id, true);
}

inline VouchedText vouch_run_record(const ProgramRunRecord& record) {
    return VouchedText(std::string(detail::RunRecordAccess::canonical_bytes(record)), std::nullopt, true);
}

inline VouchedText vouch_journal_record(const ProgramJournalRecord& record) {
    return VouchedText(record.serialize_canonical(), std::nullopt, true);
}

inline VouchedText vouch_run_generation(const ProgramRunGeneration& generation) {
    return VouchedText(std::string(detail::RunGenerationAccess::canonical_bytes(generation)), std::nullopt, true);
}

inline VouchedText vouch_run_lineage(const ProgramRunLineage& lineage) {
    return VouchedText(std::string(detail::RunLineageAccess::canonical_bytes(lineage)), std::nullopt, true);
}

inline VouchedText vouch_execution_lease(const ProgramExecutionLease& lease) {
    return VouchedText(lease.serialize_canonical(), std::nullopt, true);
}

inline VouchedText vouch_safe_point_capsule(const GraphMigrationCapsule& capsule) {
    return VouchedText(std::string(detail::GraphMigrationAccess::canonical_bytes(capsule)), std::nullopt, true);
}

inline VouchedText vouch_child_relation(const ProgramChildRelation& relation) {
    return VouchedText(std::string(detail::ChildRelationAccess::canonical_bytes(relation)), std::nullopt, true);
}

inline VouchedText vouch_child_relation_head(const ProgramChildRelationHead& head) {
    return VouchedText(std::string(detail::ChildRelationHeadAccess::canonical_bytes(head)), std::nullopt, true);
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
struct VouchedTextTestAccess {
    [[nodiscard]] static VouchedText mint(
        std::string                text,
        std::optional<std::string> publication_journal_record_id = std::nullopt) noexcept {
        return VouchedText(std::move(text), std::move(publication_journal_record_id), false);
    }

    [[nodiscard]] static VouchedText mint_canonical(
        std::string                text,
        std::optional<std::string> publication_journal_record_id = std::nullopt) noexcept {
        return VouchedText(std::move(text), std::move(publication_journal_record_id), true);
    }
};
#endif

}  // namespace neograph::program::detail::record_v3

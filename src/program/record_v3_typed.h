#pragma once

#include "../core/canonical_json.h"
#include "record_v3_tuple.h"

#include <neograph/api.h>
#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/event.h>
#include <neograph/program/invocation.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/migration.h>
#include <neograph/program/module.h>
#include <neograph/program/pending.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>
#include <neograph/program/transition_store.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace neograph::program::detail {

inline constexpr std::string_view kModuleLinkReceiptFormat = "neograph-program-module-link";
inline constexpr std::string_view kChildRelationHeadFormat = "neograph-program-child-relation-head";
inline constexpr std::string_view kRunLineageFormat        = "neograph-program-run-lineage";
inline constexpr std::string_view kRunGenerationFormat     = "neograph-program-run-generation";
inline constexpr std::string_view kEventFormat             = "neograph-program-event";
inline constexpr std::string_view kRunInvocationFormat     = "neograph-program-run-invocation";
inline constexpr std::string_view kResultFormat            = "neograph-program-result";
inline constexpr std::string_view kCommandJournalEntryFormat =
    "neograph-program-javascript-command-journal-entry";
inline constexpr std::string_view kJournalRecordFormat = "neograph-program-journal-record";
inline constexpr std::string_view kChildRelationFormat = "neograph-program-child-relation";
inline constexpr std::string_view kRunRecordFormat     = "neograph-program-run-record";
inline constexpr std::string_view kTransitionPublicationFormat =
    "neograph-program-transition-publication";

class ProgramSourceAccess {
public:
    static ProgramSource parse_json(const json& value);
};

class AdmissionAccess {
public:
    static AdmissionProfile parse_admission_json(const json& value);
    static PolicySnapshot   parse_policy_json(const json& value);
};

class ProgramVersionAccess {
public:
    static ProgramVersion                        parse_json(const json& value);
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramVersion& value) noexcept;
};

class ReplacementReceiptAccess {
public:
    static ProgramReplacementReceipt parse_json(const json& value);
};

class GraphMigrationAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const GraphMigrationCapsule& value) noexcept;
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramGraphMigrationReceipt& value) noexcept;
    static GraphMigrationCapsule         parse_capsule_json(const json& value);
    static GraphSemanticMigrationAdapter parse_semantic_adapter_json(const json& value);
    static ProgramGraphMigrationReceipt  parse_receipt_json(const json& value);
};

class RuntimeStateTransferReceiptAccess {
public:
    static ProgramRuntimeStateTransferReceipt parse_json(const json& value);
};

class ProgramActivationAccess {
public:
    static ProgramActivation parse_json(const json& value);
    static json              to_json(const ProgramActivation& activation);
};

class ModuleLinkReceiptAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ModuleLinkReceipt& receipt) noexcept;
    static ModuleLinkReceipt seal_parsed(
        std::uint32_t         storage_schema_version,
        std::string_view      stored_id,
        ModuleLinkReceiptData data,
        std::string_view      minimum_execution_guarantee);
};

class ChildRelationHeadAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramChildRelationHead& head) noexcept;
    static ProgramChildRelationHead seal_parsed(
        std::uint32_t                   storage_schema_version,
        ProgramChildRelationHeadData    data,
        std::optional<std::string_view> stored_id,
        std::string                     canonical_bytes);
};

class RunLineageAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramRunLineage& value) noexcept;
    static ProgramRunLineage parse_json(const json& value);
    static ProgramRunLineage seal_parsed(
        std::uint32_t                   storage_schema_version,
        ProgramRunLineageData           data,
        std::optional<std::string_view> stored_id,
        std::string                     canonical_bytes);
};

class RunGenerationAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramRunGeneration& value) noexcept;
    static ProgramRunGeneration parse_json(const json& value);
    static ProgramRunGeneration seal_parsed(
        std::uint32_t                   storage_schema_version,
        ProgramRunGenerationData        data,
        std::optional<std::string_view> stored_id,
        std::string                     canonical_bytes);
};

class ProgramEventAccess {
public:
    static ProgramEvent seal_parsed(
        std::uint32_t    storage_schema_version,
        ProgramEvent     partial,
        std::string_view raw_kind,
        const json&      raw_payload);
};

struct CachedRunInvocation {
    mutable std::once_flag                         canonical_once;
    mutable std::string                            canonical_bytes;
    mutable neograph::detail::CanonicalTextMeasure measure{};
    mutable std::size_t                            input_charge = 0;

    mutable std::once_flag digest_once;
    mutable std::string    content_digest;
};

class RunInvocationAccess {
public:
    static RunInvocation parse_json(const json& value);
    static RunInvocation seal_parsed(
        std::uint32_t                   storage_schema_version,
        RunInvocation                   invocation,
        const std::optional<json>&      raw_activation,
        std::optional<std::string_view> stored_id);
    static NEOGRAPH_PROGRAM_API std::string content_digest(const RunInvocation& invocation);
    static void validate_fields(const RunInvocation& invocation);
    static std::shared_ptr<const CachedRunInvocation> build_cached(
        const RunInvocation& invocation, bool need_canonical, bool need_digest);
    static void ensure_canonical(const RunInvocation&       invocation,
                                 const CachedRunInvocation& cached);
    static void ensure_content_digest(const RunInvocation&       invocation,
                                      const CachedRunInvocation& cached);
};

class ProgramPendingAccess {
public:
    static ProgramPendingInput  parse_input_json(const json& value);
    static json                 input_to_json(const ProgramPendingInput& input);
    static ProgramPendingEffect parse_effect_json(const json& value);
    static json                 effect_to_json(const ProgramPendingEffect& effect);
};

struct ParsedProviderBudgetAuthority {
    std::uint64_t            charged = 0;
    std::uint64_t            reserved = 0;
    std::vector<std::string> provider_effects;
    json                     reports;
    bool                     has_report = false;
};

struct ParsedResultFields {
    std::uint32_t                                storage_schema_version = 0;
    std::optional<std::string>                   stored_id;
    std::string                                  raw_status;
    ProgramResultData                            data;
    std::optional<json>                          raw_interrupt;
    std::optional<ParsedProviderBudgetAuthority> raw_authority;
    std::optional<json>                          raw_monetary_records;
};

class ProgramResultAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramResult& result);
    static ProgramResult parse_json(const json& value);
    static ProgramResult seal_parsed(
        ParsedResultFields         raw,
        std::optional<std::string> verified_canonical = std::nullopt);
    static NEOGRAPH_PROGRAM_API bool               is_persistable(const ProgramResult& result) noexcept;
    static NEOGRAPH_PROGRAM_API const std::string& content_digest(const ProgramResult& result);
    static NEOGRAPH_PROGRAM_API ProgramResult      create_for_runtime(
             ProgramResultData                         data,
             std::string_view                          owner_scope,
             const std::shared_ptr<sp::NativeArchive>& archive);
};

class CommandJournalEntryAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramJavaScriptCommandJournalEntry& entry) noexcept;
    static ProgramJavaScriptCommandJournalEntry seal_parsed(
        std::uint32_t                            storage_schema_version,
        ProgramJavaScriptCommandJournalEntryData data,
        bool                                     check_stored_id,
        std::optional<std::string_view>          stored_id,
        std::string                              canonical_bytes);
    static ProgramJavaScriptCommandJournalEntry seal_parsed_owned(
        std::uint32_t                            storage_schema_version,
        ProgramJavaScriptCommandJournalEntryData data,
        bool                                     check_stored_id,
        std::optional<std::string_view>          stored_id,
        std::string                              canonical_bytes,
        bool                                     already_owned);
    /// The bytes the value of `entry` keeps: its own object, the JSON documents it holds (its result, settled members
    /// and await starts) by record_v3::document_bytes, its command's (JavaScriptCommandAccess::held_bytes), the heap of
    /// its id strings, and the length of its canonical text. The control blocks of its shared objects are not counted.
    static std::size_t held_bytes(const ProgramJavaScriptCommandJournalEntry& entry) noexcept;
};

class JavaScriptCommandAccess {
public:
    /// The bytes a command keeps: its own object, the JSON document of its arguments by record_v3::document_bytes,
    /// its memoized canonical texts, its source site heap, and any nested typed child commands.
    static std::size_t held_bytes(const JavaScriptCommand& command) noexcept;
    static const json&                         arguments_ref(const JavaScriptCommand& command) noexcept;
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const JavaScriptCommand& command) noexcept;
    static NEOGRAPH_PROGRAM_API std::string_view arguments_canonical_bytes(const JavaScriptCommand& command) noexcept;
    static const JavaScriptCommand*            await_child(const JavaScriptCommand& command) noexcept;
    static const std::vector<JavaScriptCommand>& join_members(const JavaScriptCommand& command) noexcept;
    static std::size_t                         tree_size(const JavaScriptCommand& command) noexcept;
    static std::size_t                         structured_depth(const JavaScriptCommand& command) noexcept;
    static std::size_t                         arguments_depth(const JavaScriptCommand& command) noexcept;
};

class ProgramJournalRecordAccess {
public:
    static ProgramJournalRecord seal_parsed(std::uint32_t                   storage_schema_version,
                                            ProgramJournalRecord            record,
                                            std::optional<std::string_view> stored_id);
};

class ChildRelationAccess {
public:
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramChildRelation& relation);
    static ProgramChildRelation seal_parsed(std::uint32_t                   storage_schema_version,
                                            ProgramChildRelationData        data,
                                            std::optional<std::string_view> stored_id,
                                            std::string                     canonical_bytes);
};

class ForkCompatibilityAccess {
public:
    static ForkCompatibilityReceipt parse_json(const json& value);
};

class RunRecordAccess {
public:
    /// ProgramRunRecord::create, with `measured`: the record's text is written with its measure (the charge and depth of
    /// the text, and the charge of the run's input in it), in the writer's own walk.
    static ProgramRunRecord create_with(ProgramRunRecordData data, IdentityRule rule, bool measured);
    /// Follow-up ProgramRunRecord creation sharing the immutable CachedRunInvocation from `previous` when the run
    /// identity and invocation match.
    static NEOGRAPH_PROGRAM_API ProgramRunRecord create_derived(const ProgramRunRecord& previous,
                                                                ProgramRunRecordData    data,
                                                                IdentityRule            rule = IdentityRule::Text);
    static ProgramRunRecord create_impl(ProgramRunRecordData    data,
                                        IdentityRule            rule,
                                        bool                    measured,
                                        const ProgramRunRecord* previous_opt);
    /// A run's first record: written measured, so that the room of the run's barest end reads its measure without a
    /// copy of the text or a walk of its own.
    static ProgramRunRecord create_measured(ProgramRunRecordData data) {
        return create_with(std::move(data), IdentityRule::Text, true);
    }
    /// The charge and depth of `record`'s canonical text, and the charge of its run's input in it.
    struct TextMeasure {
        std::size_t charge       = 0;
        std::size_t depth        = 0;
        std::size_t input_charge = 0;
    };
    static TextMeasure text_measure(const ProgramRunRecord& record);
#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// Testing only: how often text_measure walked a record's text and input because the record did not keep the
    /// measure from its write, in this process.
    static std::uint64_t text_measure_walks_for_testing() noexcept;

    /// Testing only: whether two records share the same immutable CachedRunInvocation instance.
    static bool shares_cached_invocation_for_testing(const ProgramRunRecord& a,
                                                       const ProgramRunRecord& b) noexcept;
#endif
    static ProgramRunRecord parse_json(const json& value);
    static ProgramRunRecord seal_parsed(std::uint32_t                   storage_schema_version,
                                        ProgramRunRecordData            data,
                                        std::vector<ProgramChildRecord> legacy_children,
                                        std::optional<std::string_view> stored_id,
                                        std::string                     canonical_bytes);
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramRunRecord& record);
};

class ProgramEffectOutboxEntryAccess {
public:
    static ProgramEffectOutboxEntry                  parse_json(const json& value);
    static NEOGRAPH_PROGRAM_API std::string_view     canonical_bytes(const ProgramEffectOutboxEntry& entry);
};

class MigrationPlanAccess {
public:
    static MigrationPlan parse_json(const json& value);
};

class SynthesisAccess {
public:
    static ProgramSynthesisProposal              parse_proposal_json(const json& value);
    static ProgramChildSynthesisGrant            parse_grant_json(const json& value);
    static ProgramSynthesisReservation           parse_reservation_json(const json& value);
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramSynthesisProposal& value) noexcept;
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramChildSynthesisGrant& value) noexcept;
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramSynthesisReservation& value) noexcept;
};

class ProgramChildSynthesisRecordAccess {
public:
    static ProgramChildSynthesisRecord           parse_json(const json& value);
    static NEOGRAPH_PROGRAM_API std::string_view canonical_bytes(const ProgramChildSynthesisRecord& value) noexcept;
};

class TransitionPublicationAccess {
public:
    /// The charge and depth of `publication`'s canonical text, checked and written as serialize_canonical checks and
    /// writes it (a text over a limit refused as there), taken by the walk that checks the text: no second walk.
    struct TextMeasure {
        std::size_t charge = 0;
        std::size_t depth  = 0;
    };
    static TextMeasure measure(const ProgramTransitionPublication& publication);
    static ProgramTransitionPublication parse_json(const json& value);
    static ProgramTransitionPublication seal_parsed(ProgramTransitionPublication publication);
};

namespace record_v3 {

struct NotYetTyped {
    std::uint32_t    format_code            = 0;
    std::string_view format;
    std::uint32_t    storage_schema_version = 0;

    bool operator==(const NotYetTyped&) const = default;
};

using TypedRecord = std::variant<NotYetTyped,
                                 ModuleLinkReceipt,
                                 ProgramChildRelationHead,
                                 ProgramRunLineage,
                                 ProgramRunGeneration,
                                 ProgramEvent,
                                 RunInvocation,
                                 ProgramResult,
                                 ProgramJavaScriptCommandJournalEntry,
                                 ProgramJournalRecord,
                                 ProgramChildRelation,
                                 ProgramRunRecord,
                                 ProgramTransitionPublication>;

NEOGRAPH_PROGRAM_API bool is_typed_format_code(std::uint32_t format_code) noexcept;

NEOGRAPH_PROGRAM_API TypedRecord decode_typed(TransactionDecoder& decoder,
                                              std::size_t         segment,
                                              std::size_t         index);

NEOGRAPH_PROGRAM_API ModuleLinkReceipt decode_typed_module_link(TransactionDecoder& decoder,
                                                                std::size_t         segment,
                                                                std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramChildRelationHead decode_typed_child_relation_head(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramRunLineage decode_typed_run_lineage(TransactionDecoder& decoder,
                                                                std::size_t         segment,
                                                                std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramRunGeneration decode_typed_run_generation(TransactionDecoder& decoder,
                                                                      std::size_t         segment,
                                                                      std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramEvent decode_typed_event(TransactionDecoder& decoder,
                                                     std::size_t         segment,
                                                     std::size_t         index);

NEOGRAPH_PROGRAM_API RunInvocation decode_typed_run_invocation(TransactionDecoder& decoder,
                                                               std::size_t         segment,
                                                               std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramResult decode_typed_result(TransactionDecoder& decoder,
                                                       std::size_t         segment,
                                                       std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramJavaScriptCommandJournalEntry decode_typed_command_journal_entry(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramJournalRecord decode_typed_journal_record(TransactionDecoder& decoder,
                                                                      std::size_t segment,
                                                                      std::size_t index);

NEOGRAPH_PROGRAM_API ProgramChildRelation decode_typed_child_relation(TransactionDecoder& decoder,
                                                                      std::size_t segment,
                                                                      std::size_t index);

NEOGRAPH_PROGRAM_API ProgramRunRecord decode_typed_run_record(TransactionDecoder& decoder,
                                                              std::size_t         segment,
                                                              std::size_t         index);

NEOGRAPH_PROGRAM_API ProgramTransitionPublication decode_typed_transition_publication(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index);

/// The typed command journal entries one owner (a store's codec) has decoded, by their content: a later decode of the
/// same content shares the value an earlier one built instead of building it again. The value is immutable (the entry
/// type has no mutator; a copy shares it).
///
/// The key is a SHA-256 digest the decode computes over everything its typed members are read from: the entry's
/// format code, storage schema version, own id and stored tuple, and the canonical text the decode rebuilt and
/// verified, together with the decoder's nesting bound, which is not part of the bytes. Only a value the decode built
/// is held, never a refusal. The decode consults it only after the rebuild and the verification of the entry's own id,
/// so every check of the bytes runs for every decode; a hit skips the building of the typed members only.
///
/// At most `budget_bytes` bytes are held, the entry used least recently leaving first, and 0 holds nothing (the decode
/// then computes no key). An entry is charged with the size of its node in the memo and what its value keeps
/// (CommandJournalEntryAccess::held_bytes: every JSON document the value holds at the bytes it took from its allocator,
/// and the canonical text). A value is charged at least its node and its text, which the decode knows before it
/// computes the key: an entry whose node and text alone exceed the budget is decoded as without the memo, with no key.
///
/// LOCKING. The memo has a lock of its own, held for one lookup or one insertion and never while anything else is
/// called, so that reads running together under a store's gate share it. The entries the budget removes are released
/// after the lock is let go.
class NEOGRAPH_PROGRAM_API CommandEntryMemo {
public:
    explicit CommandEntryMemo(std::size_t budget_bytes);
    ~CommandEntryMemo();
    CommandEntryMemo(const CommandEntryMemo&)            = delete;
    CommandEntryMemo& operator=(const CommandEntryMemo&) = delete;

    [[nodiscard]] std::size_t budget_bytes() const noexcept;

#if defined(NEOGRAPH_PROGRAM_TESTING)
    /// `hits` counts the decodes the memo answered, `built` the decodes that built a value with the memo in use;
    /// `entries` and `bytes` are what it holds now; `evicted` counts the entries removed for the budget; `digests`
    /// counts the keys the decodes computed for it.
    struct Stats {
        std::uint64_t hits    = 0;
        std::uint64_t built   = 0;
        std::uint64_t evicted = 0;
        std::size_t   entries = 0;
        std::size_t   bytes   = 0;
        std::uint64_t digests = 0;
    };
    [[nodiscard]] Stats stats_for_testing() const;
#endif

private:
    friend struct CommandEntryMemoAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// As above, sharing the value of a content `memo` holds and keeping the value it builds there; a null memo is none.
NEOGRAPH_PROGRAM_API ProgramJavaScriptCommandJournalEntry decode_typed_command_journal_entry(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index,
    CommandEntryMemo*   memo);

/// As above, with each command journal entry of the publication decoded through `memo`. The rest of the publication is
/// built every time: its value depends on the entries its references reach, which its own bytes do not hold.
NEOGRAPH_PROGRAM_API ProgramTransitionPublication decode_typed_transition_publication(
    TransactionDecoder& decoder,
    std::size_t         segment,
    std::size_t         index,
    CommandEntryMemo*   memo);

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// How many times the typed members of the command journal entry with id `entry_id` (its sha256 text) were built since
/// the last reset, in this process.
NEOGRAPH_PROGRAM_API std::uint64_t typed_command_entry_builds_for_testing(std::string_view entry_id);
NEOGRAPH_PROGRAM_API void          reset_typed_command_entry_builds_for_testing();
/// How many entries of any memo the calling thread released while it held that memo's lock.
NEOGRAPH_PROGRAM_API std::uint64_t memo_entries_released_under_lock_for_testing() noexcept;
#endif

}  // namespace record_v3
}  // namespace neograph::program::detail

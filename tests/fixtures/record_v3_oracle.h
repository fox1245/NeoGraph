#pragma once

#include "../../src/core/canonical_json.h"

#include <neograph/hook_outbox.h>
#include <neograph/runtime_context.h>

#include <neograph/program/child_relation.h>
#include <neograph/program/child_synthesis.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/event.h>
#include <neograph/program/fork.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/invocation.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/migration.h>
#include <neograph/program/module.h>
#include <neograph/program/pending.h>
#include <neograph/program/replacement.h>
#include <neograph/program/result.h>
#include <neograph/program/run_record.h>
#include <neograph/program/transition_store.h>

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace record_v3_oracle {

struct Outcome {
    std::string id;
    std::string canonical;
};

// The format whose records today's parser reads only against other records: a context assembly receipt is read
// against the epoch it binds and the artifacts that epoch selects.
inline constexpr std::string_view kContextAssemblyReceiptFormat = "neograph-context-assembly-receipt";

// The records, as their canonical texts, that today's parser reads a context assembly receipt against.
struct SiblingContext {
    std::string              epoch;
    std::vector<std::string> artifacts;
};

inline Outcome todays_parse(std::string_view format, std::string_view text) {
    using namespace neograph::program;
    const std::string s(text);
    if (format == kContextAssemblyReceiptFormat) {
        // Not an invalid_argument: a receipt read without its context is a mistake of the caller, never a refusal of
        // the record.
        throw std::logic_error("today's parser reads a context assembly receipt only against its epoch and artifacts");
    }
    if (format == "neograph-program-event") {
        const auto parsed = ProgramEvent::parse(s);
        return Outcome{parsed.id, parsed.serialize_canonical()};
    }
    if (format == "neograph-program-journal-record") {
        const auto parsed = ProgramJournalRecord::parse(s);
        return Outcome{parsed.id, parsed.serialize_canonical()};
    }
    if (format == "neograph-program-run-record") {
        const auto parsed = ProgramRunRecord::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-run-invocation") {
        const auto parsed = RunInvocation::parse(s);
        return Outcome{parsed.canonical_identity(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-result") {
        const auto parsed = ProgramResult::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-run-generation") {
        const auto parsed = ProgramRunGeneration::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-run-lineage") {
        const auto parsed = ProgramRunLineage::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-child-relation") {
        const auto parsed = ProgramChildRelation::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-child-relation-head") {
        const auto parsed = ProgramChildRelationHead::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-module-link") {
        const auto parsed = ModuleLinkReceipt::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-javascript-command-journal-entry") {
        const auto parsed = ProgramJavaScriptCommandJournalEntry::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-transition-publication") {
        const auto parsed = ProgramTransitionPublication::parse(s);
        const auto v      = neograph::detail::parse_json_strict(s);
        if (v.at("storage_schema_version").get<std::uint32_t>() < 5) {
            return Outcome{"", neograph::detail::canonical_json_bytes(v)};
        }
        return Outcome{"", parsed.serialize_canonical()};
    }
    if (format == "neograph-program-effect-outbox-entry") {
        const auto parsed = ProgramEffectOutboxEntry::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-execution-lease") {
        const auto parsed = ProgramExecutionLease::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-replacement-receipt") {
        const auto parsed = ProgramReplacementReceipt::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-runtime-state-transfer-receipt") {
        const auto parsed = ProgramRuntimeStateTransferReceipt::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-graph-migration-receipt") {
        const auto parsed = ProgramGraphMigrationReceipt::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-graph-migration-capsule") {
        const auto parsed = GraphMigrationCapsule::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-fork-compatibility") {
        const auto parsed = ForkCompatibilityReceipt::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-child-synthesis-record") {
        const auto parsed = ProgramChildSynthesisRecord::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-program-pending-input") {
        const auto parsed = ProgramPendingInput::parse(s);
        return Outcome{"", parsed.serialize_canonical()};
    }
    if (format == "neograph-program-pending-effect") {
        const auto parsed = ProgramPendingEffect::parse(s);
        return Outcome{"", parsed.serialize_canonical()};
    }
    if (format == "neograph-program-migration-plan") {
        const auto parsed = MigrationPlan::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-hook-outbox-entry") {
        const auto parsed = neograph::HookOutboxEntry::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-context-artifact") {
        const auto parsed = neograph::ContextArtifact::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    if (format == "neograph-context-epoch") {
        const auto parsed = neograph::ContextEpoch::parse(s);
        return Outcome{parsed.id(), parsed.serialize_canonical()};
    }
    throw std::invalid_argument("unknown format for oracle: " + std::string(format));
}

// Today's parser over a record and the records it is read against. A context assembly receipt is parsed against the
// epoch and the artifacts of `context`, which it must be given; a record of any other format is read alone.
inline Outcome todays_parse(std::string_view format, std::string_view text,
                            const std::optional<SiblingContext>& context) {
    if (format != kContextAssemblyReceiptFormat) {
        return todays_parse(format, text);
    }
    if (!context.has_value()) {
        throw std::logic_error("a context assembly receipt is read against its epoch and artifacts, and none is given");
    }
    const auto                             epoch = neograph::ContextEpoch::parse(context->epoch);
    std::vector<neograph::ContextArtifact> artifacts;
    artifacts.reserve(context->artifacts.size());
    for (const std::string& artifact : context->artifacts) {
        artifacts.push_back(neograph::ContextArtifact::parse(artifact));
    }
    const auto parsed = neograph::ContextAssemblyReceipt::parse(text, epoch, artifacts);
    return Outcome{parsed.id(), parsed.serialize_canonical()};
}

inline std::pair<std::uint32_t, std::uint32_t> accepted_version_range(std::string_view format) {
    using namespace neograph::program;
    if (format == "neograph-program-event") {
        return {ProgramEvent::STORAGE_SCHEMA_VERSION, ProgramEvent::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-journal-record") {
        return {ProgramJournalRecord::MIN_STORAGE_SCHEMA_VERSION, ProgramJournalRecord::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-run-record") {
        return {ProgramRunRecord::MIN_STORAGE_SCHEMA_VERSION, ProgramRunRecord::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-run-invocation") {
        return {RunInvocation::STORAGE_SCHEMA_VERSION, RunInvocation::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-result") {
        return {ProgramResult::STORAGE_SCHEMA_VERSION, ProgramResult::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-run-generation") {
        return {ProgramRunGeneration::MIN_STORAGE_SCHEMA_VERSION, ProgramRunGeneration::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-run-lineage") {
        return {ProgramRunLineage::STORAGE_SCHEMA_VERSION, ProgramRunLineage::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-child-relation") {
        return {ProgramChildRelation::MIN_STORAGE_SCHEMA_VERSION, ProgramChildRelation::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-child-relation-head") {
        return {ProgramChildRelationHead::STORAGE_SCHEMA_VERSION, ProgramChildRelationHead::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-module-link") {
        return {ModuleLinkReceipt::STORAGE_SCHEMA_VERSION, ModuleLinkReceipt::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-javascript-command-journal-entry") {
        return {ProgramJavaScriptCommandJournalEntry::MIN_STORAGE_SCHEMA_VERSION,
                ProgramJavaScriptCommandJournalEntry::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-transition-publication") {
        return {ProgramTransitionPublication::MIN_STORAGE_SCHEMA_VERSION,
                ProgramTransitionPublication::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-effect-outbox-entry") {
        return {ProgramEffectOutboxEntry::MIN_STORAGE_SCHEMA_VERSION,
                ProgramEffectOutboxEntry::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-execution-lease") {
        return {ProgramExecutionLease::MIN_STORAGE_SCHEMA_VERSION,
                ProgramExecutionLease::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-replacement-receipt") {
        return {ProgramReplacementReceipt::MIN_STORAGE_SCHEMA_VERSION,
                ProgramReplacementReceipt::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-runtime-state-transfer-receipt") {
        return {ProgramRuntimeStateTransferReceipt::MIN_STORAGE_SCHEMA_VERSION,
                ProgramRuntimeStateTransferReceipt::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-graph-migration-receipt") {
        return {ProgramGraphMigrationReceipt::MIN_STORAGE_SCHEMA_VERSION,
                ProgramGraphMigrationReceipt::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-graph-migration-capsule") {
        return {GraphMigrationCapsule::MIN_STORAGE_SCHEMA_VERSION,
                GraphMigrationCapsule::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-fork-compatibility") {
        return {ForkCompatibilityReceipt::MIN_STORAGE_SCHEMA_VERSION,
                ForkCompatibilityReceipt::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-child-synthesis-record") {
        return {ProgramChildSynthesisRecord::MIN_STORAGE_SCHEMA_VERSION,
                ProgramChildSynthesisRecord::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-pending-input") {
        return {ProgramPendingInput::MIN_STORAGE_SCHEMA_VERSION,
                ProgramPendingInput::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-pending-effect") {
        return {ProgramPendingEffect::MIN_STORAGE_SCHEMA_VERSION,
                ProgramPendingEffect::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-program-migration-plan") {
        return {MigrationPlan::PREVIOUS_STORAGE_SCHEMA_VERSION,
                MigrationPlan::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-hook-outbox-entry") {
        return {neograph::HookOutboxEntry::SCHEMA_VERSION, neograph::HookOutboxEntry::SCHEMA_VERSION};
    }
    if (format == "neograph-context-artifact") {
        return {neograph::ContextArtifact::LEGACY_STORAGE_SCHEMA_VERSION,
                neograph::ContextArtifact::STORAGE_SCHEMA_VERSION};
    }
    if (format == "neograph-context-epoch") {
        return {neograph::ContextEpoch::LEGACY_STORAGE_SCHEMA_VERSION, neograph::ContextEpoch::STORAGE_SCHEMA_VERSION};
    }
    if (format == kContextAssemblyReceiptFormat) {
        return {neograph::ContextAssemblyReceipt::LEGACY_STORAGE_SCHEMA_VERSION,
                neograph::ContextAssemblyReceipt::STORAGE_SCHEMA_VERSION};
    }
    throw std::invalid_argument("unknown format for version range: " + std::string(format));
}

}  // namespace record_v3_oracle

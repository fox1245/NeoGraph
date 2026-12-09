#pragma once

// Format v3 read router for JavaScript host transition stores under WASM contractVersion === 3.
// Keeps v2 bridge calls and all write paths unchanged; decodes raw binary Uint8Array v3 frames
// through V3Reader and routes V2 / V3 / V3Seeded streams per-stream.

#include <neograph/program/transition_store.h>

#include <asio/awaitable.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace neograph::wasm {

namespace detail {
class JsV3State;
}  // namespace detail

using JsBinaryCallFn = std::function<asio::awaitable<std::vector<std::uint8_t>>(
    std::string_view method, std::span<const std::uint8_t> request, bool has_arg)>;

struct JsV2Fallback {
    std::function<asio::awaitable<std::optional<program::ProgramRunRecord>>(std::string_view, std::string_view)> load;
    std::function<asio::awaitable<std::optional<program::ProgramJournalRecord>>(std::string_view, std::string_view)> latest;
    std::function<asio::awaitable<std::optional<program::ProgramRunPublicationHead>>(
        std::string_view, std::string_view)>
        load_run_publication_head;
    std::function<asio::awaitable<std::vector<program::ProgramEvent>>(std::string_view, std::string_view, std::uint64_t)>
        load_events;
    std::function<asio::awaitable<std::vector<program::ProgramEffectOutboxEntry>>(
        std::string_view, std::string_view, std::uint64_t)>
        load_effects;
    std::function<asio::awaitable<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(
        std::string_view, std::string_view, std::uint64_t)>
        load_javascript_commands;
    std::function<asio::awaitable<std::optional<program::ProgramCommandPublicationHead>>(
        std::string_view, std::string_view)>
        load_command_publication_head;
    std::function<asio::awaitable<std::vector<program::ProgramContextPublication>>(
        std::string_view, std::string_view, std::uint64_t)>
        load_context_publications;
    std::function<asio::awaitable<std::vector<HookOutboxEntry>>(std::string_view, std::string_view)>
        load_hook_outbox_entries;
    std::function<asio::awaitable<void>(std::string_view, std::string_view)> verify_stored_history;
    std::function<asio::awaitable<std::vector<program::ProgramChildSynthesisRecord>>(
        std::string_view, std::string_view)>
        load_child_syntheses;
    std::function<asio::awaitable<std::optional<program::MigrationPlan>>(std::string_view, std::string_view)>
        load_migration_plan;
    std::function<asio::awaitable<std::optional<program::ProgramRunLineage>>(std::string_view, std::string_view)>
        load_lineage;
    std::function<asio::awaitable<std::optional<program::ProgramRunLineage>>(std::string_view, std::string_view)>
        load_run_lineage;
    std::function<asio::awaitable<std::optional<program::ProgramRunLineage>>(
        std::string_view, std::string_view, std::string_view)>
        load_lineage_head;
    std::function<asio::awaitable<std::optional<program::ProgramRunGeneration>>(
        std::string_view, std::string_view, std::uint64_t)>
        load_generation;
    std::function<asio::awaitable<std::optional<program::ProgramTransitionPublication>>(
        std::string_view, std::string_view, std::uint64_t)>
        load_generation_initial_publication;
    std::function<asio::awaitable<std::optional<program::GraphMigrationCapsule>>(
        std::string_view, std::string_view, std::string_view)>
        load_graph_migration_capsule;
    std::function<asio::awaitable<std::optional<program::ProgramExecutionLease>>(std::string_view, std::string_view)>
        load_execution_lease;
    std::function<asio::awaitable<std::optional<program::ProgramChildRelationHead>>(
        std::string_view, std::string_view)>
        load_child_relation_head;
    std::function<asio::awaitable<std::optional<program::ProgramChildRelation>>(
        std::string_view, std::string_view, std::string_view)>
        load_child_relation;
    std::function<asio::awaitable<std::vector<program::ProgramChildRelation>>(
        std::string_view, std::string_view, bool)>
        load_child_relations;
};

class JsV3Reads final {
public:
    explicit JsV3Reads(std::shared_ptr<detail::JsV3State> state);
    JsV3Reads(JsBinaryCallFn binary_call, JsV2Fallback v2, bool has_v2_data);
    ~JsV3Reads();
    JsV3Reads(const JsV3Reads&)            = delete;
    JsV3Reads& operator=(const JsV3Reads&) = delete;

    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunRecord>> load(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramJournalRecord>> latest(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunPublicationHead>> load_run_publication_head(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramEvent>> load_events(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramEffectOutboxEntry>> load_effects(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramJavaScriptCommandJournalEntry>>
    load_javascript_commands(std::string_view owner_scope, std::string_view run_id,
                             std::uint64_t after_sequence) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramCommandPublicationHead>>
    load_command_publication_head(std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramContextPublication>> load_context_publications(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const;
    [[nodiscard]] asio::awaitable<std::vector<HookOutboxEntry>> load_hook_outbox_entries(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<void> verify_stored_history(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramChildSynthesisRecord>> load_child_syntheses(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::MigrationPlan>> load_migration_plan(
        std::string_view owner_scope, std::string_view run_id) const;

    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunLineage>> load_lineage(
        std::string_view owner_scope, std::string_view lineage_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunLineage>> load_run_lineage(
        std::string_view owner_scope, std::string_view run_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunLineage>> load_lineage_head(
        std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramRunGeneration>> load_generation(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramTransitionPublication>>
    load_generation_initial_publication(std::string_view owner_scope, std::string_view lineage_id,
                                        std::uint64_t generation) const;
    [[nodiscard]] asio::awaitable<std::optional<program::GraphMigrationCapsule>> load_graph_migration_capsule(
        std::string_view owner_scope, std::string_view source_run_id,
        std::string_view source_lineage_head_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramExecutionLease>> load_execution_lease(
        std::string_view owner_scope, std::string_view run_id) const;

    [[nodiscard]] asio::awaitable<std::optional<program::ProgramChildRelationHead>> load_child_relation_head(
        std::string_view owner_scope, std::string_view parent_run_id) const;
    [[nodiscard]] asio::awaitable<std::optional<program::ProgramChildRelation>> load_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id) const;
    [[nodiscard]] asio::awaitable<std::vector<program::ProgramChildRelation>> load_child_relations(
        std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace neograph::wasm

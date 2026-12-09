#include "fixtures/record_v3_cases.h"
#include "fixtures/record_v3_oracle.h"
#include "canonical_json.h"
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include "../src/core/canonical_json.h"

#include <neograph/hook_outbox.h>
#include <neograph/program/migration.h>
#include <neograph/program/registry.h>
#include <neograph/provider_outcome_codec.h>
#include <neograph/runtime_context.h>

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>
#include <vector>

namespace neograph::program::detail::record_v3 {
namespace {

constexpr RecordLimits kLimits{300};
constexpr std::uint64_t kMaxBodyBytes = 16ull * 1024ull * 1024ull;

StreamScope scope_of(StreamKind kind, std::uint64_t sequence = 1) {
    return StreamScope{kind, sequence, {}, {}};
}

struct EncodedTree {
    std::vector<StreamScope>               scopes;
    std::vector<std::vector<SegmentEntry>> entries;
    EntryRef                               root;
    std::vector<std::vector<std::size_t>>  peers;  // per segment, the encoder's peers
};

// The stream a record text belongs to under the format it names; the first stream when it names none, so that the
// encoder refuses the text for its own reason.
StreamKind stream_of_text(std::string_view text) {
    try {
        const neograph::json record = neograph::detail::parse_json_strict(text);
        const std::string    key(schema_data().format_member);
        if (record.is_object() && record.contains(key) && record[key].is_string()) {
            const FormatEntry* fmt = find_format(record[key].get<std::string_view>());
            if (fmt != nullptr) {
                return fmt->owning_stream;
            }
        }
    } catch (...) {
    }
    return StreamKind::Run;
}

// `text` and the records it embeds in one segment per stream, created as the records need them, the root's first.
EncodedTree encode_tree(std::string_view text) {
    TransactionEncoder encoder(kLimits);
    std::vector<StreamScope> scopes;
    std::map<StreamKind, std::size_t> seg_by_kind;
    const auto segment_of_kind = [&](StreamKind kind) -> std::optional<std::size_t> {
        const auto it = seg_by_kind.find(kind);
        if (it != seg_by_kind.end()) {
            return it->second;
        }
        StreamScope sc        = scope_of(kind);
        const std::size_t idx = encoder.add_segment(sc);
        scopes.push_back(std::move(sc));
        seg_by_kind[kind] = idx;
        return idx;
    };
    const std::size_t root_segment = *segment_of_kind(stream_of_text(text));
    const EntryRef    root         = encoder.add_record_tree(root_segment, text, segment_of_kind);
    std::vector<std::vector<std::size_t>> peers;
    for (std::size_t s = 0; s < encoder.segment_count(); ++s) {
        peers.push_back(encoder.peers(s));
    }
    return EncodedTree{std::move(scopes), encoder.finish(), root, std::move(peers)};
}

TransactionDecoder make_decoder(const std::vector<StreamScope>&               scopes,
                                const std::vector<std::vector<SegmentEntry>>& entries,
                                const std::vector<std::vector<std::size_t>>&  peers) {
    TransactionDecoder decoder(kLimits);
    for (std::size_t s = 0; s < scopes.size(); ++s) {
        (void)decoder.add_segment(scopes[s], entries[s], s < peers.size() ? peers[s] : std::vector<std::size_t>{});
    }
    return decoder;
}

std::vector<std::vector<SegmentEntry>> round_trip_segments(
    const std::vector<std::vector<SegmentEntry>>& entries) {
    const SchemaData& schema   = schema_data();
    const ContainerRules rules = container_rules(kMaxBodyBytes, kLimits.max_depth);
    std::optional<std::uint64_t> none_codec_id;
    for (const CodecEntry& codec : schema.codecs) {
        if (codec.construction == DeclaredCodec::None) {
            none_codec_id = codec.id;
            break;
        }
    }
    if (!none_codec_id.has_value()) {
        throw std::runtime_error("no uncompressed codec declared in schema");
    }
    CodecProfileTable profiles;
    const std::uint64_t profile_id = profiles.intern(
        CodecProfile{schema.container_versions.front(), schema.field_table_version, *none_codec_id,
                     std::nullopt, std::nullopt, std::nullopt, 1ULL},
        rules);

    std::vector<std::vector<SegmentEntry>> decoded_entries;
    decoded_entries.reserve(entries.size());
    for (const auto& seg_entries : entries) {
        const Segment wire = encode_segment(profile_id, 0, seg_entries, profiles, rules);
        DecodedSegment dec = decode_segment(wire, profiles, rules);
        decoded_entries.push_back(std::move(dec.entries));
    }
    return decoded_entries;
}

std::vector<std::string> split_tuple(std::string_view tuple) {
    CborReader reader(tuple);
    const std::uint64_t count = reader.read_array();
    std::vector<std::string> items;
    items.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        items.emplace_back(reader.read_item(kLimits.max_depth));
    }
    EXPECT_TRUE(reader.at_end());
    return items;
}

std::string join_tuple(const std::vector<std::string>& items) {
    std::string out;
    cbor_append_array_head(out, items.size());
    for (const auto& item : items) {
        out.append(item);
    }
    return out;
}

void expect_module_link_equal(const ModuleLinkReceipt& actual,
                              const ModuleLinkReceipt& expected,
                              std::string_view         label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.owner_scope(), expected.owner_scope()) << label;
    EXPECT_EQ(actual.parent_module_id(), expected.parent_module_id()) << label;
    EXPECT_EQ(actual.dependency_merkle_root(), expected.dependency_merkle_root()) << label;
    EXPECT_EQ(actual.child_name(), expected.child_name()) << label;
    EXPECT_EQ(actual.child_program_version_id(), expected.child_program_version_id()) << label;
    EXPECT_EQ(actual.child_bundle_id(), expected.child_bundle_id()) << label;
    EXPECT_EQ(actual.child_input_contract_fingerprint(),
              expected.child_input_contract_fingerprint())
        << label;
    EXPECT_EQ(actual.child_output_contract_fingerprint(),
              expected.child_output_contract_fingerprint())
        << label;
    EXPECT_EQ(actual.granted_capabilities(), expected.granted_capabilities()) << label;
    EXPECT_EQ(actual.granted_effects(), expected.granted_effects()) << label;
    EXPECT_EQ(actual.budget(), expected.budget()) << label;
    EXPECT_EQ(actual.minimum_execution_guarantee(), expected.minimum_execution_guarantee())
        << label;
}

void expect_child_relation_head_equal(const ProgramChildRelationHead& actual,
                                      const ProgramChildRelationHead& expected,
                                      std::string_view                label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.epoch(), expected.epoch()) << label;
    EXPECT_EQ(actual.count(), expected.count()) << label;
    EXPECT_EQ(actual.open_count(), expected.open_count()) << label;
    EXPECT_EQ(actual.committed_budget(), expected.committed_budget()) << label;
    EXPECT_EQ(actual.closed(), expected.closed()) << label;
    EXPECT_EQ(actual.data().owner_scope, expected.data().owner_scope) << label;
    EXPECT_EQ(actual.data().parent_run_id, expected.data().parent_run_id) << label;
    EXPECT_EQ(actual.data().epoch, expected.data().epoch) << label;
    EXPECT_EQ(actual.data().count, expected.data().count) << label;
    EXPECT_EQ(actual.data().open_count, expected.data().open_count) << label;
    EXPECT_EQ(actual.data().committed_budget, expected.data().committed_budget) << label;
    EXPECT_EQ(actual.data().closed, expected.data().closed) << label;
    EXPECT_EQ(actual.data().closed_by, expected.data().closed_by) << label;
}

void expect_run_lineage_equal(const ProgramRunLineage& actual,
                              const ProgramRunLineage& expected,
                              std::string_view         label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.owner_scope(), expected.owner_scope()) << label;
    EXPECT_EQ(actual.lineage_id(), expected.lineage_id()) << label;
    EXPECT_EQ(actual.root_run_id(), expected.root_run_id()) << label;
    EXPECT_EQ(actual.active_generation(), expected.active_generation()) << label;
    EXPECT_EQ(actual.active_generation_id(), expected.active_generation_id()) << label;
    EXPECT_EQ(actual.active_run_record_id(), expected.active_run_record_id()) << label;
    EXPECT_EQ(actual.active_journal_head(), expected.active_journal_head()) << label;
    EXPECT_EQ(actual.remaining_budget(), expected.remaining_budget()) << label;
    EXPECT_EQ(actual.inflight_reservation(), expected.inflight_reservation()) << label;
    EXPECT_EQ(actual.predecessor_head_id(), expected.predecessor_head_id()) << label;
    EXPECT_EQ(actual.created_at_ms(), expected.created_at_ms()) << label;
    EXPECT_EQ(actual.updated_at_ms(), expected.updated_at_ms()) << label;
    EXPECT_EQ(actual.committed_descendant_budget(), expected.committed_descendant_budget())
        << label;
}

void expect_run_generation_equal(const ProgramRunGeneration& actual,
                                 const ProgramRunGeneration& expected,
                                 std::string_view            label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.owner_scope(), expected.owner_scope()) << label;
    EXPECT_EQ(actual.lineage_id(), expected.lineage_id()) << label;
    EXPECT_EQ(actual.generation(), expected.generation()) << label;
    EXPECT_EQ(actual.run_id(), expected.run_id()) << label;
    EXPECT_EQ(actual.program_version_id(), expected.program_version_id()) << label;
    EXPECT_EQ(actual.bundle_id(), expected.bundle_id()) << label;
    EXPECT_EQ(actual.initial_run_record_id(), expected.initial_run_record_id()) << label;
    EXPECT_EQ(actual.initial_journal_head(), expected.initial_journal_head()) << label;
    EXPECT_EQ(actual.predecessor_generation_id(), expected.predecessor_generation_id()) << label;
    EXPECT_EQ(actual.created_at_ms(), expected.created_at_ms()) << label;
    EXPECT_EQ(actual.child_depth(), expected.child_depth()) << label;

    const auto actual_rep   = actual.replacement_receipt();
    const auto expected_rep = expected.replacement_receipt();
    ASSERT_EQ(actual_rep.has_value(), expected_rep.has_value()) << label;
    if (actual_rep.has_value()) {
        EXPECT_EQ(actual_rep->id(), expected_rep->id()) << label;
        EXPECT_EQ(actual_rep->serialize_canonical(), expected_rep->serialize_canonical()) << label;
    }

    const auto actual_gm   = actual.graph_migration_receipt();
    const auto expected_gm = expected.graph_migration_receipt();
    ASSERT_EQ(actual_gm.has_value(), expected_gm.has_value()) << label;
    if (actual_gm.has_value()) {
        EXPECT_EQ(actual_gm->id(), expected_gm->id()) << label;
        EXPECT_EQ(actual_gm->serialize_canonical(), expected_gm->serialize_canonical()) << label;
    }

    const auto actual_tr   = actual.runtime_state_transfer_receipt();
    const auto expected_tr = expected.runtime_state_transfer_receipt();
    ASSERT_EQ(actual_tr.has_value(), expected_tr.has_value()) << label;
    if (actual_tr.has_value()) {
        EXPECT_EQ(actual_tr->id(), expected_tr->id()) << label;
        EXPECT_EQ(actual_tr->serialize_canonical(), expected_tr->serialize_canonical()) << label;
    }
}

void expect_json_equal(const json& actual, const json& expected, std::string_view label) {
    EXPECT_EQ(neograph::detail::canonical_json_bytes(actual),
              neograph::detail::canonical_json_bytes(expected))
        << label;
}

void expect_typed_graph_event_equal(const graph::TypedGraphEvent& actual,
                                    const graph::TypedGraphEvent& expected,
                                    std::string_view              label) {
    ASSERT_EQ(actual.index(), expected.index()) << label;
    if (const auto* a = std::get_if<graph::NodeStartEvent>(&actual)) {
        const auto& e = std::get<graph::NodeStartEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->retry_attempt, e.retry_attempt) << label;
        expect_json_equal(a->data, e.data, label);
    } else if (const auto* a = std::get_if<graph::NodeEndEvent>(&actual)) {
        const auto& e = std::get<graph::NodeEndEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->command_goto, e.command_goto) << label;
        EXPECT_EQ(a->send_count, e.send_count) << label;
        expect_json_equal(a->data, e.data, label);
    } else if (const auto* a = std::get_if<graph::LlmTokenEvent>(&actual)) {
        const auto& e = std::get<graph::LlmTokenEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->token, e.token) << label;
    } else if (const auto* a = std::get_if<graph::ChannelWriteEvent>(&actual)) {
        const auto& e = std::get<graph::ChannelWriteEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->channel, e.channel) << label;
        expect_json_equal(a->value, e.value, label);
    } else if (const auto* a = std::get_if<graph::StateSnapshotEvent>(&actual)) {
        const auto& e = std::get<graph::StateSnapshotEvent>(expected);
        expect_json_equal(a->state, e.state, label);
    } else if (const auto* a = std::get_if<graph::RoutingEvent>(&actual)) {
        const auto& e = std::get<graph::RoutingEvent>(expected);
        EXPECT_EQ(a->command_goto, e.command_goto) << label;
        EXPECT_EQ(a->next_nodes, e.next_nodes) << label;
        EXPECT_EQ(a->step, e.step) << label;
        expect_json_equal(a->data, e.data, label);
    } else if (const auto* a = std::get_if<graph::SendDispatchEvent>(&actual)) {
        const auto& e = std::get<graph::SendDispatchEvent>(expected);
        ASSERT_EQ(a->sends.size(), e.sends.size()) << label;
        for (std::size_t i = 0; i < a->sends.size(); ++i) {
            EXPECT_EQ(a->sends[i].target_node, e.sends[i].target_node) << label;
            expect_json_equal(a->sends[i].input, e.sends[i].input, label);
            EXPECT_EQ(a->sends[i].source_node, e.sends[i].source_node) << label;
        }
    } else if (const auto* a = std::get_if<graph::InterruptEvent>(&actual)) {
        const auto& e = std::get<graph::InterruptEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->phase, e.phase) << label;
        EXPECT_EQ(a->checkpoint_id, e.checkpoint_id) << label;
        expect_json_equal(a->data, e.data, label);
    } else if (const auto* a = std::get_if<graph::ErrorEvent>(&actual)) {
        const auto& e = std::get<graph::ErrorEvent>(expected);
        EXPECT_EQ(a->node_name, e.node_name) << label;
        EXPECT_EQ(a->message, e.message) << label;
        expect_json_equal(a->data, e.data, label);
    } else if (const auto* a = std::get_if<graph::RawGraphEvent>(&actual)) {
        const auto& e = std::get<graph::RawGraphEvent>(expected);
        EXPECT_EQ(a->event.type, e.event.type) << label;
        EXPECT_EQ(a->event.node_name, e.event.node_name) << label;
        expect_json_equal(a->event.data, e.event.data, label);
    }
}

void expect_event_equal(const ProgramEvent& actual,
                        const ProgramEvent& expected,
                        std::string_view    label) {
    EXPECT_EQ(actual.id, expected.id) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.sequence, expected.sequence) << label;
    EXPECT_EQ(actual.timestamp_ms, expected.timestamp_ms) << label;
    EXPECT_EQ(actual.run_id, expected.run_id) << label;
    EXPECT_EQ(actual.program_version_id, expected.program_version_id) << label;
    EXPECT_EQ(actual.bundle_id, expected.bundle_id) << label;
    EXPECT_EQ(actual.operation_id, expected.operation_id) << label;
    EXPECT_EQ(actual.core_generation_id, expected.core_generation_id) << label;
    EXPECT_EQ(actual.core_run_id, expected.core_run_id) << label;
    EXPECT_EQ(actual.trace_id, expected.trace_id) << label;
    EXPECT_EQ(actual.attempt, expected.attempt) << label;
    EXPECT_EQ(actual.kind, expected.kind) << label;
    ASSERT_EQ(actual.payload.index(), expected.payload.index()) << label;
    if (const auto* a = std::get_if<ProgramStartedEvent>(&actual.payload)) {
        EXPECT_EQ(*a, std::get<ProgramStartedEvent>(expected.payload)) << label;
    } else if (const auto* a = std::get_if<graph::TypedGraphEvent>(&actual.payload)) {
        expect_typed_graph_event_equal(*a, std::get<graph::TypedGraphEvent>(expected.payload),
                                       label);
    } else if (const auto* a = std::get_if<ProgramEmitEvent>(&actual.payload)) {
        const auto& e = std::get<ProgramEmitEvent>(expected.payload);
        EXPECT_EQ(a->operation_id, e.operation_id) << label;
        expect_json_equal(a->value, e.value, label);
    } else if (const auto* a = std::get_if<ProgramCheckpointEvent>(&actual.payload)) {
        EXPECT_EQ(*a, std::get<ProgramCheckpointEvent>(expected.payload)) << label;
    } else if (const auto* a = std::get_if<ProgramTerminalEvent>(&actual.payload)) {
        EXPECT_EQ(*a, std::get<ProgramTerminalEvent>(expected.payload)) << label;
    } else if (const auto* a = std::get_if<ProgramOperationEvent>(&actual.payload)) {
        EXPECT_EQ(*a, std::get<ProgramOperationEvent>(expected.payload)) << label;
    }
}

void expect_run_invocation_equal(const RunInvocation& actual,
                                 const RunInvocation& expected,
                                 std::string_view     label) {
    EXPECT_EQ(actual.canonical_identity(), expected.canonical_identity()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.protocol_revision, expected.protocol_revision) << label;
    EXPECT_EQ(actual.owner_scope, expected.owner_scope) << label;
    EXPECT_EQ(actual.agent_id, expected.agent_id) << label;
    EXPECT_EQ(actual.program_version_id, expected.program_version_id) << label;
    EXPECT_EQ(actual.run_id, expected.run_id) << label;
    EXPECT_EQ(actual.parent_run_id, expected.parent_run_id) << label;
    EXPECT_EQ(actual.budget, expected.budget) << label;
    expect_json_equal(actual.input, expected.input, label);
    EXPECT_EQ(actual.message_sequence, expected.message_sequence) << label;
    EXPECT_EQ(actual.idempotency_key, expected.idempotency_key) << label;
    EXPECT_EQ(actual.correlation_id, expected.correlation_id) << label;
    EXPECT_EQ(actual.artifact, expected.artifact) << label;
    ASSERT_EQ(actual.selected_activation.has_value(), expected.selected_activation.has_value())
        << label;
    if (actual.selected_activation.has_value()) {
        EXPECT_EQ(actual.selected_activation->id(), expected.selected_activation->id()) << label;
        EXPECT_EQ(actual.selected_activation->serialize_canonical(),
                  expected.selected_activation->serialize_canonical())
            << label;
    }
    EXPECT_EQ(actual, expected) << label;
}

void expect_result_equal(const ProgramResult& actual,
                         const ProgramResult& expected,
                         std::string_view     label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.status(), expected.status()) << label;
    EXPECT_EQ(actual.run_id(), expected.run_id()) << label;
    EXPECT_EQ(actual.program_version_id(), expected.program_version_id()) << label;
    EXPECT_EQ(actual.bundle_id(), expected.bundle_id()) << label;
    EXPECT_EQ(actual.operation_id(), expected.operation_id()) << label;
    EXPECT_EQ(actual.attempt(), expected.attempt()) << label;
    EXPECT_EQ(neograph::detail::canonical_json_bytes(actual.output()),
              neograph::detail::canonical_json_bytes(expected.output()))
        << label;
    EXPECT_EQ(actual.usage(), expected.usage()) << label;
    EXPECT_EQ(actual.remaining_budget(), expected.remaining_budget()) << label;
    EXPECT_EQ(actual.checkpoint(), expected.checkpoint()) << label;
    EXPECT_EQ(actual.execution_trace(), expected.execution_trace()) << label;
    EXPECT_EQ(actual.monetary_records(), expected.monetary_records()) << label;

    const auto actual_interrupt   = actual.interrupt();
    const auto expected_interrupt = expected.interrupt();
    ASSERT_EQ(actual_interrupt.has_value(), expected_interrupt.has_value()) << label;
    if (actual_interrupt.has_value()) {
        EXPECT_EQ(actual_interrupt->core_node, expected_interrupt->core_node) << label;
        EXPECT_EQ(neograph::detail::canonical_json_bytes(actual_interrupt->value),
                  neograph::detail::canonical_json_bytes(expected_interrupt->value))
            << label;
        EXPECT_EQ(actual_interrupt->pending_input, expected_interrupt->pending_input) << label;
        EXPECT_EQ(actual_interrupt->pending_effect, expected_interrupt->pending_effect) << label;
    }

    std::optional<std::string>    expected_failure_err;
    std::optional<ProgramFailure> expected_failure;
    try {
        expected_failure = expected.failure();
    } catch (const std::invalid_argument& err) {
        expected_failure_err = err.what();
    }
    if (expected_failure_err.has_value()) {
        try {
            (void)actual.failure();
            FAIL() << label << ": expected failure() to throw for unresolved native provider evidence";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), *expected_failure_err) << label;
        }
    } else {
        const auto actual_failure = actual.failure();
        ASSERT_EQ(actual_failure.has_value(), expected_failure.has_value()) << label;
        if (actual_failure.has_value()) {
            EXPECT_EQ(*actual_failure, *expected_failure) << label;
            ASSERT_EQ(static_cast<bool>(actual_failure->provider_outcome),
                      static_cast<bool>(expected_failure->provider_outcome))
                << label;
            if (expected_failure->provider_outcome) {
                EXPECT_EQ(neograph::detail::canonical_json_bytes(
                              neograph::provider_codec::observe_outcome(
                                  *actual_failure->provider_outcome)),
                          neograph::detail::canonical_json_bytes(
                              neograph::provider_codec::observe_outcome(
                                  *expected_failure->provider_outcome)))
                    << label;
            }
        }
    }

    const auto& actual_auth   = actual.provider_budget_authority();
    const auto& expected_auth = expected.provider_budget_authority();
    ASSERT_EQ(actual_auth.has_value(), expected_auth.has_value()) << label;
    if (actual_auth.has_value()) {
        EXPECT_EQ(actual_auth->charged, expected_auth->charged) << label;
        EXPECT_EQ(actual_auth->reserved, expected_auth->reserved) << label;
        EXPECT_EQ(actual_auth->provider_effects, expected_auth->provider_effects) << label;
        EXPECT_EQ(actual_auth->has_report, expected_auth->has_report) << label;
        EXPECT_EQ(neograph::detail::canonical_json_bytes(
                      neograph::provider_codec::encode_usage(actual_auth->reports)),
                  neograph::detail::canonical_json_bytes(
                      neograph::provider_codec::encode_usage(expected_auth->reports)))
            << label;
    }
}

void expect_optional_json_equal(const std::optional<json>& actual,
                                const std::optional<json>& expected,
                                std::string_view           label) {
    ASSERT_EQ(actual.has_value(), expected.has_value()) << label;
    if (actual.has_value()) {
        expect_json_equal(*actual, *expected, label);
    }
}

void expect_command_journal_entry_equal(const ProgramJavaScriptCommandJournalEntry& actual,
                                        const ProgramJavaScriptCommandJournalEntry& expected,
                                        std::string_view                            label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.coordinate_id(), expected.coordinate_id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.sequence(), expected.sequence()) << label;
    EXPECT_EQ(actual.bundle_id(), expected.bundle_id()) << label;
    EXPECT_EQ(actual.command_ordinal(), expected.command_ordinal()) << label;
    EXPECT_EQ(actual.command(), expected.command()) << label;
    EXPECT_EQ(actual.command().protocol_version(), expected.command().protocol_version()) << label;
    EXPECT_EQ(actual.command().kind(), expected.command().kind()) << label;
    EXPECT_EQ(actual.command().import_slot(), expected.command().import_slot()) << label;
    EXPECT_EQ(actual.command().source_site(), expected.command().source_site()) << label;
    expect_json_equal(actual.command().arguments(), expected.command().arguments(), label);
    EXPECT_EQ(actual.effect_identity(), expected.effect_identity()) << label;
    expect_optional_json_equal(actual.terminal_result(), expected.terminal_result(), label);
    expect_optional_json_equal(actual.settled_members(), expected.settled_members(), label);
    expect_optional_json_equal(actual.await_started_at(), expected.await_started_at(), label);
    EXPECT_EQ(actual.pending(), expected.pending()) << label;
    EXPECT_EQ(actual.completed(), expected.completed()) << label;
}

void expect_journal_record_equal(const ProgramJournalRecord& actual,
                                 const ProgramJournalRecord& expected,
                                 std::string_view            label) {
    EXPECT_EQ(actual.id, expected.id) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.previous_id, expected.previous_id) << label;
    EXPECT_EQ(actual.run_id, expected.run_id) << label;
    EXPECT_EQ(actual.program_version_id, expected.program_version_id) << label;
    EXPECT_EQ(actual.bundle_id, expected.bundle_id) << label;
    EXPECT_EQ(actual.sequence, expected.sequence) << label;
    EXPECT_EQ(actual.continuation, expected.continuation) << label;
    EXPECT_EQ(actual.remaining_budget, expected.remaining_budget) << label;
    EXPECT_EQ(actual.inflight_reservation, expected.inflight_reservation) << label;
    EXPECT_EQ(actual.core_checkpoint, expected.core_checkpoint) << label;
    EXPECT_EQ(actual.timestamp_ms, expected.timestamp_ms) << label;
}

void expect_child_record_equal(const ProgramChildRecord& actual,
                               const ProgramChildRecord& expected,
                               std::string_view          label) {
    EXPECT_EQ(actual.child_run_id, expected.child_run_id) << label;
    EXPECT_EQ(actual.link_id, expected.link_id) << label;
    EXPECT_EQ(actual.link_receipt, expected.link_receipt) << label;
    EXPECT_EQ(actual.state, expected.state) << label;
    EXPECT_EQ(actual.terminal_generation, expected.terminal_generation) << label;
    EXPECT_EQ(actual.invocation.parent_run_id, expected.invocation.parent_run_id) << label;
    EXPECT_EQ(actual.invocation.child_depth, expected.invocation.child_depth) << label;
    EXPECT_EQ(actual.invocation.trace_id, expected.invocation.trace_id) << label;
    EXPECT_EQ(actual.invocation.granted_budget, expected.invocation.granted_budget) << label;
    expect_json_equal(actual.invocation.input, expected.invocation.input, label);

    ASSERT_EQ(actual.terminal_result.has_value(), expected.terminal_result.has_value()) << label;
    if (actual.terminal_result.has_value()) {
        expect_result_equal(*actual.terminal_result, *expected.terminal_result, label);
    }
}

void expect_child_relation_equal(const ProgramChildRelation& actual,
                                 const ProgramChildRelation& expected,
                                 std::string_view            label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.data().owner_scope, expected.data().owner_scope) << label;
    EXPECT_EQ(actual.data().parent_run_id, expected.data().parent_run_id) << label;
    EXPECT_EQ(actual.data().ordinal, expected.data().ordinal) << label;
    EXPECT_EQ(actual.data().row_version, expected.data().row_version) << label;
    EXPECT_EQ(actual.is_open(), expected.is_open()) << label;
    expect_child_record_equal(actual.child(), expected.child(), label);
}

void expect_run_record_equal(const ProgramRunRecord& actual,
                             const ProgramRunRecord& expected,
                             std::string_view        label) {
    EXPECT_EQ(actual.id(), expected.id()) << label;
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    EXPECT_EQ(actual.owner_scope(), expected.owner_scope()) << label;
    EXPECT_EQ(actual.run_id(), expected.run_id()) << label;
    EXPECT_EQ(actual.logical_run_id(), expected.logical_run_id()) << label;
    EXPECT_EQ(actual.program_version_id(), expected.program_version_id()) << label;
    EXPECT_EQ(actual.bundle_id(), expected.bundle_id()) << label;
    EXPECT_EQ(actual.binding_fingerprint(), expected.binding_fingerprint()) << label;
    EXPECT_EQ(actual.child_depth(), expected.child_depth()) << label;
    EXPECT_EQ(actual.continuation(), expected.continuation()) << label;
    EXPECT_EQ(actual.remaining_budget(), expected.remaining_budget()) << label;
    EXPECT_EQ(actual.exact_checkpoint(), expected.exact_checkpoint()) << label;
    EXPECT_EQ(actual.exact_checkpoint_content_id(), expected.exact_checkpoint_content_id())
        << label;
    EXPECT_EQ(actual.attempt_resume(), expected.attempt_resume()) << label;
    EXPECT_EQ(actual.journal_head(), expected.journal_head()) << label;
    EXPECT_EQ(actual.event_sequence(), expected.event_sequence()) << label;
    EXPECT_EQ(actual.effect_sequence(), expected.effect_sequence()) << label;
    EXPECT_EQ(actual.created_at_ms(), expected.created_at_ms()) << label;
    EXPECT_EQ(actual.updated_at_ms(), expected.updated_at_ms()) << label;
    EXPECT_EQ(actual.fork_source_run_id(), expected.fork_source_run_id()) << label;
    EXPECT_EQ(actual.fork_source_program_version_id(),
              expected.fork_source_program_version_id())
        << label;
    EXPECT_EQ(actual.fork_source_checkpoint_id(), expected.fork_source_checkpoint_id()) << label;
    EXPECT_EQ(actual.recorded_binding_set_fingerprint(),
              expected.recorded_binding_set_fingerprint())
        << label;
    EXPECT_EQ(actual.invocation(), expected.invocation()) << label;
    EXPECT_EQ(actual.legacy_children_for_migration(), expected.legacy_children_for_migration())
        << label;

    const auto actual_settled   = actual.settled_branches();
    const auto expected_settled = expected.settled_branches();
    ASSERT_EQ(actual_settled.has_value(), expected_settled.has_value()) << label;
    if (actual_settled.has_value()) {
        expect_json_equal(*actual_settled, *expected_settled, label);
    }

    const auto actual_input   = actual.pending_input();
    const auto expected_input = expected.pending_input();
    ASSERT_EQ(actual_input.has_value(), expected_input.has_value()) << label;
    if (actual_input.has_value()) {
        EXPECT_EQ(actual_input->serialize_canonical(), expected_input->serialize_canonical())
            << label;
    }

    const auto actual_effect   = actual.pending_effect();
    const auto expected_effect = expected.pending_effect();
    ASSERT_EQ(actual_effect.has_value(), expected_effect.has_value()) << label;
    if (actual_effect.has_value()) {
        EXPECT_EQ(actual_effect->serialize_canonical(), expected_effect->serialize_canonical())
            << label;
    }

    const auto actual_terminal   = actual.terminal_result();
    const auto expected_terminal = expected.terminal_result();
    ASSERT_EQ(actual_terminal.has_value(), expected_terminal.has_value()) << label;
    if (actual_terminal.has_value()) {
        expect_result_equal(*actual_terminal, *expected_terminal, label);
    }

    const auto actual_fork   = actual.fork_receipt();
    const auto expected_fork = expected.fork_receipt();
    ASSERT_EQ(actual_fork.has_value(), expected_fork.has_value()) << label;
    if (actual_fork.has_value()) {
        EXPECT_EQ(actual_fork->serialize_canonical(), expected_fork->serialize_canonical())
            << label;
    }
}

template <typename Fn>
void expect_v3_error(Fn&& fn, RecordV3ErrorCode expected, std::string_view label) {
    neograph::program::detail::reset_record_json_parse_count();
    try {
        fn();
        FAIL() << label << ": expected RecordV3Error(" << to_string(expected) << ")";
    } catch (const RecordV3Error& err) {
        EXPECT_EQ(err.code(), expected) << label << ": " << err.what();
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << label;
}

std::vector<std::pair<std::string, ModuleLinkReceipt>> module_link_variants() {
    using record_v3_cases::digest;
    std::vector<std::pair<std::string, ModuleLinkReceipt>> out;
    out.emplace_back("base_case", record_v3_cases::module_link());

    {
        ModuleLinkReceiptData d;
        d.owner_scope                       = "tenant:alpha";
        d.parent_module_id                  = digest('a');
        d.dependency_merkle_root            = digest('b');
        d.child_name                        = "worker-child";
        d.child_program_version_id          = digest('c');
        d.child_bundle_id                   = digest('d');
        d.child_input_contract_fingerprint  = digest('e');
        d.child_output_contract_fingerprint = digest('f');
        d.granted_capabilities              = {"cap.search", "cap.alpha", "cap.write"};
        d.granted_effects                   = {"effect.log", "effect.emit"};
        d.budget                            = BudgetLimits{5000, 1200, 900, 4, 250, 1000, 2, 3, 12};
        d.minimum_execution_guarantee       = ExecutionGuarantee::Strict;
        out.emplace_back("strict_multi_lists", ModuleLinkReceipt::create(std::move(d)));
    }

    {
        ModuleLinkReceiptData d;
        d.owner_scope                       = "tenant:recorded";
        d.parent_module_id                  = digest('7');
        d.dependency_merkle_root            = digest('8');
        d.child_name                        = "recorded-child";
        d.child_program_version_id          = digest('9');
        d.child_bundle_id                   = digest('0');
        d.child_input_contract_fingerprint  = digest('1');
        d.child_output_contract_fingerprint = digest('2');
        d.granted_capabilities              = {"cap.single"};
        d.granted_effects                   = {};
        d.budget                            = BudgetLimits{0, 0, 0, 1, 1, 1, 0, 0, 0};
        d.minimum_execution_guarantee       = ExecutionGuarantee::Recorded;
        out.emplace_back("recorded_zero_optional_limits", ModuleLinkReceipt::create(std::move(d)));
    }

    {
        ModuleLinkReceiptData d;
        d.owner_scope                       = "tenant:max-bounds";
        d.parent_module_id                  = digest('3');
        d.dependency_merkle_root            = digest('4');
        d.child_name                        = "max-child";
        d.child_program_version_id          = digest('5');
        d.child_bundle_id                   = digest('6');
        d.child_input_contract_fingerprint  = digest('7');
        d.child_output_contract_fingerprint = digest('8');
        d.granted_capabilities              = {};
        d.granted_effects                   = {"effect.only"};
        d.budget = BudgetLimits{
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint32_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint32_t>::max(),
            MAX_REPRESENTABLE_CHILD_DEPTH,
            std::numeric_limits<std::uint64_t>::max(),
        };
        d.minimum_execution_guarantee = ExecutionGuarantee::Unmanaged;
        out.emplace_back("max_numeric_bounds", ModuleLinkReceipt::create(std::move(d)));
    }

    return out;
}

}  // namespace

void expect_publication_equal(const ProgramTransitionPublication& actual,
                              const ProgramTransitionPublication& expected,
                              std::string_view                     label);

// Building a child synthesis record reads the text of each of its seven sub-record slots
// (proposal, grant, parent version, parent run, parent lineage, parent generation, reservation)
// and the source text stored in the proposal, so each child synthesis record accounts for eight
// embedded record texts. ProgramRunRecord emits its embedded invocation and any pending input,
// pending effect, terminal result, and fork receipt directly without re-parsing their canonical
// text.
constexpr std::size_t kTextsPerChildSynthesisRecord = 8;

std::size_t embedded_record_text_count(const TypedRecord& record) {
    if (!std::holds_alternative<ProgramTransitionPublication>(record)) return 0;
    return std::get<ProgramTransitionPublication>(record).child_synthesis_records.size() *
           kTextsPerChildSynthesisRecord;
}

TEST(RecordV3Typed, DispatchesBySchemaFormatCode) {
    const FormatEntry* module_link_fmt         = find_format(kModuleLinkReceiptFormat);
    const FormatEntry* child_relation_head_fmt = find_format(kChildRelationHeadFormat);
    const FormatEntry* run_lineage_fmt         = find_format(kRunLineageFormat);
    const FormatEntry* run_generation_fmt      = find_format(kRunGenerationFormat);
    const FormatEntry* event_fmt               = find_format(kEventFormat);
    const FormatEntry* run_invocation_fmt      = find_format(kRunInvocationFormat);
    const FormatEntry* result_fmt              = find_format(kResultFormat);
    const FormatEntry* command_journal_fmt     = find_format(kCommandJournalEntryFormat);
    const FormatEntry* journal_record_fmt      = find_format(kJournalRecordFormat);
    const FormatEntry* child_relation_fmt      = find_format(kChildRelationFormat);
    const FormatEntry* run_record_fmt          = find_format(kRunRecordFormat);
    const FormatEntry* publication_fmt         = find_format(kTransitionPublicationFormat);
    ASSERT_NE(module_link_fmt, nullptr);
    ASSERT_NE(child_relation_head_fmt, nullptr);
    ASSERT_NE(run_lineage_fmt, nullptr);
    ASSERT_NE(run_generation_fmt, nullptr);
    ASSERT_NE(event_fmt, nullptr);
    ASSERT_NE(run_invocation_fmt, nullptr);
    ASSERT_NE(result_fmt, nullptr);
    ASSERT_NE(command_journal_fmt, nullptr);
    ASSERT_NE(journal_record_fmt, nullptr);
    ASSERT_NE(child_relation_fmt, nullptr);
    ASSERT_NE(run_record_fmt, nullptr);
    ASSERT_NE(publication_fmt, nullptr);

    for (const FormatEntry& fmt : schema_data().formats) {
        if (fmt.format == kModuleLinkReceiptFormat || fmt.format == kChildRelationHeadFormat ||
            fmt.format == kRunLineageFormat || fmt.format == kRunGenerationFormat ||
            fmt.format == kEventFormat || fmt.format == kRunInvocationFormat ||
            fmt.format == kResultFormat || fmt.format == kCommandJournalEntryFormat ||
            fmt.format == kJournalRecordFormat || fmt.format == kChildRelationFormat ||
            fmt.format == kRunRecordFormat || fmt.format == kTransitionPublicationFormat) {
            EXPECT_TRUE(is_typed_format_code(fmt.code)) << fmt.format;
        } else {
            EXPECT_FALSE(is_typed_format_code(fmt.code)) << fmt.format;
        }
    }
    EXPECT_FALSE(is_typed_format_code(std::numeric_limits<std::uint32_t>::max()));

    std::size_t typed_entries           = 0;
    std::size_t untyped_entries         = 0;
    std::size_t expected_untyped_entries = 0;

    const auto all_cases = record_v3_cases::cases();

    for (const auto& c : all_cases) {
        const EncodedTree encoded = encode_tree(c.text);
        for (const auto& segment : encoded.entries) {
            for (const auto& entry : segment) {
                if (!is_typed_format_code(static_cast<std::uint32_t>(entry.format_code))) {
                    ++expected_untyped_entries;
                }
            }
        }
    }

    for (const auto& c : all_cases) {
        const EncodedTree encoded = encode_tree(c.text);
        TransactionDecoder typed_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        TransactionDecoder ref_decoder   = make_decoder(encoded.scopes, encoded.entries, encoded.peers);

        for (std::size_t s = 0; s < encoded.entries.size(); ++s) {
            for (std::size_t i = 0; i < encoded.entries[s].size(); ++i) {
                const SegmentEntry& e = encoded.entries[s][i];
                const FormatEntry* fmt = find_format_code(static_cast<std::uint32_t>(e.format_code));
                ASSERT_NE(fmt, nullptr) << c.name;

                neograph::program::detail::reset_record_json_parse_count();
                const TypedRecord result = decode_typed(typed_decoder, s, i);
                EXPECT_EQ(neograph::program::detail::record_json_parse_count(),
                          embedded_record_text_count(result))
                    << c.name;

                const std::string rebuilt = ref_decoder.rebuild_and_verify(s, i);
                if (fmt->code == module_link_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ModuleLinkReceipt>(result)) << c.name;
                    expect_module_link_equal(std::get<ModuleLinkReceipt>(result),
                                             ModuleLinkReceipt::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == child_relation_head_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramChildRelationHead>(result)) << c.name;
                    expect_child_relation_head_equal(std::get<ProgramChildRelationHead>(result),
                                                     ProgramChildRelationHead::parse(rebuilt),
                                                     c.name);
                    ++typed_entries;
                } else if (fmt->code == run_lineage_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramRunLineage>(result)) << c.name;
                    expect_run_lineage_equal(std::get<ProgramRunLineage>(result),
                                             ProgramRunLineage::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == run_generation_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramRunGeneration>(result)) << c.name;
                    expect_run_generation_equal(std::get<ProgramRunGeneration>(result),
                                                ProgramRunGeneration::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == event_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramEvent>(result)) << c.name;
                    expect_event_equal(std::get<ProgramEvent>(result), ProgramEvent::parse(rebuilt),
                                       c.name);
                    ++typed_entries;
                } else if (fmt->code == run_invocation_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<RunInvocation>(result)) << c.name;
                    expect_run_invocation_equal(std::get<RunInvocation>(result),
                                                RunInvocation::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == result_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramResult>(result)) << c.name;
                    expect_result_equal(std::get<ProgramResult>(result),
                                        ProgramResult::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == command_journal_fmt->code) {
                    ASSERT_TRUE(
                        std::holds_alternative<ProgramJavaScriptCommandJournalEntry>(result))
                        << c.name;
                    expect_command_journal_entry_equal(
                        std::get<ProgramJavaScriptCommandJournalEntry>(result),
                        ProgramJavaScriptCommandJournalEntry::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == journal_record_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramJournalRecord>(result)) << c.name;
                    expect_journal_record_equal(std::get<ProgramJournalRecord>(result),
                                                ProgramJournalRecord::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == child_relation_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramChildRelation>(result)) << c.name;
                    expect_child_relation_equal(std::get<ProgramChildRelation>(result),
                                                ProgramChildRelation::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == run_record_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramRunRecord>(result)) << c.name;
                    expect_run_record_equal(std::get<ProgramRunRecord>(result),
                                            ProgramRunRecord::parse(rebuilt), c.name);
                    ++typed_entries;
                } else if (fmt->code == publication_fmt->code) {
                    ASSERT_TRUE(std::holds_alternative<ProgramTransitionPublication>(result))
                        << c.name;
                    expect_publication_equal(
                        std::get<ProgramTransitionPublication>(result),
                        ProgramTransitionPublication::parse(rebuilt), c.name);
                    ++typed_entries;
                } else {
                    ASSERT_TRUE(std::holds_alternative<NotYetTyped>(result)) << c.name;
                    const auto& marker = std::get<NotYetTyped>(result);
                    EXPECT_EQ(marker.format_code, fmt->code) << c.name;
                    EXPECT_EQ(marker.format, fmt->format) << c.name;
                    EXPECT_EQ(marker.storage_schema_version, e.storage_schema_version) << c.name;
                    ++untyped_entries;
                }
            }
        }
    }

    EXPECT_GT(typed_entries, 0u);
    EXPECT_EQ(untyped_entries, expected_untyped_entries);
}

TEST(RecordV3Typed, DecodesWithoutParsingRecordJsonText) {
    const auto receipt        = record_v3_cases::module_link();
    const std::string text    = receipt.serialize_canonical();
    const EncodedTree encoded = encode_tree(text);

    {
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed = decode_typed(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
        ASSERT_TRUE(std::holds_alternative<ModuleLinkReceipt>(typed));
        expect_module_link_equal(std::get<ModuleLinkReceipt>(typed), receipt, "via_decode_typed");
    }

    {
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const ModuleLinkReceipt typed =
            decode_typed_module_link(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
        expect_module_link_equal(typed, receipt, "via_decode_typed_module_link");
    }

    neograph::program::detail::reset_record_json_parse_count();
    const ModuleLinkReceipt parsed = ModuleLinkReceipt::parse(text);
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u);
    expect_module_link_equal(parsed, receipt, "via_parse");
}

TEST(RecordV3Typed, ModuleLinkReceiptMatchesCanonicalParserAcrossVariants) {
    const auto variants = module_link_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, receipt] : variants) {
        const std::string text    = receipt.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ModuleLinkReceipt typed_direct =
            decode_typed_module_link(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ModuleLinkReceipt>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        const ModuleLinkReceipt parsed = ModuleLinkReceipt::parse(rebuilt);

        expect_module_link_equal(std::get<ModuleLinkReceipt>(typed_var), parsed, name);
        expect_module_link_equal(typed_direct, parsed, name);
        expect_module_link_equal(typed_direct, receipt, name);
    }

    // Stored JSON with unsorted capability and effect lists whose id matches the sorted body
    // continues to parse identically.
    ModuleLinkReceiptData sorted_data;
    sorted_data.owner_scope                       = "tenant:unsorted-json";
    sorted_data.parent_module_id                  = record_v3_cases::digest('1');
    sorted_data.dependency_merkle_root            = record_v3_cases::digest('2');
    sorted_data.child_name                        = "child-unsorted";
    sorted_data.child_program_version_id          = record_v3_cases::digest('3');
    sorted_data.child_bundle_id                   = record_v3_cases::digest('4');
    sorted_data.child_input_contract_fingerprint  = record_v3_cases::digest('5');
    sorted_data.child_output_contract_fingerprint = record_v3_cases::digest('6');
    sorted_data.granted_capabilities              = {"cap.alpha", "cap.zeta"};
    sorted_data.granted_effects                   = {"eff.alpha", "eff.zeta"};
    sorted_data.budget                            = BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1};
    sorted_data.minimum_execution_guarantee       = ExecutionGuarantee::Recorded;
    const auto expected_sorted                    = ModuleLinkReceipt::create(sorted_data);

    json unsorted_doc = neograph::detail::parse_json_strict(expected_sorted.serialize_canonical());
    unsorted_doc["granted_capabilities"] = json::array({"cap.zeta", "cap.alpha"});
    unsorted_doc["granted_effects"]      = json::array({"eff.zeta", "eff.alpha"});
    const auto parsed_unsorted =
        ModuleLinkReceipt::parse(neograph::detail::canonical_json_bytes(unsorted_doc));
    expect_module_link_equal(parsed_unsorted, expected_sorted, "unsorted_json_sorted_id");
}

TEST(RecordV3Typed, ModuleLinkReceiptRefusesInvalidRecordsIdentically) {
    const std::string base = record_v3_cases::module_link().serialize_canonical();

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"duplicate_capability",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_capabilities"] = json::array({"cap.dup", "cap.dup"});
         })},
        {"duplicate_effect",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_effects"] = json::array({"eff.dup", "eff.dup"});
         })},
        {"unsorted_capabilities_with_unsorted_id",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_capabilities"] = json::array({"cap.zeta", "cap.alpha"});
         })},
        {"unsorted_effects_with_unsorted_id",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_effects"] = json::array({"eff.zeta", "eff.alpha"});
         })},
        {"zero_max_concurrency",
         record_v3_cases::crafted(base, [](json& v) { v["budget"]["max_concurrency"] = 0; })},
        {"zero_max_program_operations",
         record_v3_cases::crafted(base, [](json& v) {
             v["budget"]["max_program_operations"] = 0;
         })},
        {"zero_max_core_steps",
         record_v3_cases::crafted(base, [](json& v) { v["budget"]["max_core_steps"] = 0; })},
        {"excessive_max_child_depth",
         record_v3_cases::crafted(base, [](json& v) {
             v["budget"]["max_child_depth"] = MAX_REPRESENTABLE_CHILD_DEPTH + 1;
         })},
        {"empty_execution_guarantee",
         record_v3_cases::crafted(base, [](json& v) { v["minimum_execution_guarantee"] = ""; })},
        {"unknown_execution_guarantee",
         record_v3_cases::crafted(base, [](json& v) {
             v["minimum_execution_guarantee"] = "bogus";
         })},
        {"uppercase_execution_guarantee",
         record_v3_cases::crafted(base, [](json& v) {
             v["minimum_execution_guarantee"] = "STRICT";
         })},
    };

    for (const auto& [name, bad_json] : bad_records) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ModuleLinkReceipt::parse(bad_json);
            FAIL() << name << ": ModuleLinkReceipt::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        const EncodedTree encoded  = encode_tree(bad_json);
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_module_link(direct_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed_module_link accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-child-relation-head";
    std::string expected_format_err;
    try {
        (void)ModuleLinkReceipt::parse(
            neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ModuleLinkReceipt::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::head_open().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_module_link(other_decoder, other_encoded.root.segment,
                                       other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_module_link";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on ModuleLinkReceipt::parse remain intact.
    EXPECT_THROW((void)ModuleLinkReceipt::parse("[]"), std::invalid_argument);
    {
        json extra = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ModuleLinkReceipt::parse(neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = 2;
        EXPECT_THROW((void)ModuleLinkReceipt::parse(neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json bad_id = neograph::detail::parse_json_strict(base);
        bad_id["id"] = "not-a-digest";
        EXPECT_THROW((void)ModuleLinkReceipt::parse(neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ModuleLinkReceiptRejectsContainerAndTupleViolations) {
    const std::string base    = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree encoded = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    {
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, 99, 0); }, RecordV3ErrorCode::BadScope,
                        "bad_segment");
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, 99); },
                        RecordV3ErrorCode::BadScope, "bad_index");
    }

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e = valid_entry;
        e.format_code  = 999999;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownFormat, "unknown_format");
    }
    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ModuleLinkReceipt::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[0].clear();
        cbor_append_text(slots[0], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_owner_scope_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[1].clear();
        cbor_append_bytes(slots[1], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_parent_module_digest");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto budget_slots = split_tuple(slots[10]);
        budget_slots[3].clear();
        cbor_append_uint(budget_slots[3],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1ull);
        slots[10]      = join_tuple(budget_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange, "u32_overflow_in_budget");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[10].clear();
        cbor_append_uint(slots[10], 1);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TypeMismatch, "non_array_budget");
    }
}

TEST(RecordV3Typed, ProgramChildRelationHeadMatchesCanonicalParserAcrossVariants) {
    std::vector<std::pair<std::string, ProgramChildRelationHead>> variants;
    variants.emplace_back("head_open", record_v3_cases::head_open());
    variants.emplace_back("head_closed", record_v3_cases::head_closed());
    variants.emplace_back("empty_head", ProgramChildRelationHead::empty("tenant:alpha", "run-empty"));
    {
        ProgramChildRelationHeadData d;
        d.owner_scope   = "tenant:bounds";
        d.parent_run_id = "parent-bounds";
        d.epoch         = std::numeric_limits<std::uint64_t>::max();
        d.count         = 42;
        d.open_count    = 0;
        d.committed_budget = RunBudget{
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            0,
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            0,
            std::numeric_limits<std::uint64_t>::max(),
            std::nullopt,
        };
        d.closed    = true;
        d.closed_by = record_v3_cases::digest('c');
        variants.emplace_back("max_permanent_budget_closed",
                              ProgramChildRelationHead::create(std::move(d)));
    }

    for (const auto& [name, head] : variants) {
        const std::string text    = head.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramChildRelationHead typed_direct =
            decode_typed_child_relation_head(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramChildRelationHead>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        neograph::program::detail::reset_record_json_parse_count();
        const ProgramChildRelationHead parsed = ProgramChildRelationHead::parse(rebuilt);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        expect_child_relation_head_equal(std::get<ProgramChildRelationHead>(typed_var), parsed,
                                         name);
        expect_child_relation_head_equal(typed_direct, parsed, name);
        expect_child_relation_head_equal(typed_direct, head, name);
    }
}

TEST(RecordV3Typed, ProgramChildRelationHeadRefusesInvalidRecordsIdentically) {
    const std::string base = record_v3_cases::head_open().serialize_canonical();

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"empty_owner_scope",
         record_v3_cases::crafted(base, [](json& v) { v["owner_scope"] = ""; })},
        {"open_count_exceeds_count",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]      = 3;
             v["count"]      = 2;
             v["open_count"] = 3;
         })},
        {"epoch_below_count",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]      = 1;
             v["count"]      = 2;
             v["open_count"] = 1;
         })},
        {"closed_without_closer",
         record_v3_cases::crafted(base, [](json& v) {
             v["closed"]    = true;
             v["closed_by"] = "";
         })},
        {"open_with_closer",
         record_v3_cases::crafted(base, [](json& v) {
             v["closed"]    = false;
             v["closed_by"] = record_v3_cases::digest('9');
         })},
        {"leased_max_concurrency",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_concurrency"] = 1;
         })},
        {"leased_max_child_depth",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_child_depth"] = 1;
         })},
        {"leased_max_node_retries",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_node_retries"] = 2;
         })},
        {"empty_rows_nonzero_committed_budget",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]                            = 0;
             v["count"]                            = 0;
             v["open_count"]                       = 0;
             json budget                           = json::object();
             budget["wall_time_ms"]                = 5;
             budget["model_tokens"]                = 0;
             budget["monetary_microunits"]         = 0;
             budget["max_concurrency"]             = 0;
             budget["max_program_operations"]      = 0;
             budget["max_core_steps"]              = 0;
             budget["max_dynamic_compiles"]        = 0;
             budget["max_child_depth"]             = 0;
             budget["max_total_children"]          = 0;
             v["committed_budget"]                 = budget;
         })},
    };

    for (const auto& [name, bad_json] : bad_records) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramChildRelationHead::parse(bad_json);
            FAIL() << name << ": ProgramChildRelationHead::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        const EncodedTree encoded  = encode_tree(bad_json);
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_child_relation_head(direct_decoder, encoded.root.segment,
                                                   encoded.root.index);
            FAIL() << name << ": decode_typed_child_relation_head accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramChildRelationHead::parse(
            neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramChildRelationHead::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_child_relation_head(other_decoder, other_encoded.root.segment,
                                               other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_child_relation_head";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals and JSON parse error wrapper on ProgramChildRelationHead::parse remain intact.
    try {
        (void)ProgramChildRelationHead::parse("{broken");
        FAIL() << "expected invalid JSON error";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()).find("Invalid stored ProgramChildRelationHead JSON: "),
                  0u);
    }
    EXPECT_THROW((void)ProgramChildRelationHead::parse("[]"), std::invalid_argument);
    {
        json extra = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW(
            (void)ProgramChildRelationHead::parse(neograph::detail::canonical_json_bytes(extra)),
            std::invalid_argument);
    }
    {
        json bad_ver = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = 2;
        EXPECT_THROW(
            (void)ProgramChildRelationHead::parse(neograph::detail::canonical_json_bytes(bad_ver)),
            std::invalid_argument);
    }
    {
        json bad_id = neograph::detail::parse_json_strict(base);
        bad_id["id"] = record_v3_cases::digest('0');
        EXPECT_THROW(
            (void)ProgramChildRelationHead::parse(neograph::detail::canonical_json_bytes(bad_id)),
            std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramChildRelationHeadRejectsContainerAndTupleViolations) {
    const std::string base         = record_v3_cases::head_open().serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramChildRelationHead::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[1].clear();
        cbor_append_text(slots[1], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_parent_run_id_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto budget_slots = split_tuple(slots[5]);
        budget_slots[3].clear();
        cbor_append_uint(budget_slots[3],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1ull);
        slots[5]       = join_tuple(budget_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange, "u32_overflow_in_budget");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[6].clear();
        cbor_append_uint(slots[6], 1);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TypeMismatch, "non_bool_closed");
    }
}

TEST(RecordV3Typed, ProgramRunLineageMatchesCanonicalParserAcrossVariants) {
    using record_v3_cases::digest;
    const auto [gen, initial] = record_v3_cases::generation_and_lineage();

    RunBudget remaining{5000, 1200, 900, 4, 250, 1000, 20, 3, 12};
    remaining.max_node_retries = 7;

    RunBudget reserved{100, 50, 25, 1, 10, 40, 2, 1, 3};
    reserved.max_node_retries = 0;

    RunBudget committed{300, 80, 60, 0, 20, 100, 5, 0, 4};

    const ProgramRunLineage successor = ProgramRunLineage::create(ProgramRunLineageData{
        initial.owner_scope(),
        initial.lineage_id(),
        initial.root_run_id(),
        2,
        digest('7'),
        digest('8'),
        digest('9'),
        remaining,
        reserved,
        initial.id(),
        0,
        1700000000999LL,
        committed,
    });

    const ProgramRunLineage max_bounds = ProgramRunLineage::create(ProgramRunLineageData{
        "tenant:max",
        program_run_lineage_id("tenant:max", "run-max"),
        "run-max",
        std::numeric_limits<std::uint64_t>::max(),
        digest('a'),
        digest('b'),
        digest('c'),
        RunBudget{
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint32_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint32_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
            std::numeric_limits<std::uint64_t>::max(),
        },
        RunBudget{},
        digest('d'),
        std::numeric_limits<std::int64_t>::max() - 1,
        std::numeric_limits<std::int64_t>::max(),
        RunBudget{},
    });

    const std::vector<std::pair<std::string, ProgramRunLineage>> variants = {
        {"initial_no_predecessor", initial},
        {"source_lineage", record_v3_cases::source_lineage()},
        {"successor_with_reservations_and_retries", successor},
        {"max_numeric_bounds", max_bounds},
    };

    for (const auto& [name, lineage] : variants) {
        const std::string text    = lineage.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder        = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);

        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramRunLineage typed_direct =
            decode_typed_run_lineage(direct_decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramRunLineage>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        neograph::program::detail::reset_record_json_parse_count();
        const ProgramRunLineage parsed = ProgramRunLineage::parse(rebuilt);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        expect_run_lineage_equal(std::get<ProgramRunLineage>(typed_var), parsed, name);
        expect_run_lineage_equal(typed_direct, parsed, name);
        expect_run_lineage_equal(typed_direct, lineage, name);
    }
}

TEST(RecordV3Typed, ProgramRunLineageRefusesInvalidRecordsIdentically) {
    const auto [gen, initial] = record_v3_cases::generation_and_lineage();
    const std::string base    = initial.serialize_canonical();

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"empty_owner_scope",
         record_v3_cases::crafted(base, [](json& v) { v["owner_scope"] = ""; })},
        {"mismatched_owner_for_lineage_id",
         record_v3_cases::crafted(base, [](json& v) { v["owner_scope"] = "other-owner"; })},
        {"mismatched_root_run_for_lineage_id",
         record_v3_cases::crafted(base, [](json& v) { v["root_run_id"] = "other-run"; })},
        {"zero_active_generation",
         record_v3_cases::crafted(base, [](json& v) { v["active_generation"] = 0; })},
        {"negative_created_at_ms",
         record_v3_cases::crafted(base, [](json& v) {
             v["created_at_ms"] = -1;
             v["updated_at_ms"] = 10;
         })},
        {"updated_before_created",
         record_v3_cases::crafted(base, [](json& v) {
             v["created_at_ms"] = 20;
             v["updated_at_ms"] = 19;
         })},
    };

    for (const auto& [name, bad_json] : bad_records) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramRunLineage::parse(bad_json);
            FAIL() << name << ": ProgramRunLineage::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        const EncodedTree encoded  = encode_tree(bad_json);
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_run_lineage(direct_decoder, encoded.root.segment,
                                           encoded.root.index);
            FAIL() << name << ": decode_typed_run_lineage accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramRunLineage::parse(neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramRunLineage::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_run_lineage(other_decoder, other_encoded.root.segment,
                                       other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_run_lineage";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on ProgramRunLineage::parse remain intact.
    EXPECT_THROW((void)ProgramRunLineage::parse("{broken"), json::parse_error);
    EXPECT_THROW((void)ProgramRunLineage::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramRunLineage::parse(neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = 2;
        EXPECT_THROW(
            (void)ProgramRunLineage::parse(neograph::detail::canonical_json_bytes(bad_ver)),
            std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(base);
        bad_id["id"] = record_v3_cases::digest('0');
        EXPECT_THROW((void)ProgramRunLineage::parse(neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramRunLineageRejectsContainerAndTupleViolations) {
    const auto [gen, initial]      = record_v3_cases::generation_and_lineage();
    const std::string base         = initial.serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramRunLineage::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[2].clear();
        cbor_append_text(slots[2], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_root_run_id_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[4].clear();
        cbor_append_bytes(slots[4], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_active_generation_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[10].clear();
        cbor_append_uint(slots[10],
                         static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ull);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange, "i64_overflow_created_at");
    }
}

namespace {

ProgramReplacementReceipt make_valid_replacement_receipt(std::string_view owner_scope,
                                                         std::string_view lineage_id,
                                                         std::string_view source_gen_id,
                                                         std::uint64_t    target_generation,
                                                         std::string_view target_run_id,
                                                         std::string_view target_version_id,
                                                         std::string_view target_bundle_id) {
    using record_v3_cases::digest;
    return ProgramReplacementReceipt(ProgramReplacementReceiptData{
        std::string(owner_scope),
        std::string(lineage_id),
        target_generation - 1,
        std::string(source_gen_id),
        digest('1'),
        "source-run",
        digest('2'),
        digest('3'),
        digest('4'),
        digest('5'),
        digest('6'),
        digest('7'),
        digest('8'),
        target_generation,
        std::string(target_run_id),
        std::string(target_version_id),
        std::string(target_bundle_id),
        digest('9'),
        digest('a'),
        digest('b'),
        digest('c'),
        digest('d'),
    });
}

ProgramRuntimeStateTransferReceipt make_valid_transfer_receipt(std::string_view owner_scope,
                                                               std::string_view lineage_id,
                                                               std::string_view source_gen_id,
                                                               std::uint64_t    target_generation,
                                                               std::string_view target_run_id,
                                                               std::string_view target_run_rec_id,
                                                               std::string_view target_journal_id) {
    using record_v3_cases::digest;
    return ProgramRuntimeStateTransferReceipt(ProgramRuntimeStateTransferReceiptData{
        std::string(owner_scope),
        std::string(lineage_id),
        std::string(source_gen_id),
        digest('1'),
        "source-run",
        digest('2'),
        digest('3'),
        target_generation,
        std::string(target_run_id),
        std::string(target_run_rec_id),
        std::string(target_journal_id),
        {digest('4'), digest('5')},
        digest('6'),
        {ProgramRuntimeStateTransferHookReference{digest('7'), digest('8'), digest('9')}},
    });
}

struct MigrationReceiptFixture {
    std::string                  owner_scope;
    std::string                  lineage_id;
    std::string                  source_generation_id;
    ProgramBundle                bundle;
    ProgramVersion               version;
    ProgramGraphMigrationReceipt receipt;
};

MigrationReceiptFixture make_valid_graph_migration_receipt_fixture() {
    using record_v3_cases::digest;
    const std::string owner       = "gen-owner";
    const std::string source_run  = "source-run";
    const std::string target_run  = "target-run";
    const std::string lineage_id  = program_run_lineage_id(owner, source_run);
    const std::string core_gen_id = digest('5');

    RegistrySnapshotBuilder reg_builder;
    reg_builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "gen-reducer", "1.0.0", digest('6')},
                           EffectMode::Brokered, "attestation:gen", {}, {}},
        [](const json&, const json& incoming) { return json(incoming); });
    const auto registry = std::move(reg_builder).build();

    AdmissionProfileBuilder adm_builder;
    adm_builder.id("gen-profile")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    const auto admission = std::move(adm_builder).build();

    PolicySnapshotBuilder pol_builder;
    pol_builder.id("gen-policy")
        .semantic_version("1.0.0")
        .owner_scope(owner)
        .admission_profile(admission)
        .budget_ceiling(BudgetLimits{1000, 1000, 1000, 1, 1, 20, 1, 1, 1});
    const auto policy = std::move(pol_builder).build();

    const json definition = {
        {"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
        {"nodes", json{{"capture", json{{"type", "gen_node"}}}}}};
    ProgramBundleData bundle_data;
    bundle_data.source_kind                   = SourceKind::CppBuilder;
    bundle_data.source_hash                   = digest('1');
    bundle_data.canonical_program_hash        = digest('2');
    bundle_data.compiler_build_id             = "gen-tests";
    bundle_data.program_schema_version        = 1;
    bundle_data.registry_snapshot_fingerprint = registry.fingerprint();
    bundle_data.module_dependency_merkle_root = digest('3');
    bundle_data.input_contract                = {1, json{{"type", "object"}}};
    bundle_data.output_contract               = {1, json{{"type", "object"}}};
    bundle_data.orchestration_plan            = {
        1,
        json{{"root", "root"},
             {"operations",
              json::array({json{{"id", "root"},
                                {"op", "call_core"},
                                {"source_pointer", "/root"},
                                {"core", "gen_core"}}})}}};
    bundle_data.sealed_core_definitions = {
        {"gen_core", sealed_core_definition_hash(definition), definition}};
    bundle_data.core_plan_identities           = {{"gen_core", core_gen_id}};
    bundle_data.executable_registry_identities = registry.identities();
    bundle_data.declared_budget_requirements   = {
        {"wall_time_ms", 0, 1000},        {"model_tokens", 0, 1000},
        {"monetary_microunits", 0, 1000}, {"max_concurrency", 1, 1},
        {"max_program_operations", 1, 1}, {"max_core_steps", 1, 20},
        {"max_dynamic_compiles", 0, 1},   {"max_child_depth", 0, 1},
        {"max_total_children", 0, 1}};
    ProgramBundle bundle(std::move(bundle_data));
    ProgramVersion version(ProgramVersionData{
        bundle.id(),
        admission,
        policy,
        {},
        owner,
        CoreMaterializationReceipt{
            "gen-tests", registry.fingerprint(), {CorePlanIdentity{"gen_core", core_gen_id}}, {}}});

    const std::string source_gen_id = digest('7');
    const std::string source_thread = program_root_core_thread_id(source_run, core_gen_id);
    json capsule_body               = json::object();
    capsule_body["format"]          = "neograph-graph-migration-capsule";
    capsule_body["storage_schema_version"]    = GraphMigrationCapsule::STORAGE_SCHEMA_VERSION;
    capsule_body["owner_scope"]               = owner;
    capsule_body["lineage_id"]                = lineage_id;
    capsule_body["source_generation"]         = 1u;
    capsule_body["source_generation_id"]      = source_gen_id;
    capsule_body["source_lineage_head_id"]    = digest('8');
    capsule_body["source_run_id"]             = source_run;
    capsule_body["source_program_version_id"] = version.id();
    capsule_body["source_bundle_id"]          = bundle.id();

    json core_cp                          = json::object();
    core_cp["core_name"]                  = "gen_core";
    core_cp["core_generation_id"]         = core_gen_id;
    core_cp["core_thread_id"]             = source_thread;
    core_cp["checkpoint_id"]              = "cp-source";
    core_cp["checkpoint_schema_version"]  = graph::CHECKPOINT_SCHEMA_VERSION;
    capsule_body["core_checkpoint"]       = std::move(core_cp);

    json ch_entry       = json::object();
    ch_entry["value"]   = "captured";
    ch_entry["version"] = 1u;
    json channels       = json::object();
    channels["val"]     = std::move(ch_entry);
    json ch_values      = json::object();
    ch_values["channels"]       = std::move(channels);
    ch_values["global_version"] = 1u;

    json cp                = json::object();
    cp["id"]               = "cp-source";
    cp["thread_id"]        = source_thread;
    cp["channel_values"]   = std::move(ch_values);
    cp["channel_versions"] = nullptr;
    cp["parent_id"]        = "";
    cp["current_node"]     = "capture";
    cp["next_nodes"]       = json::array({"__end__"});
    cp["phase"]            = std::string(graph::to_string(graph::CheckpointPhase::Completed));
    cp["barrier_state"]    = json::object();
    cp["metadata"]         = nullptr;
    cp["step"]             = 1;
    cp["timestamp"]        = 100;
    cp["schema_version"]   = graph::CHECKPOINT_SCHEMA_VERSION;
    capsule_body["checkpoint"] = std::move(cp);

    capsule_body["id"] = neograph::program::detail::sha256_identity(
        "graph-migration-capsule/v1", neograph::detail::canonical_json_bytes(capsule_body));
    const auto capsule =
        GraphMigrationCapsule::parse(neograph::detail::canonical_json_bytes(capsule_body));

    const auto plan                 = MigrationPlan::between(version, bundle, version, bundle);
    const std::string target_thread = program_root_core_thread_id(target_run, core_gen_id);
    CoreCheckpointIdentity target_core_cp{
        "gen_core", core_gen_id, target_thread, "cp-target", graph::CHECKPOINT_SCHEMA_VERSION};
    graph::Checkpoint cloned        = capsule.checkpoint();
    cloned.id                       = "cp-target";
    cloned.thread_id                = target_thread;
    cloned.parent_id                = "cp-source";
    json cloned_meta                = json::object();
    cloned_meta["migrated_from"]    = capsule.id();
    cloned.metadata                 = std::move(cloned_meta);
    cloned.timestamp                = 101;

    ProgramGraphMigrationReceipt receipt(ProgramGraphMigrationReceiptData{
        capsule,
        bundle,
        version,
        bundle,
        version,
        plan.id(),
        2,
        target_run,
        version.id(),
        bundle.id(),
        digest('9'),
        digest('a'),
        digest('b'),
        digest('c'),
        target_core_cp,
        cloned,
        std::nullopt,
    });

    return MigrationReceiptFixture{
        owner, lineage_id, source_gen_id, std::move(bundle), std::move(version), std::move(receipt)};
}

std::string make_generation_json_for_version(const ProgramRunGeneration& v4_gen,
                                             std::uint32_t               version) {
    json body = neograph::detail::parse_json_strict(v4_gen.serialize_canonical());
    json out  = json::object();
    for (const auto& [k, val] : body.items()) {
        if (k == "id") continue;
        if (version < 2 && k == "replacement_receipt") continue;
        if (version < 3 && k == "graph_migration_receipt") continue;
        if (version < 4 && k == "runtime_state_transfer_receipt") continue;
        out[k] = val;
    }
    out["storage_schema_version"] = version;
    out["id"]                     = neograph::program::detail::sha256_identity(
        "program-run-generation/v1", neograph::detail::canonical_json_bytes(out));
    return neograph::detail::canonical_json_bytes(out);
}

}  // namespace

TEST(RecordV3Typed, ProgramRunGenerationMatchesCanonicalParserAcrossVariants) {
    using record_v3_cases::digest;
    std::vector<std::pair<std::string, std::string>> variant_texts;

    const auto [base_gen, base_lineage] = record_v3_cases::generation_and_lineage();
    (void)base_lineage;
    variant_texts.emplace_back("v4_initial", base_gen.serialize_canonical());
    variant_texts.emplace_back("v1_initial", make_generation_json_for_version(base_gen, 1));

    {
        const std::string owner      = "tenant:child-gen";
        const std::string lineage_id = program_run_lineage_id(owner, "root-run");
        ProgramRunGenerationData d;
        d.owner_scope           = owner;
        d.lineage_id            = lineage_id;
        d.generation            = 1;
        d.run_id                = "child-run";
        d.program_version_id    = digest('1');
        d.bundle_id             = digest('2');
        d.initial_run_record_id = digest('3');
        d.initial_journal_head  = digest('4');
        d.created_at_ms         = 0;
        d.child_depth           = 4;
        const auto v4           = ProgramRunGeneration::create(std::move(d));
        variant_texts.emplace_back("v2_child_depth", make_generation_json_for_version(v4, 2));
    }

    {
        const std::string owner       = "tenant-successor";
        const std::string lineage_id  = program_run_lineage_id(owner, "source-run");
        const std::string pred_id     = digest('a');
        const std::string target_run  = "target-run-v3";
        const std::string version_id  = digest('b');
        const std::string bundle_id   = digest('c');
        const std::string run_rec_id  = digest('d');
        const std::string journal_id  = digest('e');
        auto rep_receipt = make_valid_replacement_receipt(owner, lineage_id, pred_id, 2, target_run,
                                                          version_id, bundle_id);
        ProgramRunGenerationData d;
        d.owner_scope               = owner;
        d.lineage_id                = lineage_id;
        d.generation                = 2;
        d.run_id                    = target_run;
        d.program_version_id        = version_id;
        d.bundle_id                 = bundle_id;
        d.initial_run_record_id     = run_rec_id;
        d.initial_journal_head      = journal_id;
        d.predecessor_generation_id = pred_id;
        d.created_at_ms             = 500;
        d.child_depth               = 0;
        d.replacement_receipt       = std::move(rep_receipt);
        const auto v4               = ProgramRunGeneration::create(std::move(d));
        variant_texts.emplace_back("v3_replacement_successor",
                                   make_generation_json_for_version(v4, 3));

        auto transfer_receipt = make_valid_transfer_receipt(owner, lineage_id, pred_id, 2,
                                                            target_run, run_rec_id, journal_id);
        ProgramRunGenerationData d4;
        d4.owner_scope                    = owner;
        d4.lineage_id                     = lineage_id;
        d4.generation                     = 2;
        d4.run_id                         = target_run;
        d4.program_version_id             = version_id;
        d4.bundle_id                      = bundle_id;
        d4.initial_run_record_id          = run_rec_id;
        d4.initial_journal_head           = journal_id;
        d4.predecessor_generation_id      = pred_id;
        d4.created_at_ms                  = 500;
        d4.child_depth                    = 0;
        d4.replacement_receipt            = v4.replacement_receipt();
        d4.runtime_state_transfer_receipt = std::move(transfer_receipt);
        const auto v4_both                = ProgramRunGeneration::create(std::move(d4));
        variant_texts.emplace_back("v4_replacement_and_transfer", v4_both.serialize_canonical());
    }

    {
        auto fixture = make_valid_graph_migration_receipt_fixture();
        ProgramRunGenerationData d;
        d.owner_scope               = fixture.owner_scope;
        d.lineage_id                = fixture.lineage_id;
        d.generation                = 2;
        d.run_id                    = fixture.receipt.target_run_id();
        d.program_version_id        = fixture.version.id();
        d.bundle_id                 = fixture.bundle.id();
        d.initial_run_record_id     = fixture.receipt.target_initial_run_record_id();
        d.initial_journal_head      = fixture.receipt.target_initial_journal_head();
        d.predecessor_generation_id = fixture.source_generation_id;
        d.created_at_ms             = 250;
        d.child_depth               = 0;
        d.graph_migration_receipt   = std::move(fixture.receipt);
        const auto v4_gm            = ProgramRunGeneration::create(std::move(d));
        variant_texts.emplace_back("v4_graph_migration_successor", v4_gm.serialize_canonical());
    }

    for (const auto& [name, text] : variant_texts) {
        const EncodedTree encoded  = encode_tree(text);
        const auto wire_entries    = round_trip_segments(encoded.entries);
        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);

        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramRunGeneration typed_direct =
            decode_typed_run_generation(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramRunGeneration>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        EXPECT_EQ(rebuilt, text) << name;

        neograph::program::detail::reset_record_json_parse_count();
        const ProgramRunGeneration parsed = ProgramRunGeneration::parse(rebuilt);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        expect_run_generation_equal(std::get<ProgramRunGeneration>(typed_var), parsed, name);
        expect_run_generation_equal(typed_direct, parsed, name);
    }
}

TEST(RecordV3Typed, ProgramRunGenerationRefusesInvalidRecordsIdentically) {
    using record_v3_cases::digest;
    const auto [base_gen, base_lineage] = record_v3_cases::generation_and_lineage();
    (void)base_lineage;
    const std::string base = base_gen.serialize_canonical();

    const std::string owner      = "tenant-bad";
    const std::string lineage_id = program_run_lineage_id(owner, "source-run");
    const std::string pred_id    = digest('a');
    const auto valid_rep = make_valid_replacement_receipt(owner, lineage_id, pred_id, 2,
                                                          "target-run", digest('b'), digest('c'));
    const auto valid_transfer = make_valid_transfer_receipt(owner, lineage_id, pred_id, 2,
                                                            "target-run", digest('d'), digest('e'));
    auto gm_fixture = make_valid_graph_migration_receipt_fixture();

    const auto craft_gen = [&](auto&& mutate) {
        return record_v3_cases::crafted(base, std::forward<decltype(mutate)>(mutate));
    };

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"empty_owner_scope", craft_gen([](json& v) { v["owner_scope"] = ""; })},
        {"zero_generation", craft_gen([](json& v) { v["generation"] = 0; })},
        {"gen_one_with_predecessor",
         craft_gen([](json& v) { v["predecessor_generation_id"] = digest('9'); })},
        {"gen_two_without_predecessor", craft_gen([](json& v) { v["generation"] = 2; })},
        {"negative_created_at", craft_gen([](json& v) { v["created_at_ms"] = -1; })},
        {"unbound_replacement_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["replacement_receipt"] =
                 neograph::detail::parse_json_strict(valid_rep.serialize_canonical());
         })},
        {"unbound_graph_migration_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["graph_migration_receipt"]   = neograph::detail::parse_json_strict(
                 gm_fixture.receipt.serialize_canonical());
         })},
        {"multiple_successor_receipts",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["replacement_receipt"] =
                 neograph::detail::parse_json_strict(valid_rep.serialize_canonical());
             v["graph_migration_receipt"] = neograph::detail::parse_json_strict(
                 gm_fixture.receipt.serialize_canonical());
         })},
        {"unbound_transfer_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["runtime_state_transfer_receipt"] =
                 neograph::detail::parse_json_strict(valid_transfer.serialize_canonical());
         })},
        {"malformed_receipt_json_slot",
         craft_gen([](json& v) {
             json fake       = json::object();
             fake["crafted"] = "replacement";
             v["replacement_receipt"] = std::move(fake);
         })},
    };

    for (const auto& [name, bad_text] : bad_records) {
        std::string parse_message;
        try {
            (void)ProgramRunGeneration::parse(bad_text);
            FAIL() << name << ": ProgramRunGeneration::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_run_generation(direct_decoder, encoded.root.segment,
                                              encoded.root.index);
            FAIL() << name << ": decode_typed_run_generation accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramRunGeneration::parse(
            neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramRunGeneration::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_run_generation(other_decoder, other_encoded.root.segment,
                                          other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_run_generation";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on ProgramRunGeneration::parse remain intact.
    EXPECT_THROW((void)ProgramRunGeneration::parse("{broken"), json::parse_error);
    EXPECT_THROW((void)ProgramRunGeneration::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW(
            (void)ProgramRunGeneration::parse(neograph::detail::canonical_json_bytes(extra)),
            std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = 5;
        EXPECT_THROW(
            (void)ProgramRunGeneration::parse(neograph::detail::canonical_json_bytes(bad_ver)),
            std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(base);
        bad_id["id"] = record_v3_cases::digest('0');
        EXPECT_THROW(
            (void)ProgramRunGeneration::parse(neograph::detail::canonical_json_bytes(bad_id)),
            std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramRunGenerationRejectsContainerAndTupleViolations) {
    const auto [gen, initial]      = record_v3_cases::generation_and_lineage();
    (void)initial;
    const std::string base         = gen.serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramRunGeneration::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[3].clear();
        cbor_append_text(slots[3], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_run_id_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[4].clear();
        cbor_append_bytes(slots[4], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_program_version_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[10].clear();
        cbor_append_uint(slots[10],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) +
                             1ull);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange, "u32_overflow_child_depth");
    }
}

TEST(RecordV3Typed, ProgramEventMatchesCanonicalParserAcrossVariants) {
    std::vector<std::pair<std::string, ProgramEvent>> variants = record_v3_cases::events();

    {
        ProgramEvent bare_trace   = variants.front().second;
        bare_trace.id.clear();
        bare_trace.sequence       = 1;
        bare_trace.timestamp_ms   = 0;
        bare_trace.attempt        = 1;
        bare_trace.trace_id.clear();
        variants.emplace_back("empty_trace_zero_timestamp",
                              ProgramEvent::create(std::move(bare_trace)));
    }
    for (const ProgramTerminalStatus status :
         {ProgramTerminalStatus::Interrupted, ProgramTerminalStatus::Cancelled,
          ProgramTerminalStatus::BudgetExhausted, ProgramTerminalStatus::TimedOut,
          ProgramTerminalStatus::Failed, ProgramTerminalStatus::AmbiguousEffect,
          ProgramTerminalStatus::CheckpointIncompatible}) {
        variants.emplace_back(
            "terminal_" + std::string(to_string(status)),
            record_v3_cases::event(ProgramEventKind::Terminal, ProgramTerminalEvent{status}));
    }
    {
        variants.emplace_back(
            "emit_null_value",
            record_v3_cases::event(ProgramEventKind::Emit, ProgramEmitEvent{"emit-null", json()}));
    }

    for (const auto& [name, ev] : variants) {
        const std::string text    = ev.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramEvent typed_direct =
            decode_typed_event(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramEvent>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        neograph::program::detail::reset_record_json_parse_count();
        const ProgramEvent parsed = ProgramEvent::parse(rebuilt);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        expect_event_equal(std::get<ProgramEvent>(typed_var), parsed, name);
        expect_event_equal(typed_direct, parsed, name);
        expect_event_equal(typed_direct, ev, name);
    }
}

TEST(RecordV3Typed, ProgramEventRefusesInvalidRecordsIdentically) {
    const auto all_events = record_v3_cases::events();
    const auto find_event_bytes = [&](std::string_view case_name) -> std::string {
        for (const auto& [n, ev] : all_events) {
            if (n == case_name) {
                return ev.serialize_canonical();
            }
        }
        throw std::runtime_error("missing event case: " + std::string(case_name));
    };

    const std::string started_base    = find_event_bytes("started");
    const std::string op_base         = find_event_bytes("operation_started");
    const std::string node_start_base = find_event_bytes("node_start");
    const std::string routing_base    = find_event_bytes("routing");
    const std::string send_base       = find_event_bytes("send_dispatch");
    const std::string raw_base        = find_event_bytes("raw");
    const std::string emit_base       = find_event_bytes("emit");
    const std::string cp_base         = find_event_bytes("checkpoint_published");
    const std::string term_base       = find_event_bytes("terminal");

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"zero_sequence",
         record_v3_cases::crafted(started_base, [](json& v) { v["sequence"] = 0; })},
        {"negative_timestamp",
         record_v3_cases::crafted(started_base, [](json& v) { v["timestamp_ms"] = -1; })},
        {"zero_attempt",
         record_v3_cases::crafted(started_base, [](json& v) { v["attempt"] = 0; })},
        {"non_token_trace_id",
         record_v3_cases::crafted(started_base, [](json& v) { v["trace_id"] = " bad-trace"; })},
        {"unknown_event_kind",
         record_v3_cases::crafted(started_base, [](json& v) { v["kind"] = "bogus"; })},
        {"started_non_object_payload",
         record_v3_cases::crafted(started_base, [](json& v) { v["payload"] = json::array(); })},
        {"started_unknown_payload_field",
         record_v3_cases::crafted(started_base, [](json& v) { v["payload"]["extra"] = 1; })},
        {"started_negative_node_retries",
         record_v3_cases::crafted(started_base,
                                  [](json& v) { v["payload"]["max_node_retries"] = -1; })},
        {"core_non_object_payload",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"] = json(); })},
        {"core_unknown_event_type",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"]["type"] = "bogus"; })},
        {"node_start_unknown_field",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"]["extra"] = 1; })},
        {"routing_nodes_not_array",
         record_v3_cases::crafted(routing_base, [](json& v) { v["payload"]["nodes"] = "x"; })},
        {"routing_node_not_string",
         record_v3_cases::crafted(routing_base,
                                  [](json& v) { v["payload"]["nodes"] = json::array({1}); })},
        {"send_item_not_object",
         record_v3_cases::crafted(send_base,
                                  [](json& v) { v["payload"]["items"] = json::array({1}); })},
        {"send_item_unknown_field",
         record_v3_cases::crafted(send_base,
                                  [](json& v) { v["payload"]["items"][0]["extra"] = 1; })},
        {"raw_unknown_raw_type",
         record_v3_cases::crafted(raw_base, [](json& v) { v["payload"]["raw_type"] = "bogus"; })},
        {"emit_bad_operation_id",
         record_v3_cases::crafted(emit_base,
                                  [](json& v) { v["payload"]["operation_id"] = " bad-op"; })},
        {"operation_empty_kind",
         record_v3_cases::crafted(op_base, [](json& v) { v["payload"]["operation_kind"] = ""; })},
        {"operation_bad_input_digest",
         record_v3_cases::crafted(op_base,
                                  [](json& v) { v["payload"]["input_digest"] = "not-sha256"; })},
        {"checkpoint_bad_generation_id",
         record_v3_cases::crafted(
             cp_base, [](json& v) { v["payload"]["core_generation_id"] = "not-sha256"; })},
        {"checkpoint_zero_schema_version",
         record_v3_cases::crafted(
             cp_base, [](json& v) { v["payload"]["checkpoint_schema_version"] = 0; })},
        {"terminal_unknown_status",
         record_v3_cases::crafted(term_base, [](json& v) { v["payload"]["status"] = "bogus"; })},
    };

    for (const auto& [name, bad_text] : bad_records) {
        std::string parse_message;
        try {
            (void)ProgramEvent::parse(bad_text);
            FAIL() << name << ": ProgramEvent::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_event(direct_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed_event accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(started_base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramEvent::parse(neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramEvent::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_event(other_decoder, other_encoded.root.segment,
                                 other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_event";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on ProgramEvent::parse remain intact.
    EXPECT_THROW((void)ProgramEvent::parse("{broken"), json::parse_error);
    EXPECT_THROW((void)ProgramEvent::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(started_base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramEvent::parse(neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(started_base);
        bad_ver["storage_schema_version"] = ProgramEvent::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramEvent::parse(neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(started_base);
        bad_id["id"] = record_v3_cases::digest('0');
        EXPECT_THROW((void)ProgramEvent::parse(neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramEventRejectsContainerAndTupleViolations) {
    const std::string base         = record_v3_cases::events().front().second.serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramEvent::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[2].clear();
        cbor_append_text(slots[2], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_run_id_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[3].clear();
        cbor_append_bytes(slots[3], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_program_version_id");
    }
}

TEST(RecordV3Typed, RunInvocationMatchesCanonicalParserAcrossVariants) {
    using record_v3_cases::digest;
    std::vector<std::pair<std::string, RunInvocation>> variants;
    variants.emplace_back("bare_top_level", record_v3_cases::invocation());
    variants.emplace_back("with_artifact", record_v3_cases::invocation_with_artifact());

    {
        RunInvocation child             = record_v3_cases::invocation();
        child.parent_run_id             = "parent-run-9";
        child.budget.max_node_retries   = 4;
        child.input                     = json();
        child.message_sequence          = 42;
        variants.emplace_back("child_with_node_retries_null_input", std::move(child));
    }

    {
        RunInvocation activated       = record_v3_cases::invocation_with_artifact();
        activated.selected_activation = ProgramActivation::create(
            ProgramActivationData{activated.owner_scope, activated.program_version_id, 3,
                                  digest('p')});
        variants.emplace_back("with_selected_activation_and_artifact", std::move(activated));
    }

    for (const auto& [name, inv] : variants) {
        const std::string text    = inv.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const RunInvocation typed_direct =
            decode_typed_run_invocation(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<RunInvocation>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        neograph::program::detail::reset_record_json_parse_count();
        const RunInvocation parsed = RunInvocation::parse(rebuilt);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        expect_run_invocation_equal(std::get<RunInvocation>(typed_var), parsed, name);
        expect_run_invocation_equal(typed_direct, parsed, name);
        expect_run_invocation_equal(typed_direct, inv, name);
    }
}

TEST(RecordV3Typed, RunInvocationRefusesInvalidRecordsIdentically) {
    using record_v3_cases::digest;
    const RunInvocation valid_inv = record_v3_cases::invocation_with_artifact();
    const std::string base        = valid_inv.serialize_canonical();
    const ProgramActivation valid_act = ProgramActivation::create(
        ProgramActivationData{valid_inv.owner_scope, valid_inv.program_version_id, 2, digest('p')});
    const json valid_act_json = neograph::detail::parse_json_strict(valid_act.serialize_canonical());

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"unsupported_protocol_revision",
         record_v3_cases::crafted(base, [](json& v) { v["protocol_revision"] = 2; })},
        {"zero_protocol_revision",
         record_v3_cases::crafted(base, [](json& v) { v["protocol_revision"] = 0; })},
        {"zero_message_sequence",
         record_v3_cases::crafted(base, [](json& v) { v["message_sequence"] = 0; })},
        {"activation_owner_mismatch",
         record_v3_cases::crafted(base, [&](json& v) {
             const auto wrong_owner_act = ProgramActivation::create(
                 ProgramActivationData{"other-owner", valid_inv.program_version_id, 1, digest('p')});
             v["selected_activation"] =
                 neograph::detail::parse_json_strict(wrong_owner_act.serialize_canonical());
         })},
        {"activation_version_mismatch",
         record_v3_cases::crafted(base, [&](json& v) {
             const auto wrong_ver_act = ProgramActivation::create(
                 ProgramActivationData{valid_inv.owner_scope, digest('z'), 1, digest('p')});
             v["selected_activation"] =
                 neograph::detail::parse_json_strict(wrong_ver_act.serialize_canonical());
         })},
        {"activation_with_parent_run",
         record_v3_cases::crafted(base, [&](json& v) {
             v["parent_run_id"]       = "parent-1";
             v["selected_activation"] = valid_act_json;
         })},
        {"activation_not_object",
         record_v3_cases::crafted(base, [](json& v) { v["selected_activation"] = 123; })},
        {"activation_unknown_field",
         record_v3_cases::crafted(base, [](json& v) {
             json fake                = json::object();
             fake["crafted"]          = "activation";
             v["selected_activation"] = std::move(fake);
         })},
        {"activation_wrong_format",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["format"]        = "neograph-program-other";
             v["selected_activation"] = std::move(bad_act);
         })},
        {"activation_wrong_schema_version",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act                              = valid_act_json;
             bad_act["storage_schema_version"]         = 2;
             v["selected_activation"]                  = std::move(bad_act);
         })},
        {"activation_zero_generation",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["generation"]    = 0;
             v["selected_activation"] = std::move(bad_act);
         })},
        {"activation_tampered_id",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["id"]            = digest('0');
             v["selected_activation"] = std::move(bad_act);
         })},
    };

    for (const auto& [name, bad_text] : bad_records) {
        std::string parse_message;
        try {
            (void)RunInvocation::parse(bad_text);
            FAIL() << name << ": RunInvocation::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
            EXPECT_TRUE(parse_message.starts_with("Invalid stored RunInvocation JSON: "))
                << name << ": " << parse_message;
        }

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_run_invocation(direct_decoder, encoded.root.segment,
                                              encoded.root.index);
            FAIL() << name << ": decode_typed_run_invocation accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same wrapped format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)RunInvocation::parse(neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from RunInvocation::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_run_invocation(other_decoder, other_encoded.root.segment,
                                          other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_run_invocation";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on RunInvocation::parse preserve its invalid_argument wrapper.
    EXPECT_THROW((void)RunInvocation::parse("{broken"), std::invalid_argument);
    EXPECT_THROW((void)RunInvocation::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)RunInvocation::parse(neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = RunInvocation::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)RunInvocation::parse(neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(base);
        bad_id["id"] = digest('0');
        EXPECT_THROW((void)RunInvocation::parse(neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, RunInvocationRejectsContainerAndTupleViolations) {
    const std::string base         = record_v3_cases::invocation_with_artifact().serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = RunInvocation::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        auto slots          = split_tuple(valid_entry.tuple);
        auto artifact_slots = split_tuple(slots[11]);
        artifact_slots.pop_back();
        slots[11]      = join_tuple(artifact_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_artifact_struct");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[1].clear();
        cbor_append_text(slots[1], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_owner_scope_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[0].clear();
        cbor_append_uint(slots[0],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) +
                             1ull);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange,
                    "u32_overflow_protocol_revision");
    }
}

namespace {

ProgramPendingInput make_result_pending_input(std::string core_interrupt_id = {}) {
    ProgramPendingInputData data;
    data.operation_id         = "root";
    data.call_id              = "call:1";
    data.kind                 = ProgramPendingInputKind::Input;
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"prompt", "approve?"}};
    data.expires_at_unix_ms   = 50000;
    data.core_node            = "approval_node";
    data.core_interrupt_value = json{{"question", "approve?"}};
    data.state                = ProgramPendingState::Awaiting;
    data.core_interrupt_id    = std::move(core_interrupt_id);
    return ProgramPendingInput(std::move(data));
}

ProgramPendingEffect make_result_ambiguous_effect(std::string core_interrupt_id = {}) {
    ProgramPendingEffectData data;
    data.operation_id         = "root";
    data.call_id              = "call:2";
    data.effect_id            = "effect:2";
    data.result_schema        = json{{"type", "object"}};
    data.payload              = json{{"charge", 42}};
    data.expires_at_unix_ms   = 60000;
    data.effect_mode          = EffectMode::Brokered;
    data.idempotency          = ProgramEffectIdempotency::NonIdempotent;
    data.core_node            = "effect_node";
    data.core_interrupt_value = json{{"effect", "charge"}};
    data.state                = ProgramPendingState::Ambiguous;
    data.reconciliation       = ProgramEffectReconciliation::None;
    data.core_interrupt_id    = std::move(core_interrupt_id);
    return ProgramPendingEffect(std::move(data));
}

}  // namespace

TEST(RecordV3Typed, ProgramResultMatchesCanonicalParserAcrossVariants) {
    using record_v3_cases::digest;

    const auto pending_in_v1 = make_result_pending_input();
    const auto pending_in_v2 = make_result_pending_input("intr-1");
    const auto ambig_eff     = make_result_ambiguous_effect("intr-2");

    ProgramResultData interrupted_v1;
    interrupted_v1.status             = ProgramTerminalStatus::Interrupted;
    interrupted_v1.run_id             = "run-int-1";
    interrupted_v1.program_version_id = digest('1');
    interrupted_v1.bundle_id          = digest('2');
    interrupted_v1.operation_id       = "root";
    interrupted_v1.attempt            = 1;
    interrupted_v1.remaining_budget   = record_v3_cases::run_budget();
    interrupted_v1.interrupt          = ProgramInterrupt{
        pending_in_v1.core_node(), pending_in_v1.core_interrupt_value(), pending_in_v1, std::nullopt};

    ProgramResultData interrupted_v2  = interrupted_v1;
    interrupted_v2.run_id             = "run-int-2";
    interrupted_v2.remaining_budget.max_node_retries = 4;
    interrupted_v2.interrupt          = ProgramInterrupt{
        pending_in_v2.core_node(), pending_in_v2.core_interrupt_value(), pending_in_v2, std::nullopt};

    ProgramResultData ambiguous_data;
    ambiguous_data.status             = ProgramTerminalStatus::AmbiguousEffect;
    ambiguous_data.run_id             = "run-ambig";
    ambiguous_data.program_version_id = digest('3');
    ambiguous_data.bundle_id          = digest('4');
    ambiguous_data.operation_id       = "root";
    ambiguous_data.attempt            = 2;
    ambiguous_data.remaining_budget   = record_v3_cases::run_budget();
    ambiguous_data.interrupt          = ProgramInterrupt{
        ambig_eff.core_node(), ambig_eff.core_interrupt_value(), std::nullopt, ambig_eff};

    sp::Failure sp_fail{};
    sp_fail.error.safe_message = "upstream 503";
    const auto portable_outcome = std::make_shared<const sp::Outcome>(std::move(sp_fail));

    ProgramResultData portable_fail_data;
    portable_fail_data.status             = ProgramTerminalStatus::Failed;
    portable_fail_data.run_id             = "run-provider-fail";
    portable_fail_data.program_version_id = digest('5');
    portable_fail_data.bundle_id          = digest('6');
    portable_fail_data.operation_id       = "root";
    portable_fail_data.attempt            = 1;
    portable_fail_data.remaining_budget   = record_v3_cases::run_budget();
    portable_fail_data.failure            = ProgramFailure{
        "P_PROVIDER_FAIL", "provider failed", "root.child", "llm_node", 2,
        json{{"extra", "note"}}, portable_outcome, {}};
    const ProgramResult portable_fail_res = ProgramResult::create(std::move(portable_fail_data));

    // Unresolved native-archive provider failure: accepted by parse(text) and typed decode,
    // rejected by ProgramResult::create (Decision 4).
    const std::string native_archive_fail_bytes = record_v3_cases::crafted(
        portable_fail_res.serialize_canonical(), [&](json& v) {
            v["failure"]["witness"]["provider_outcome"]["native_archive_reference"] = digest('9');
        });
    {
        ProgramResultData rejected_by_create;
        rejected_by_create.status             = ProgramTerminalStatus::Failed;
        rejected_by_create.run_id             = "run-provider-fail";
        rejected_by_create.program_version_id = digest('5');
        rejected_by_create.bundle_id          = digest('6');
        rejected_by_create.operation_id       = "root";
        rejected_by_create.attempt            = 1;
        rejected_by_create.remaining_budget   = record_v3_cases::run_budget();
        rejected_by_create.failure            = ProgramFailure{
            "P_PROVIDER_FAIL", "provider failed", "root.child", "llm_node", 2,
            neograph::detail::parse_json_strict(native_archive_fail_bytes)["failure"]["witness"]};
        EXPECT_THROW((void)ProgramResult::create(std::move(rejected_by_create)),
                     std::invalid_argument);
    }

    sp::Usage sp_usage;
    sp_usage.input_total  = sp::Count{30, sp::Evidence::Reported};
    sp_usage.output_total = sp::Count{20, sp::Evidence::Reported};
    sp_usage.total        = sp::Count{50, sp::Evidence::Reported};
    sp_usage.stage        = sp::UsageStage::Final;
    sp_usage.quality      = sp::UsageQuality::Consistent;

    neograph::UsageAccumulator::AuthoritySnapshot auth;
    auth.charged          = 50;
    auth.reserved         = 10;
    auth.provider_effects = {"eff-a", "eff-b"};
    auth.reports          = sp_usage;
    auth.has_report       = true;

    ProgramMonetaryRecord mon_reported;
    mon_reported.call_id             = "slot-1";
    mon_reported.operation_id        = "root";
    mon_reported.node                = "llm_node";
    mon_reported.origin              = "https://openrouter.ai";
    mon_reported.model               = "openai/gpt-5";
    mon_reported.evidence            = ProgramMonetaryEvidence::Reported;
    mon_reported.microunits          = 120;
    mon_reported.reserved_microunits = 200;
    mon_reported.basis               = "provider_reported";
    mon_reported.served_by           = "OpenAI";

    ProgramMonetaryRecord mon_estimated;
    mon_estimated.call_id             = "slot-2";
    mon_estimated.operation_id        = "root";
    mon_estimated.node                = "llm_node";
    mon_estimated.origin              = "https://api.openai.com";
    mon_estimated.model               = "gpt-5";
    mon_estimated.evidence            = ProgramMonetaryEvidence::Estimated;
    mon_estimated.microunits          = 80;
    mon_estimated.reserved_microunits = 100;
    mon_estimated.basis               = "list_rates";
    mon_estimated.catalog_version     = "sp-model-catalogue/1";
    mon_estimated.catalog_digest      = digest('7');
    mon_estimated.conservative        = true;
    mon_estimated.pricing             = json{{"entry", "openai:gpt-5"}};
    mon_estimated.billed_tier         = "fast";

    ProgramResultData rich_data;
    rich_data.status                    = ProgramTerminalStatus::BudgetExhausted;
    rich_data.run_id                    = "run-rich";
    rich_data.program_version_id        = digest('a');
    rich_data.bundle_id                 = digest('b');
    rich_data.operation_id              = "root";
    rich_data.attempt                   = 3;
    rich_data.output                    = json{{"partial", json::array({1, "two", true})}};
    rich_data.usage                     = ProgramUsage{500, 60, 200, 4, 8, 2, 3};
    rich_data.remaining_budget          = RunBudget{500, 40, 100, 2, 6, 12, 1, 1, 2, 5};
    rich_data.checkpoint                = CoreCheckpointIdentity{
        "main", digest('c'), program_root_core_thread_id("run-rich", digest('c')), "cp-7", 1};
    rich_data.execution_trace           = {"node_a", "llm_node"};
    rich_data.provider_budget_authority = auth;
    rich_data.monetary_records          = {mon_reported, mon_estimated};

    const std::vector<std::pair<std::string, std::string>> variants = {
        {"completed", record_v3_cases::relation_child_result("child-1").serialize_canonical()},
        {"cancelled", record_v3_cases::result_cancelled().serialize_canonical()},
        {"node_retries", record_v3_cases::result_with_node_retries().serialize_canonical()},
        {"interrupted_v1", ProgramResult::create(std::move(interrupted_v1)).serialize_canonical()},
        {"interrupted_v2", ProgramResult::create(std::move(interrupted_v2)).serialize_canonical()},
        {"ambiguous", ProgramResult::create(std::move(ambiguous_data)).serialize_canonical()},
        {"portable_provider_failure", portable_fail_res.serialize_canonical()},
        {"native_archive_provider_failure", native_archive_fail_bytes},
        {"rich_authority_monetary", ProgramResult::create(std::move(rich_data)).serialize_canonical()},
    };

    const FormatEntry* fmt = find_format(kResultFormat);
    ASSERT_NE(fmt, nullptr);
    EXPECT_TRUE(is_typed_format_code(fmt->code));

    for (const auto& [name, canonical] : variants) {
        neograph::program::detail::reset_record_json_parse_count();
        const ProgramResult parsed = ProgramResult::parse(canonical);
        EXPECT_GT(neograph::program::detail::record_json_parse_count(), 0u) << name;

        const EncodedTree encoded = encode_tree(canonical);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed =
            decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
        ASSERT_TRUE(std::holds_alternative<ProgramResult>(typed)) << name;
        expect_result_equal(std::get<ProgramResult>(typed), parsed, name + "/variant");

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const ProgramResult direct =
            decode_typed_result(direct_decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
        expect_result_equal(direct, parsed, name + "/direct");
    }
}

TEST(RecordV3Typed, ProgramResultRefusesInvalidRecordsIdentically) {
    using record_v3_cases::crafted;
    using record_v3_cases::digest;

    const std::string base = record_v3_cases::relation_child_result("child-1").serialize_canonical();
    const auto pending_in  = make_result_pending_input();

    ProgramResultData int_data;
    int_data.status             = ProgramTerminalStatus::Interrupted;
    int_data.run_id             = "run-int";
    int_data.program_version_id = digest('1');
    int_data.bundle_id          = digest('2');
    int_data.operation_id       = "root";
    int_data.attempt            = 1;
    int_data.remaining_budget   = record_v3_cases::run_budget();
    int_data.interrupt          = ProgramInterrupt{
        pending_in.core_node(), pending_in.core_interrupt_value(), pending_in, std::nullopt};
    const std::string int_base = ProgramResult::create(std::move(int_data)).serialize_canonical();

    sp::Usage sp_usage;
    const json encoded_empty_usage = neograph::provider_codec::encode_usage(sp_usage);

    std::vector<std::pair<std::string, std::string>> bad_records = {
        {"unknown_status",
         crafted(base, [](json& v) { v["status"] = "not_a_terminal_status"; })},
        {"zero_attempt",
         crafted(base, [](json& v) { v["attempt"] = 0; })},
        {"zero_checkpoint_schema_version",
         crafted(base, [](json& v) { v["checkpoint"]["checkpoint_schema_version"] = 0; })},
        {"interrupt_not_object",
         crafted(int_base, [](json& v) { v["interrupt"] = "not-an-object"; })},
        {"interrupt_unknown_member",
         crafted(int_base, [](json& v) { v["interrupt"]["extra"] = 1; })},
        {"interrupt_bad_pending_input",
         crafted(int_base, [](json& v) { v["interrupt"]["pending_input"]["format"] = "wrong"; })},
        {"interrupt_bad_pending_effect",
         crafted(int_base, [](json& v) {
             v["interrupt"]["pending_input"]  = nullptr;
             v["interrupt"]["pending_effect"] = json{{"format", "wrong"}};
         })},
        {"interrupt_projection_mismatch",
         crafted(int_base, [](json& v) { v["interrupt"]["core_node"] = "other_node"; })},
        {"completed_with_interrupt",
         crafted(int_base, [](json& v) { v["status"] = "completed"; })},
        {"interrupted_without_pending",
         crafted(int_base, [](json& v) { v["interrupt"]["pending_input"] = nullptr; })},
        {"ambiguous_with_pending_input",
         crafted(int_base, [](json& v) { v["status"] = "ambiguous_effect"; })},
        {"failure_operation_id_mismatch",
         crafted(record_v3_cases::result_cancelled().serialize_canonical(),
                 [](json& v) { v["failure"]["operation_id"] = "other_op"; })},
        {"authority_committed_mismatch",
         crafted(base, [&](json& v) {
             v["provider_budget_authority"] = json{{"charged", 5},
                                                   {"reserved", 2},
                                                   {"provider_effects", json::array({"eff-1"})},
                                                   {"reports", encoded_empty_usage},
                                                   {"has_report", false}};
         })},
        {"authority_unsorted_effects",
         crafted(base, [&](json& v) {
             v["usage"]["model_tokens"]     = 7;
             v["provider_budget_authority"] = json{{"charged", 5},
                                                   {"reserved", 2},
                                                   {"provider_effects", json::array({"b", "a"})},
                                                   {"reports", encoded_empty_usage},
                                                   {"has_report", false}};
         })},
        {"empty_monetary_records",
         crafted(base, [](json& v) { v["monetary_records"] = json::array(); })},
        {"invalid_monetary_record",
         crafted(base, [](json& v) {
             v["monetary_records"] = json::array({json{{"crafted", "bad"}}});
         })},
        {"non_canonical_zero_node_retries",
         crafted(base, [](json& v) { v["usage"]["node_retries"] = 0; })},
    };

    for (const auto& [name, bad_text] : bad_records) {
        std::string parse_message;
        try {
            (void)ProgramResult::parse(bad_text);
            FAIL() << name << ": ProgramResult::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_result(direct_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed_result accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramResult::parse(neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramResult::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_result(other_decoder, other_encoded.root.segment,
                                  other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_result";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level refusals on ProgramResult::parse remain intact.
    EXPECT_THROW((void)ProgramResult::parse("{broken"), std::invalid_argument);
    EXPECT_THROW((void)ProgramResult::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramResult::parse(neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(base);
        bad_ver["storage_schema_version"] = ProgramResult::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramResult::parse(neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(base);
        bad_id["id"] = digest('0');
        EXPECT_THROW((void)ProgramResult::parse(neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramResultRejectsContainerAndTupleViolations) {
    const std::string base         = record_v3_cases::result_cancelled().serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramResult::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        auto slots       = split_tuple(valid_entry.tuple);
        auto usage_slots = split_tuple(slots[7]);
        usage_slots.pop_back();
        slots[7]       = join_tuple(usage_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_usage_struct");
    }
    {
        auto slots         = split_tuple(valid_entry.tuple);
        auto failure_slots = split_tuple(slots[11]);
        failure_slots.pop_back();
        slots[11]      = join_tuple(failure_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_failure_struct");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[1].clear();
        cbor_append_text(slots[1], "");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadToken, "empty_run_id_token");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[2].clear();
        cbor_append_bytes(slots[2], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_program_version_id");
    }
    {
        auto slots         = split_tuple(valid_entry.tuple);
        auto failure_slots = split_tuple(slots[11]);
        failure_slots[4].clear();
        cbor_append_uint(failure_slots[4],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) +
                             1ull);
        slots[11]      = join_tuple(failure_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange,
                    "u32_overflow_failure_attempts");
    }
}

namespace {

std::vector<std::pair<std::string, ProgramJavaScriptCommandJournalEntry>>
command_journal_entry_variants() {
    using record_v3_cases::digest;
    std::vector<std::pair<std::string, ProgramJavaScriptCommandJournalEntry>> out;

    out.emplace_back("v1_pending_fixture", record_v3_cases::command_entry(1, false));
    out.emplace_back("v1_completed_fixture", record_v3_cases::command_entry(2, true));
    out.emplace_back("v2_settled_fixture", record_v3_cases::command_settled_entry());
    out.emplace_back("v3_await_starts_fixture", record_v3_cases::command_await_entry());

    const auto bundle = digest('b');

    out.emplace_back(
        "v1_spawn_with_effect_identity",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            1, bundle, 1,
            JavaScriptCommand::spawn("entry.js:10:1", "worker", json{{"task", "index"}}),
            digest('e'), std::nullopt, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_await_no_timeout_completed",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            2, bundle, 2,
            JavaScriptCommand::await(
                "entry.js:12:1",
                JavaScriptCommand::call_core("entry.js:12:9", "summarize", json{{"doc", 7}}), 0),
            std::nullopt, json{{"status", "completed"}, {"value", 42}}, std::nullopt,
            std::nullopt}));

    out.emplace_back(
        "v1_await_with_timeout_pending",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            3, bundle, 3,
            JavaScriptCommand::await(
                "entry.js:14:1",
                JavaScriptCommand::spawn("entry.js:14:9", "sub", json::object()), 2500),
            digest('f'), std::nullopt, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_join_quorum_completed",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            4, bundle, 4,
            JavaScriptCommand::join(
                "entry.js:20:1", "quorum",
                {JavaScriptCommand::call_core("entry.js:21:1", "a", json::object()),
                 JavaScriptCommand::call_core("entry.js:22:1", "b", json::object()),
                 JavaScriptCommand::spawn("entry.js:23:1", "c", json{{"k", true}})},
                2, 2, "collect"),
            std::nullopt, json::array({json{{"ok", 1}}, json{{"ok", 2}}}), std::nullopt,
            std::nullopt}));

    out.emplace_back(
        "v1_emit_completed",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            5, bundle, 5,
            JavaScriptCommand::emit("entry.js:30:1", json{{"metric", "tokens"}, {"count", 9}}),
            std::nullopt, json{{"emitted", true}}, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_checkpoint_completed",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            6, bundle, 6,
            JavaScriptCommand::checkpoint("entry.js:32:1", json{{"step", "mid"}}),
            std::nullopt, json{{"saved", true}}, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_cancel_scope_no_reason",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            7, bundle, 7, JavaScriptCommand::cancel_scope("entry.js:34:1", "scope-1"),
            std::nullopt, std::nullopt, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_cancel_scope_with_reason",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            8, bundle, 8,
            JavaScriptCommand::cancel_scope("entry.js:35:1", "scope-2", "deadline exceeded"),
            std::nullopt, json{{"cancelled", true}}, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v1_host_capability",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            9, bundle, 9,
            JavaScriptCommand::host_capability("entry.js:40:1", 7,
                                               json{{"query", "abc"}, {"limit", 5}}),
            digest('9'), std::nullopt, std::nullopt, std::nullopt}));

    out.emplace_back(
        "v3_join_both_settled_and_await_starts",
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            10, bundle, 10,
            JavaScriptCommand::join(
                "entry.js:50:1", "race",
                {JavaScriptCommand::await(
                     "entry.js:51:1",
                     JavaScriptCommand::call_core("entry.js:51:9", "fast", json::object()), 500),
                 JavaScriptCommand::await(
                     "entry.js:52:1",
                     JavaScriptCommand::call_core("entry.js:52:9", "slow", json::object()), 5000)},
                0, 2, "fail_fast"),
            digest('a'), std::nullopt,
            json{{"op-fast", json{{"status", "completed"}, {"output", "done"}}}},
            json{{"op-fast", 0}, {"op-slow", 1700000000123ull}}}));

    return out;
}

std::vector<std::pair<std::string, ProgramJournalRecord>> journal_record_variants() {
    using record_v3_cases::digest;
    const auto first = record_v3_cases::first_journal();
    std::vector<std::pair<std::string, ProgramJournalRecord>> out;
    out.emplace_back("v1_first", first);
    out.emplace_back("v1_checkpoint_retries", record_v3_cases::second_journal(first));
    out.emplace_back("v2_taken_over", record_v3_cases::journal_v2(first));

    RunBudget reserved{10, 5, 0, 1, 1, 2, 0, 0, 0};
    reserved.max_node_retries = 3;
    out.emplace_back(
        "v2_checkpoint_reservation",
        ProgramJournalRecord::create(
            {first.id, "run-golden", digest('a'), digest('b'), 2,
             {"root", ContinuationState::Running, 1, 2}, record_v3_cases::run_budget(), reserved,
             CoreCheckpointIdentity{"main", digest('c'), "core-thread", "checkpoint-2", 1}, 20}));
    return out;
}

}  // namespace

TEST(RecordV3Typed, CommandJournalEntryMatchesCanonicalParserAcrossVariants) {
    const auto variants = command_journal_entry_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, entry] : variants) {
        const std::string text    = entry.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramJavaScriptCommandJournalEntry typed_direct =
            decode_typed_command_journal_entry(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramJavaScriptCommandJournalEntry>(typed_var))
            << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        const ProgramJavaScriptCommandJournalEntry parsed =
            ProgramJavaScriptCommandJournalEntry::parse(rebuilt);

        expect_command_journal_entry_equal(
            std::get<ProgramJavaScriptCommandJournalEntry>(typed_var), parsed, name);
        expect_command_journal_entry_equal(typed_direct, parsed, name);
        expect_command_journal_entry_equal(typed_direct, entry, name);
    }

    // Pending and completed entries for the same command share coordinate_id across typed decode.
    const auto pending_entry   = record_v3_cases::command_entry(1, false);
    const auto completed_entry = record_v3_cases::command_entry(2, true);
    const EncodedTree enc_pending   = encode_tree(pending_entry.serialize_canonical());
    const EncodedTree enc_completed = encode_tree(completed_entry.serialize_canonical());
    TransactionDecoder dec_pending   = make_decoder(enc_pending.scopes, enc_pending.entries, enc_pending.peers);
    TransactionDecoder dec_completed = make_decoder(enc_completed.scopes, enc_completed.entries, enc_completed.peers);
    const auto typed_pending = decode_typed_command_journal_entry(
        dec_pending, enc_pending.root.segment, enc_pending.root.index);
    const auto typed_completed = decode_typed_command_journal_entry(
        dec_completed, enc_completed.root.segment, enc_completed.root.index);
    EXPECT_EQ(typed_pending.coordinate_id(), typed_completed.coordinate_id());
    EXPECT_NE(typed_pending.id(), typed_completed.id());
    EXPECT_TRUE(typed_pending.pending());
    EXPECT_FALSE(typed_pending.completed());
    EXPECT_FALSE(typed_completed.pending());
    EXPECT_TRUE(typed_completed.completed());
}

TEST(RecordV3Typed, CommandJournalEntryRefusesInvalidRecordsIdentically) {
    using record_v3_cases::crafted;
    using record_v3_cases::digest;

    const std::string v1_base = record_v3_cases::command_entry(1, false).serialize_canonical();
    const std::string v2_base = record_v3_cases::command_settled_entry().serialize_canonical();
    const std::string v3_base = record_v3_cases::command_await_entry().serialize_canonical();
    const std::string await_base =
        ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
            1, digest('b'), 1,
            JavaScriptCommand::await(
                "await.js:1:1",
                JavaScriptCommand::call_core("await.js:1:9", "step", json::object()), 1000),
            std::nullopt, std::nullopt, std::nullopt, std::nullopt})
            .serialize_canonical();

    json deep_cmd = JavaScriptCommand::call_core("deep.js:1:1", "leaf", json::object()).to_json();
    for (std::size_t i = 0; i < JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH; ++i) {
        deep_cmd = json{{"protocol_version", JAVASCRIPT_COMMAND_PROTOCOL_VERSION},
                        {"kind", "await"},
                        {"import_slot", JAVASCRIPT_IMPORT_SLOT_AWAIT},
                        {"source_site", "deep.js:2:1"},
                        {"arguments", json{{"command", std::move(deep_cmd)}}}};
    }

    json many_members = json::array();
    const json leaf_member =
        JavaScriptCommand::call_core("wide.js:1:1", "leaf", json::object()).to_json();
    for (std::size_t i = 0; i < JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS; ++i) {
        many_members.push_back(leaf_member);
    }

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"settled_with_terminal_result",
         crafted(v2_base, [](json& v) { v["terminal_result"] = json{{"crafted", "result"}}; })},
        {"v3_settled_and_await_with_terminal_result",
         crafted(v3_base, [](json& v) {
             v["settled_members"] = json{{"root.join.0", json{{"status", "completed"}}}};
             v["terminal_result"] = json{{"crafted", "result"}};
         })},
        {"zero_sequence", crafted(v1_base, [](json& v) { v["sequence"] = 0; })},
        {"zero_command_ordinal", crafted(v1_base, [](json& v) { v["command_ordinal"] = 0; })},
        {"settled_members_non_join",
         crafted(v2_base, [&](json& v) {
             v["command"] =
                 JavaScriptCommand::call_core("main.js:1:1", "step", json::object()).to_json();
         })},
        {"settled_members_empty_object",
         crafted(v2_base, [](json& v) { v["settled_members"] = json::object(); })},
        {"settled_members_array",
         crafted(v2_base, [](json& v) { v["settled_members"] = json::array({1}); })},
        {"settled_members_null",
         crafted(v2_base, [](json& v) { v["settled_members"] = nullptr; })},
        {"await_starts_with_terminal_result",
         crafted(v3_base, [](json& v) { v["terminal_result"] = json{{"done", true}}; })},
        {"await_starts_empty_object",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json::object(); })},
        {"await_starts_array",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json::array({1}); })},
        {"await_starts_null",
         crafted(v3_base, [](json& v) { v["await_started_at"] = nullptr; })},
        {"await_starts_empty_operation_id",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json{{"", 100}}; })},
        {"await_starts_negative_ms",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json{{"op-1", -1}}; })},
        {"await_starts_float_ms",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json{{"op-1", 1.5}}; })},
        {"await_starts_string_ms",
         crafted(v3_base, [](json& v) { v["await_started_at"] = json{{"op-1", "now"}}; })},
        {"cmd_bad_protocol_version",
         crafted(v1_base, [](json& v) { v["command"]["protocol_version"] = 2; })},
        {"cmd_empty_kind",
         crafted(v1_base, [](json& v) { v["command"]["kind"] = ""; })},
        {"cmd_unknown_kind",
         crafted(v1_base, [](json& v) { v["command"]["kind"] = "unknown_cmd"; })},
        {"cmd_wrong_import_slot",
         crafted(v1_base, [](json& v) { v["command"]["import_slot"] = 99; })},
        {"cmd_host_capability_missing_input",
         crafted(v1_base, [](json& v) {
             v["command"]["kind"]        = "host_capability";
             v["command"]["import_slot"] = 7;
             v["command"]["arguments"]   = json::object();
         })},
        {"cmd_unsupported_join_failure_policy",
         crafted(v2_base, [](json& v) { v["command"]["arguments"]["failure_policy"] = "drain"; })},
        {"cmd_empty_source_site",
         crafted(v1_base, [](json& v) { v["command"]["source_site"] = ""; })},
        {"cmd_control_char_source_site",
         crafted(v1_base, [](json& v) { v["command"]["source_site"] = "bad\nsite"; })},
        {"cmd_non_object_arguments",
         crafted(v1_base, [](json& v) { v["command"]["arguments"] = json::array(); })},
        {"cmd_unknown_argument_field",
         crafted(v1_base, [](json& v) { v["command"]["arguments"]["extra"] = 1; })},
        {"cmd_forged_nested_await_command",
         crafted(await_base, [](json& v) {
             v["command"]["arguments"]["command"]["import_slot"] = 99;
         })},
        {"cmd_non_canonical_await_zero_timeout",
         crafted(await_base, [](json& v) { v["command"]["arguments"]["timeout_ms"] = 0; })},
        {"cmd_exceeds_structured_depth",
         crafted(v1_base, [&](json& v) { v["command"] = deep_cmd; })},
        {"cmd_exceeds_aggregate_members",
         crafted(v1_base, [&](json& v) {
             v["command"] = json{{"protocol_version", JAVASCRIPT_COMMAND_PROTOCOL_VERSION},
                                 {"kind", "join"},
                                 {"import_slot", JAVASCRIPT_IMPORT_SLOT_JOIN},
                                 {"source_site", "wide.js:2:1"},
                                 {"arguments", json{{"mode", "all"}, {"members", many_members}}}};
         })},
    };

    for (const auto& [name, bad_text] : bad_records) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramJavaScriptCommandJournalEntry::parse(bad_text);
            FAIL() << name << ": ProgramJavaScriptCommandJournalEntry::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_command_journal_entry(direct_decoder, encoded.root.segment,
                                                     encoded.root.index);
            FAIL() << name << ": decode_typed_command_journal_entry accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // Direct typed decode of a different format throws the same format error as parse(text).
    json wrong_format_doc      = neograph::detail::parse_json_strict(v1_base);
    wrong_format_doc["format"] = "neograph-program-module-link";
    std::string expected_format_err;
    try {
        (void)ProgramJavaScriptCommandJournalEntry::parse(
            neograph::detail::canonical_json_bytes(wrong_format_doc));
        FAIL() << "expected format error from ProgramJavaScriptCommandJournalEntry::parse";
    } catch (const std::invalid_argument& err) {
        expected_format_err = err.what();
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_command_journal_entry(other_decoder, other_encoded.root.segment,
                                                 other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_command_journal_entry";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), expected_format_err);
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // JSON-level and constructor refusals remain intact.
    EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse("{broken"), json::parse_error);
    EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(v1_base);
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver                      = neograph::detail::parse_json_strict(v1_base);
        bad_ver["storage_schema_version"] = 0;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
        bad_ver["storage_schema_version"] =
            ProgramJavaScriptCommandJournalEntry::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json v2_with_starts                      = neograph::detail::parse_json_strict(v3_base);
        v2_with_starts["storage_schema_version"] = 2;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(v2_with_starts)),
                     std::invalid_argument);

        json v3_without_starts                      = neograph::detail::parse_json_strict(v1_base);
        v3_without_starts["storage_schema_version"] = 3;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(v3_without_starts)),
                     std::invalid_argument);

        json v1_with_settled                      = neograph::detail::parse_json_strict(v2_base);
        v1_with_settled["storage_schema_version"] = 1;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(v1_with_settled)),
                     std::invalid_argument);

        json v2_without_settled                      = neograph::detail::parse_json_strict(v1_base);
        v2_without_settled["storage_schema_version"] = 2;
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(v2_without_settled)),
                     std::invalid_argument);
    }
    {
        json bad_id  = neograph::detail::parse_json_strict(v1_base);
        bad_id["id"] = digest('0');
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
        bad_id.erase("id");
        EXPECT_THROW((void)ProgramJavaScriptCommandJournalEntry::parse(
                         neograph::detail::canonical_json_bytes(bad_id)),
                     std::invalid_argument);
    }
    {
        EXPECT_THROW(
            (void)ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
                1, "not-a-digest", 1,
                JavaScriptCommand::call_core("main.js:1:1", "step", json::object()), std::nullopt,
                std::nullopt, std::nullopt, std::nullopt}),
            std::invalid_argument);
        EXPECT_THROW(
            (void)ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
                1, digest('1'), 1,
                JavaScriptCommand::call_core("main.js:1:1", "step", json::object()),
                std::string("not-a-digest"), std::nullopt, std::nullopt, std::nullopt}),
            std::invalid_argument);
    }
}

TEST(RecordV3Typed, CommandJournalEntryRejectsContainerAndTupleViolations) {
    const std::string base         = record_v3_cases::command_await_entry().serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e = valid_entry;
        e.storage_schema_version =
            ProgramJavaScriptCommandJournalEntry::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_high");
    }
    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = 0;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_zero");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_outer_tuple");
    }
    {
        auto slots     = split_tuple(valid_entry.tuple);
        auto cmd_slots = split_tuple(slots[3]);
        cmd_slots.pop_back();
        slots[3]       = join_tuple(cmd_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_command_struct");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[1].clear();
        cbor_append_bytes(slots[1], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_bundle_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[4].clear();
        cbor_append_bytes(slots[4], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_effect_identity");
    }
    {
        auto slots     = split_tuple(valid_entry.tuple);
        auto cmd_slots = split_tuple(slots[3]);
        cmd_slots[0].clear();
        cbor_append_uint(cmd_slots[0],
                         static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) +
                             1ull);
        slots[3]       = join_tuple(cmd_slots);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::IntegerOutOfRange,
                    "u32_overflow_protocol_version");
    }
}

namespace {

std::vector<std::pair<std::string, std::string>> journal_bad_records() {
    using record_v3_cases::crafted;
    using record_v3_cases::digest;
    const auto first = record_v3_cases::first_journal();
    const std::string v1_first  = first.serialize_canonical();
    const std::string v1_second = record_v3_cases::second_journal(first).serialize_canonical();
    const std::string v2_base   = record_v3_cases::journal_v2(first).serialize_canonical();

    return {
        {"zero_sequence", crafted(v1_first, [](json& v) { v["sequence"] = 0; })},
        {"first_with_previous",
         crafted(v1_first, [&](json& v) { v["previous_id"] = digest('c'); })},
        {"first_not_running",
         crafted(v1_first, [](json& v) { v["continuation"]["state"] = "completed"; })},
        {"unknown_state",
         crafted(v1_first, [](json& v) { v["continuation"]["state"] = "paused"; })},
        {"zero_attempt",
         crafted(v1_second, [](json& v) { v["continuation"]["attempt"] = 0; })},
        {"non_root_operation",
         crafted(v1_second, [](json& v) { v["continuation"]["operation_id"] = "child"; })},
        {"zero_fence", crafted(v2_base, [](json& v) { v["continuation"]["fence"] = 0; })},
        {"v2_fence_one", crafted(v2_base, [](json& v) { v["continuation"]["fence"] = 1; })},
        {"completed_without_checkpoint",
         crafted(v1_second, [](json& v) {
             v["continuation"]["state"] = "completed";
             v["core_checkpoint"]       = nullptr;
         })},
        {"interrupted_without_checkpoint",
         crafted(v1_second, [](json& v) {
             v["continuation"]["state"] = "interrupted";
             v["core_checkpoint"]       = nullptr;
         })},
        {"completed_with_reservation",
         crafted(v1_second, [](json& v) {
             v["continuation"]["state"]        = "completed";
             v["inflight_reservation"]["wall_time_ms"] = 1;
         })},
        {"negative_timestamp",
         crafted(v1_second, [](json& v) { v["timestamp_ms"] = -1; })},
        {"checkpoint_zero_version",
         crafted(v1_second,
                 [](json& v) { v["core_checkpoint"]["checkpoint_schema_version"] = 0; })},
    };
}

}  // namespace

TEST(RecordV3Typed, ProgramJournalRecordMatchesCanonicalParserAcrossVariants) {
    const auto variants = journal_record_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, record] : variants) {
        const std::string text    = record.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramJournalRecord typed_direct =
            decode_typed_journal_record(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramJournalRecord>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        const ProgramJournalRecord parsed = ProgramJournalRecord::parse(rebuilt);

        expect_journal_record_equal(std::get<ProgramJournalRecord>(typed_var), parsed, name);
        expect_journal_record_equal(typed_direct, parsed, name);
        expect_journal_record_equal(typed_direct, record, name);
    }
}

TEST(RecordV3Typed, ProgramJournalRecordParserRejectsInvalidStoredText) {
    for (const auto& [name, bad_text] : journal_bad_records()) {
        EXPECT_THROW((void)ProgramJournalRecord::parse(bad_text), std::invalid_argument)
            << name;
    }
}

TEST(RecordV3Typed, ProgramJournalRecordRefusesInvalidRecordsIdentically) {
    for (const auto& [name, bad_text] : journal_bad_records()) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramJournalRecord::parse(bad_text);
            FAIL() << name << ": ProgramJournalRecord::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 1u) << name;

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_journal_record(direct_decoder, encoded.root.segment,
                                              encoded.root.index);
            FAIL() << name << ": decode_typed_journal_record accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    // A record of another format is refused with the same message by both entry points.
    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_journal_record(other_decoder, other_encoded.root.segment,
                                          other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_journal_record";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), "Stored ProgramJournalRecord has unknown format");
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    // The JSON-level refusals keep their behaviour.
    EXPECT_THROW((void)ProgramJournalRecord::parse("{broken"), std::invalid_argument);
    EXPECT_THROW((void)ProgramJournalRecord::parse("[]"), std::invalid_argument);
    {
        json extra          = neograph::detail::parse_json_strict(
            record_v3_cases::first_journal().serialize_canonical());
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver = neograph::detail::parse_json_strict(
            record_v3_cases::first_journal().serialize_canonical());
        bad_ver["storage_schema_version"] = 0;
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
        bad_ver["storage_schema_version"] = ProgramJournalRecord::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json without_id = neograph::detail::parse_json_strict(
            record_v3_cases::first_journal().serialize_canonical());
        without_id.erase("id");
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(without_id)),
                     std::invalid_argument);
        without_id["id"] = 1;
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(without_id)),
                     std::invalid_argument);
    }
    {
        // A version-1 continuation has no fence slot; the codec refuses the extra member.
        json fenced = neograph::detail::parse_json_strict(
            record_v3_cases::first_journal().serialize_canonical());
        fenced["continuation"]["fence"] = 1;
        EXPECT_THROW((void)ProgramJournalRecord::parse(
                         neograph::detail::canonical_json_bytes(fenced)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramJournalRecordRejectsContainerAndTupleViolations) {
    const std::string base =
        record_v3_cases::journal_v2(record_v3_cases::first_journal()).serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramJournalRecord::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_high");
    }
    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = 0;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_zero");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_outer_tuple");
    }
    {
        auto slots     = split_tuple(valid_entry.tuple);
        auto structure = split_tuple(slots[5]);
        structure.pop_back();
        slots[5]       = join_tuple(structure);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch,
                    "short_continuation");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[0].clear();
        cbor_append_bytes(slots[0], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_previous_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[3].clear();
        cbor_append_bytes(slots[3], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_bundle_id");
    }
}

namespace {

std::vector<std::pair<std::string, ProgramChildRelation>> child_relation_variants() {
    using record_v3_cases::relation_child;
    using record_v3_cases::relation_child_grant;
    using record_v3_cases::relation_child_result;
    using record_v3_cases::relation_completed;
    using record_v3_cases::relation_open;
    using record_v3_cases::relation_replaced;

    std::vector<std::pair<std::string, ProgramChildRelation>> out;
    out.emplace_back("open", relation_open());
    out.emplace_back("completed", relation_completed(2));
    out.emplace_back("replaced", relation_replaced());

    {
        auto child            = relation_child("child-1", ProgramChildState::Completed);
        child.terminal_result = record_v3_cases::result_with_node_retries();
        out.emplace_back("completed_with_retries",
                         ProgramChildRelation::create(
                             {"owner-a", "run-1", 2, std::move(child), 2}));
    }
    {
        auto child = relation_child("child-1", ProgramChildState::Cancelled);
        child.terminal_result =
            relation_child_result("child-1", ProgramTerminalStatus::Cancelled);
        out.emplace_back("cancelled",
                         ProgramChildRelation::create(
                             {"owner-a", "run-1", 3, std::move(child), 1}));
    }
    {
        RunBudget grant        = relation_child_grant();
        grant.max_node_retries = 4;
        auto child = relation_child("child-1", ProgramChildState::Failed, grant);
        child.terminal_result =
            relation_child_result("child-1-r2", ProgramTerminalStatus::Failed);
        child.terminal_generation = 2;
        out.emplace_back("failed_successor",
                         ProgramChildRelation::create(
                             {"owner-b", "run-1", 4, std::move(child), 2}));
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> child_relation_bad_records() {
    using record_v3_cases::crafted;
    using record_v3_cases::relation_child_result;
    using record_v3_cases::relation_completed;
    using record_v3_cases::relation_open;
    using record_v3_cases::relation_replaced;

    const std::string open_base      = relation_open().serialize_canonical();
    const std::string completed_base = relation_completed(2).serialize_canonical();
    const std::string replaced_base  = relation_replaced().serialize_canonical();
    const json        cancelled_result = json::parse(
        relation_child_result("child-1", ProgramTerminalStatus::Cancelled).serialize_canonical());

    return {
        {"empty_owner_scope", crafted(open_base, [](json& v) { v["owner_scope"] = ""; })},
        {"zero_row_version", crafted(open_base, [](json& v) { v["row_version"] = 0; })},
        {"child_names_parent",
         crafted(open_base, [](json& v) { v["child"]["child_run_id"] = "run-1"; })},
        {"invocation_wrong_parent",
         crafted(open_base,
                 [](json& v) { v["child"]["invocation"]["parent_run_id"] = "run-2"; })},
        {"invocation_zero_depth",
         crafted(open_base, [](json& v) { v["child"]["invocation"].erase("child_depth"); })},
        {"empty_link_receipt",
         crafted(open_base, [](json& v) { v["child"]["link_receipt"] = ""; })},
        {"unknown_state", crafted(open_base, [](json& v) { v["child"]["state"] = "paused"; })},
        {"publishing_with_result",
         crafted(completed_base, [](json& v) { v["child"]["state"] = "publishing"; })},
        {"completed_without_result",
         crafted(open_base, [](json& v) { v["child"]["state"] = "completed"; })},
        {"generation_without_result",
         crafted(open_base, [](json& v) { v["child"]["terminal_generation"] = 2; })},
        {"completed_with_cancelled_result",
         crafted(completed_base,
                 [&](json& v) { v["child"]["terminal_result"] = cancelled_result; })},
        {"dispatched_with_completed_result",
         crafted(completed_base, [](json& v) { v["child"]["state"] = "dispatched"; })},
        {"replaced_result_needs_generation",
         crafted(replaced_base, [](json& v) { v["child"]["terminal_generation"] = 0; })},
    };
}

}  // namespace

TEST(RecordV3Typed, ProgramChildRelationMatchesCanonicalParserAcrossVariants) {
    const auto variants = child_relation_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, relation] : variants) {
        const std::string text    = relation.serialize_canonical();
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramChildRelation typed_direct =
            decode_typed_child_relation(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramChildRelation>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        const ProgramChildRelation parsed = ProgramChildRelation::parse(rebuilt);

        expect_child_relation_equal(std::get<ProgramChildRelation>(typed_var), parsed, name);
        expect_child_relation_equal(typed_direct, parsed, name);
        expect_child_relation_equal(typed_direct, relation, name);
    }
}

TEST(RecordV3Typed, ProgramChildRelationParserRejectsInvalidStoredText) {
    for (const auto& [name, bad_text] : child_relation_bad_records()) {
        EXPECT_THROW((void)ProgramChildRelation::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, ProgramChildRelationRefusesInvalidRecordsIdentically) {
    for (const auto& [name, bad_text] : child_relation_bad_records()) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramChildRelation::parse(bad_text);
            FAIL() << name << ": ProgramChildRelation::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_GT(neograph::program::detail::record_json_parse_count(), 0u) << name;

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_child_relation(direct_decoder, encoded.root.segment,
                                              encoded.root.index);
            FAIL() << name << ": decode_typed_child_relation accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_child_relation(other_decoder, other_encoded.root.segment,
                                          other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_child_relation";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), "Stored ProgramChildRelation has unknown format");
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    EXPECT_THROW((void)ProgramChildRelation::parse("{broken"), std::invalid_argument);
    EXPECT_THROW((void)ProgramChildRelation::parse("[]"), std::invalid_argument);
    {
        json extra = neograph::detail::parse_json_strict(
            record_v3_cases::relation_open().serialize_canonical());
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver = neograph::detail::parse_json_strict(
            record_v3_cases::relation_open().serialize_canonical());
        bad_ver["storage_schema_version"] = 0;
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
        bad_ver["storage_schema_version"] = ProgramChildRelation::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json without_id = neograph::detail::parse_json_strict(
            record_v3_cases::relation_open().serialize_canonical());
        without_id.erase("id");
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(without_id)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramChildRelationRejectsContainerAndTupleViolations) {
    const std::string base = record_v3_cases::relation_completed(2).serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramChildRelation::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_high");
    }
    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = 0;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_zero");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_outer_tuple");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto child = split_tuple(slots[4]);
        child.pop_back();
        slots[4]       = join_tuple(child);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_child_struct");
    }
    {
        auto slots       = split_tuple(valid_entry.tuple);
        auto child       = split_tuple(slots[4]);
        auto invocation  = split_tuple(child[3]);
        invocation.pop_back();
        child[3]       = join_tuple(invocation);
        slots[4]       = join_tuple(child);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch,
                    "short_invocation_struct");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto child = split_tuple(slots[4]);
        child[1].clear();
        cbor_append_bytes(child[1], "short");
        slots[4]       = join_tuple(child);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_link_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto child = split_tuple(slots[4]);
        auto ref   = split_tuple(child[5]);
        ref[2].clear();
        cbor_append_bytes(ref[2], "short");
        child[5]       = join_tuple(ref);
        slots[4]       = join_tuple(child);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadReference, "short_reference_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        auto child = split_tuple(slots[4]);
        auto ref   = split_tuple(child[5]);
        ref[2].clear();
        cbor_append_bytes(ref[2], std::string(32, 'z'));
        child[5]       = join_tuple(ref);
        slots[4]       = join_tuple(child);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::MissingReference, "missing_reference");
    }
}

namespace {

std::string run_record_terminal_text() {
    using record_v3_cases::digest;
    const auto first = record_v3_cases::first_journal();

    ProgramResultData result;
    result.status             = ProgramTerminalStatus::Completed;
    result.run_id             = "run-golden";
    result.program_version_id = digest('a');
    result.bundle_id          = digest('b');
    result.operation_id       = "root";
    result.attempt            = 1;
    result.remaining_budget   = record_v3_cases::run_budget();

    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = "run-golden";
    data.program_version_id  = digest('a');
    data.bundle_id           = digest('b');
    data.binding_fingerprint = digest('3');
    data.invocation          = record_v3_cases::invocation();
    data.continuation        = ProgramContinuation{"root", ContinuationState::Completed, 1};
    data.remaining_budget    = record_v3_cases::run_budget();
    data.journal_head        = first.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 20;
    data.terminal_result     = ProgramResult::create(std::move(result));
    return ProgramRunRecord::create(std::move(data)).serialize_canonical();
}

std::vector<std::pair<std::string, std::string>> run_record_variants() {
    const auto first = record_v3_cases::first_journal();
    const auto j_v2  = record_v3_cases::journal_v2(first);

    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("v2", record_v3_cases::run_record_v2_bytes());
    out.emplace_back("v3", record_v3_cases::run_record(first).serialize_canonical());
    out.emplace_back("v3_children", record_v3_cases::run_record_with_children());
    out.emplace_back("v3_checkpointed",
                     record_v3_cases::run_record_checkpointed().serialize_canonical());
    out.emplace_back("v4", record_v3_cases::run_record_v4().serialize_canonical());
    out.emplace_back("v5", record_v3_cases::run_record_v5(false).serialize_canonical());
    out.emplace_back("v5_logical", record_v3_cases::run_record_v5(true).serialize_canonical());
    out.emplace_back("v6", record_v3_cases::run_record_v6(false).serialize_canonical());
    out.emplace_back("v6_full", record_v3_cases::run_record_v6(true).serialize_canonical());
    out.emplace_back("v7", record_v3_cases::run_record_v7(j_v2, false).serialize_canonical());
    out.emplace_back("v7_full", record_v3_cases::run_record_v7(j_v2, true).serialize_canonical());
    out.emplace_back("completed_terminal", run_record_terminal_text());
    return out;
}

std::vector<std::pair<std::string, std::string>> run_record_bad_records() {
    using record_v3_cases::crafted;
    using record_v3_cases::digest;

    const auto first = record_v3_cases::first_journal();
    const auto j_v2  = record_v3_cases::journal_v2(first);

    const std::string v3       = record_v3_cases::run_record(first).serialize_canonical();
    const std::string v7       = record_v3_cases::run_record_v7(j_v2, false).serialize_canonical();
    const std::string children = record_v3_cases::run_record_with_children();
    const std::string terminal = run_record_terminal_text();

    auto foreign_invocation        = record_v3_cases::invocation();
    foreign_invocation.owner_scope = "owner-other";
    const json wrong_invocation = json::parse(foreign_invocation.serialize_canonical());
    const json foreign_result   = json::parse(
        record_v3_cases::relation_child_result("other-run").serialize_canonical());

    return {
        {"empty_owner_scope", crafted(v3, [](json& v) { v["owner_scope"] = ""; })},
        {"zero_attempt", crafted(v3, [](json& v) { v["continuation"]["attempt"] = 0; })},
        {"zero_fence", crafted(v7, [](json& v) { v["continuation"]["fence"] = 0; })},
        {"fence_one", crafted(v7, [](json& v) { v["continuation"]["fence"] = 1; })},
        {"root_with_depth", crafted(v3, [](json& v) { v["child_depth"] = 1; })},
        {"timestamps", crafted(v3, [](json& v) { v["updated_at_ms"] = 5; })},
        {"invocation_identity",
         crafted(v3, [&](json& v) { v["invocation"] = wrong_invocation; })},
        {"terminal_without_result",
         crafted(v3, [](json& v) { v["continuation"]["state"] = "completed"; })},
        {"legacy_child_generation",
         crafted(children,
                 [](json& v) { v["children"][0]["terminal_generation"] = 2; })},
        {"duplicate_children",
         crafted(children, [](json& v) {
             json child = v["children"][0];
             v["children"].push_back(child);
         })},
        {"child_names_run",
         crafted(children, [](json& v) { v["children"][0]["child_run_id"] = "run-golden"; })},
        {"child_depth_binding",
         crafted(children,
                 [](json& v) { v["children"][0]["invocation"]["child_depth"] = 2; })},
        {"terminal_not_binding",
         crafted(terminal, [&](json& v) { v["terminal_result"] = foreign_result; })},
    };
}

}  // namespace

TEST(RecordV3Typed, ProgramRunRecordMatchesCanonicalParserAcrossVariants) {
    const auto variants = run_record_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, text] : variants) {
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const ProgramRunRecord typed_direct =
            decode_typed_run_record(decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        ASSERT_TRUE(std::holds_alternative<ProgramRunRecord>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        EXPECT_EQ(rebuilt, text) << name;
        const ProgramRunRecord parsed = ProgramRunRecord::parse(rebuilt);

        expect_run_record_equal(std::get<ProgramRunRecord>(typed_var), parsed, name);
        expect_run_record_equal(typed_direct, parsed, name);
    }
}

TEST(RecordV3Typed, ProgramRunRecordParserRejectsInvalidStoredText) {
    for (const auto& [name, bad_text] : run_record_bad_records()) {
        EXPECT_THROW((void)ProgramRunRecord::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, ProgramRunRecordRefusesInvalidRecordsIdentically) {
    for (const auto& [name, bad_text] : run_record_bad_records()) {
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramRunRecord::parse(bad_text);
            FAIL() << name << ": ProgramRunRecord::parse accepted invalid record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_GT(neograph::program::detail::record_json_parse_count(), 0u) << name;

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_run_record(direct_decoder, encoded.root.segment,
                                          encoded.root.index);
            FAIL() << name << ": decode_typed_run_record accepted invalid record";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u) << name;
    }

    const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
    const EncodedTree other_encoded  = encode_tree(other_text);
    TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
    neograph::program::detail::reset_record_json_parse_count();
    try {
        (void)decode_typed_run_record(other_decoder, other_encoded.root.segment,
                                      other_encoded.root.index);
        FAIL() << "expected format error from decode_typed_run_record";
    } catch (const std::invalid_argument& err) {
        EXPECT_EQ(std::string(err.what()), "Stored ProgramRunRecord has unknown format");
    }
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);

    EXPECT_THROW((void)ProgramRunRecord::parse("{broken"), std::invalid_argument);
    EXPECT_THROW((void)ProgramRunRecord::parse("[]"), std::invalid_argument);
    {
        json extra = neograph::detail::parse_json_strict(
            record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical());
        extra["unexpected"] = 1;
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(extra)),
                     std::invalid_argument);
    }
    {
        json bad_ver = neograph::detail::parse_json_strict(
            record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical());
        bad_ver["storage_schema_version"] = 0;
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
        bad_ver["storage_schema_version"] = ProgramRunRecord::STORAGE_SCHEMA_VERSION + 1;
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(bad_ver)),
                     std::invalid_argument);
    }
    {
        json without_id = neograph::detail::parse_json_strict(
            record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical());
        without_id.erase("id");
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(without_id)),
                     std::invalid_argument);
    }
    {
        // A version below 4 has no logical_run_id slot; the codec refuses the extra member.
        json legacy = neograph::detail::parse_json_strict(
            record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical());
        legacy["logical_run_id"] = "run-logical-0";
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(legacy)),
                     std::invalid_argument);
    }
}

TEST(RecordV3Typed, ProgramRunRecordRejectsContainerAndTupleViolations) {
    const auto j_v2 = record_v3_cases::journal_v2(record_v3_cases::first_journal());
    const std::string base = record_v3_cases::run_record_v7(j_v2, true).serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries                                      = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder                        = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error([&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                        code, label);
    };

    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramRunRecord::STORAGE_SCHEMA_VERSION + 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_high");
    }
    {
        SegmentEntry e           = valid_entry;
        e.storage_schema_version = ProgramRunRecord::MIN_STORAGE_SCHEMA_VERSION - 1;
        run_mutated(std::move(e), RecordV3ErrorCode::UnknownTable, "unknown_table_low");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id       = std::nullopt;
        run_mutated(std::move(e), RecordV3ErrorCode::BadOwnId, "missing_own_id");
    }
    {
        SegmentEntry e = valid_entry;
        e.own_id->front() ^= static_cast<char>(0x01);
        run_mutated(std::move(e), RecordV3ErrorCode::IdMismatch, "tampered_own_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots.pop_back();
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_outer_tuple");
    }
    {
        auto slots        = split_tuple(valid_entry.tuple);
        auto continuation = split_tuple(slots[7]);
        continuation.pop_back();
        slots[7]       = join_tuple(continuation);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch,
                    "short_continuation");
    }
    {
        auto slots   = split_tuple(valid_entry.tuple);
        auto budget  = split_tuple(slots[8]);
        budget.pop_back();
        slots[8]       = join_tuple(budget);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_budget");
    }
    {
        auto slots      = split_tuple(valid_entry.tuple);
        auto checkpoint = split_tuple(slots[9]);
        checkpoint.pop_back();
        slots[9]       = join_tuple(checkpoint);
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::TupleLengthMismatch, "short_checkpoint");
    }
    {
        SegmentEntry e = valid_entry;
        cbor_append_uint(e.tuple, 0);
        run_mutated(std::move(e), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[3].clear();
        cbor_append_bytes(slots[3], "short");
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::BadDigest, "short_bundle_id");
    }
    {
        auto slots = split_tuple(valid_entry.tuple);
        slots[5].clear();
        cbor_append_bytes(slots[5], std::string(32, 'z'));
        SegmentEntry e = valid_entry;
        e.tuple        = join_tuple(slots);
        run_mutated(std::move(e), RecordV3ErrorCode::MissingReference, "missing_invocation");
    }
    {
        const std::string with_children = record_v3_cases::run_record_with_children();
        const EncodedTree child_encoded = encode_tree(with_children);
        SegmentEntry e =
            child_encoded.entries[child_encoded.root.segment][child_encoded.root.index];
        auto slots = split_tuple(e.tuple);
        auto kids  = split_tuple(slots[24]);
        auto child = split_tuple(kids[0]);
        child.pop_back();
        kids[0] = join_tuple(child);
        slots[24] = join_tuple(kids);
        e.tuple   = join_tuple(slots);
        auto entries = child_encoded.entries;
        entries[child_encoded.root.segment][child_encoded.root.index] = std::move(e);
        TransactionDecoder decoder = make_decoder(child_encoded.scopes, entries, child_encoded.peers);
        expect_v3_error(
            [&] {
                (void)decode_typed(decoder, child_encoded.root.segment, child_encoded.root.index);
            },
            RecordV3ErrorCode::TupleLengthMismatch, "short_child_struct");
    }
}

void expect_publication_equal(const ProgramTransitionPublication& actual,
                              const ProgramTransitionPublication& expected,
                              std::string_view                     label) {
    EXPECT_EQ(actual.serialize_canonical(), expected.serialize_canonical()) << label;
    expect_run_record_equal(actual.run_record, expected.run_record, label);
    expect_journal_record_equal(actual.journal_record, expected.journal_record, label);

    ASSERT_EQ(actual.events.size(), expected.events.size()) << label;
    for (std::size_t i = 0; i < actual.events.size(); ++i) {
        expect_event_equal(actual.events[i], expected.events[i], label);
    }

    ASSERT_EQ(actual.effects.size(), expected.effects.size()) << label;
    for (std::size_t i = 0; i < actual.effects.size(); ++i) {
        EXPECT_EQ(actual.effects[i].id(), expected.effects[i].id()) << label;
        EXPECT_EQ(actual.effects[i].sequence(), expected.effects[i].sequence()) << label;
        EXPECT_EQ(actual.effects[i].effect(), expected.effects[i].effect()) << label;
        EXPECT_EQ(actual.effects[i].serialize_canonical(),
                  expected.effects[i].serialize_canonical())
            << label;
    }

    ASSERT_EQ(actual.commands.size(), expected.commands.size()) << label;
    for (std::size_t i = 0; i < actual.commands.size(); ++i) {
        expect_command_journal_entry_equal(actual.commands[i], expected.commands[i], label);
    }

    ASSERT_EQ(actual.migration_plan.has_value(), expected.migration_plan.has_value()) << label;
    if (actual.migration_plan.has_value()) {
        const MigrationPlan& plan          = *actual.migration_plan;
        const MigrationPlan& expected_plan = *expected.migration_plan;
        EXPECT_EQ(plan.id(), expected_plan.id()) << label;
        EXPECT_EQ(plan.serialize_canonical(), expected_plan.serialize_canonical()) << label;
        EXPECT_EQ(plan.source_version_id(), expected_plan.source_version_id()) << label;
        EXPECT_EQ(plan.target_version_id(), expected_plan.target_version_id()) << label;
        EXPECT_EQ(plan.owner_scope(), expected_plan.owner_scope()) << label;
        EXPECT_EQ(plan.compatibility(), expected_plan.compatibility()) << label;
        EXPECT_EQ(plan.blockers(), expected_plan.blockers()) << label;
        EXPECT_EQ(plan.diagnostics(), expected_plan.diagnostics()) << label;
        EXPECT_EQ(plan.mappings(), expected_plan.mappings()) << label;
        EXPECT_EQ(plan.is_compatible(), expected_plan.is_compatible()) << label;
    }

    ASSERT_EQ(actual.run_generation.has_value(), expected.run_generation.has_value()) << label;
    if (actual.run_generation.has_value()) {
        expect_run_generation_equal(*actual.run_generation, *expected.run_generation, label);
    }

    ASSERT_EQ(actual.run_lineage.has_value(), expected.run_lineage.has_value()) << label;
    if (actual.run_lineage.has_value()) {
        expect_run_lineage_equal(*actual.run_lineage, *expected.run_lineage, label);
    }

    ASSERT_EQ(actual.fork_source_lineage.has_value(),
              expected.fork_source_lineage.has_value())
        << label;
    if (actual.fork_source_lineage.has_value()) {
        expect_run_lineage_equal(*actual.fork_source_lineage, *expected.fork_source_lineage,
                                 label);
    }

    ASSERT_EQ(actual.context_publication.has_value(), expected.context_publication.has_value())
        << label;
    if (actual.context_publication.has_value()) {
        const ProgramContextPublication& context          = *actual.context_publication;
        const ProgramContextPublication& expected_context = *expected.context_publication;
        EXPECT_EQ(context.epoch.id(), expected_context.epoch.id()) << label;
        EXPECT_EQ(context.epoch.serialize_canonical(), expected_context.epoch.serialize_canonical())
            << label;
        EXPECT_EQ(context.assembly_receipt.id(), expected_context.assembly_receipt.id()) << label;
        EXPECT_EQ(context.assembly_receipt.serialize_canonical(),
                  expected_context.assembly_receipt.serialize_canonical())
            << label;
        ASSERT_EQ(context.artifacts.size(), expected_context.artifacts.size()) << label;
        for (std::size_t i = 0; i < context.artifacts.size(); ++i) {
            EXPECT_EQ(context.artifacts[i].id(), expected_context.artifacts[i].id()) << label;
            EXPECT_EQ(context.artifacts[i].serialize_canonical(),
                      expected_context.artifacts[i].serialize_canonical())
                << label;
        }
    }

    ASSERT_EQ(actual.hook_outbox_entries.size(), expected.hook_outbox_entries.size()) << label;
    for (std::size_t i = 0; i < actual.hook_outbox_entries.size(); ++i) {
        EXPECT_EQ(actual.hook_outbox_entries[i].id(),
                  expected.hook_outbox_entries[i].id())
            << label;
        EXPECT_EQ(actual.hook_outbox_entries[i].serialize_canonical(),
                  expected.hook_outbox_entries[i].serialize_canonical())
            << label;
    }

    ASSERT_EQ(actual.child_synthesis_records.size(), expected.child_synthesis_records.size())
        << label;
    for (std::size_t i = 0; i < actual.child_synthesis_records.size(); ++i) {
        const ProgramChildSynthesisRecord& record          = actual.child_synthesis_records[i];
        const ProgramChildSynthesisRecord& expected_record = expected.child_synthesis_records[i];
        const ProgramChildSynthesisRecordData& data          = record.data();
        const ProgramChildSynthesisRecordData& expected_data = expected_record.data();
        EXPECT_EQ(record.id(), expected_record.id()) << label;
        EXPECT_EQ(record.serialize_canonical(), expected_record.serialize_canonical()) << label;
        EXPECT_EQ(data.proposal.id(), expected_data.proposal.id()) << label;
        EXPECT_EQ(data.proposal.serialize_canonical(),
                  expected_data.proposal.serialize_canonical())
            << label;
        EXPECT_EQ(data.grant.id(), expected_data.grant.id()) << label;
        EXPECT_EQ(data.grant.serialize_canonical(), expected_data.grant.serialize_canonical())
            << label;
        EXPECT_EQ(data.reservation.id(), expected_data.reservation.id()) << label;
        EXPECT_EQ(data.reservation.serialize_canonical(),
                  expected_data.reservation.serialize_canonical())
            << label;
        EXPECT_EQ(data.parent.version.id(), expected_data.parent.version.id()) << label;
        EXPECT_EQ(data.parent.version.serialize_canonical(),
                  expected_data.parent.version.serialize_canonical())
            << label;
        expect_run_record_equal(data.parent.run, expected_data.parent.run, label);
        expect_run_lineage_equal(data.parent.lineage, expected_data.parent.lineage, label);
        expect_run_generation_equal(data.parent.generation, expected_data.parent.generation,
                                    label);
        EXPECT_EQ(data.parent.committed_descendants,
                  expected_data.parent.committed_descendants)
            << label;
        EXPECT_EQ(data.binding_name, expected_data.binding_name) << label;
        EXPECT_EQ(data.revision, expected_data.revision) << label;
        EXPECT_EQ(data.previous_id, expected_data.previous_id) << label;
        EXPECT_EQ(data.state, expected_data.state) << label;
        expect_json_equal(data.artifacts, expected_data.artifacts, label);
        EXPECT_EQ(data.error_code, expected_data.error_code) << label;
    }

    ASSERT_EQ(actual.recorded_replay_source.has_value(),
              expected.recorded_replay_source.has_value())
        << label;
    if (actual.recorded_replay_source.has_value()) {
        const ProgramRecordedReplaySource& source          = *actual.recorded_replay_source;
        const ProgramRecordedReplaySource& expected_source = *expected.recorded_replay_source;
        EXPECT_EQ(source.run_id, expected_source.run_id) << label;
        EXPECT_EQ(source.run_record_id, expected_source.run_record_id) << label;
        EXPECT_EQ(source.journal_head, expected_source.journal_head) << label;
        EXPECT_EQ(source.lineage_head_id, expected_source.lineage_head_id) << label;
    }

    ASSERT_EQ(actual.recorded_replay_source_lineage.has_value(),
              expected.recorded_replay_source_lineage.has_value())
        << label;
    if (actual.recorded_replay_source_lineage.has_value()) {
        expect_run_lineage_equal(*actual.recorded_replay_source_lineage,
                                 *expected.recorded_replay_source_lineage, label);
    }

    ASSERT_EQ(actual.child_relations.has_value(), expected.child_relations.has_value()) << label;
    if (actual.child_relations.has_value()) {
        const ProgramChildRelationPart& part          = *actual.child_relations;
        const ProgramChildRelationPart& expected_part = *expected.child_relations;
        EXPECT_EQ(part.expected_epoch, expected_part.expected_epoch) << label;
        ASSERT_EQ(part.spawn.has_value(), expected_part.spawn.has_value()) << label;
        if (part.spawn.has_value()) {
            EXPECT_EQ(part.spawn->parent_run_id, expected_part.spawn->parent_run_id) << label;
            EXPECT_EQ(part.spawn->parent_fence, expected_part.spawn->parent_fence) << label;
            expect_child_record_equal(part.spawn->child, expected_part.spawn->child, label);
        }
        ASSERT_EQ(part.completion.has_value(), expected_part.completion.has_value()) << label;
        if (part.completion.has_value()) {
            EXPECT_EQ(part.completion->parent_run_id,
                      expected_part.completion->parent_run_id)
                << label;
            EXPECT_EQ(part.completion->child_fence, expected_part.completion->child_fence)
                << label;
            EXPECT_EQ(part.completion->expected_row_version,
                      expected_part.completion->expected_row_version)
                << label;
            expect_child_record_equal(part.completion->child, expected_part.completion->child,
                                      label);
        }
    }
}

std::vector<std::pair<std::string, std::string>> publication_variants() {
    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("publication_v1", record_v3_cases::publication_v1_bytes());
    out.emplace_back("publication_v2", record_v3_cases::publication_v2_bytes(false));
    out.emplace_back("publication_v2_null_gen", record_v3_cases::publication_v2_bytes(true));
    out.emplace_back("publication_v3", record_v3_cases::publication_v3_bytes());
    out.emplace_back("publication_v4", record_v3_cases::publication_v4_bytes(true));
    out.emplace_back("publication_v4_bare", record_v3_cases::publication_v4_bytes(false));
    out.emplace_back("publication_v5", record_v3_cases::publication_v5().serialize_canonical());
    out.emplace_back("publication_v6", record_v3_cases::publication_v6().serialize_canonical());
    out.emplace_back("publication_v7",
                     record_v3_cases::publication_v7(false).serialize_canonical());
    out.emplace_back("publication_v7_synthesis",
                     record_v3_cases::publication_v7(true).serialize_canonical());
    out.emplace_back("publication_v8_bare",
                     record_v3_cases::publication_v8_bare().serialize_canonical());
    out.emplace_back("publication_v8_lineage",
                     record_v3_cases::publication_v8_lineage().serialize_canonical());
    out.emplace_back("publication_v8_fenced",
                     record_v3_cases::publication_v8_fenced().serialize_canonical());
    return out;
}

std::vector<std::pair<std::string, std::string>> publication_bad_records() {
    std::vector<std::pair<std::string, std::string>> out;
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v6().serialize_canonical());
        v["child_synthesis_records"] = json::array();
        out.emplace_back("synthesis_without_record", neograph::detail::canonical_json_bytes(v));
    }
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v6().serialize_canonical());
        json records = v["child_synthesis_records"];
        records.push_back(records.at(0));
        v["child_synthesis_records"] = std::move(records);
        out.emplace_back("synthesis_with_two_records",
                         neograph::detail::canonical_json_bytes(v));
    }
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v6().serialize_canonical());
        v["child_synthesis_records"][0]["id"] = record_v3_cases::digest('0');
        out.emplace_back("synthesis_record_id_mismatch",
                         neograph::detail::canonical_json_bytes(v));
    }
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v8_bare().serialize_canonical());
        v["child_relations"] = json::object();
        out.emplace_back("child_relation_part_names_nothing",
                         neograph::detail::canonical_json_bytes(v));
    }
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v6().serialize_canonical());
        const auto generated = record_v3_cases::generation_and_lineage();
        v["run_generation"]  = json::parse(generated.first.serialize_canonical());
        out.emplace_back("generation_does_not_bind_the_transition",
                         neograph::detail::canonical_json_bytes(v));
    }
    {
        json v = neograph::detail::parse_json_strict(
            record_v3_cases::publication_v6().serialize_canonical());
        v["fork_source_lineage"] =
            json::parse(record_v3_cases::source_lineage().serialize_canonical());
        out.emplace_back("fork_source_without_a_fork_receipt",
                         neograph::detail::canonical_json_bytes(v));
    }
    {
        const auto publication = record_v3_cases::publication_v6();
        json v = neograph::detail::parse_json_strict(publication.serialize_canonical());
        const auto plan = MigrationPlan::create(MigrationPlanData{
            record_v3_cases::digest('1'), publication.run_record.program_version_id(),
            "owner-golden", MigrationCompatibility::ForkCompatible, {}, {}, {}});
        v["migration_plan"] = json::parse(plan.serialize_canonical());
        out.emplace_back("migration_plan_without_a_transition_receipt",
                         neograph::detail::canonical_json_bytes(v));
    }
    return out;
}

// A publication decodes its child synthesis record only when it carries exactly one. That
// record accounts for eight embedded record texts (seven sub-record slots and the proposal's
// source); ProgramRunRecord emits its embedded invocation and any optional sub-records without
// re-parsing their canonical text.
std::size_t bad_publication_embedded_text_count(const std::string& text) {
    const json stored = neograph::detail::parse_json_strict(text);
    if (!stored.contains("child_synthesis_records")) return 0;
    const auto& records = stored.at("child_synthesis_records");
    if (!records.is_array() || records.size() != 1 || !records.at(0).is_object()) return 0;
    const auto& record = records.at(0);
    if (!record.contains("parent_run") || !record.at("parent_run").is_object()) return 0;
    return kTextsPerChildSynthesisRecord;
}

TEST(RecordV3Typed, ProgramTransitionPublicationMatchesCanonicalParserAcrossVariants) {
    const auto variants = publication_variants();
    ASSERT_FALSE(variants.empty());

    for (const auto& [name, text] : variants) {
        const EncodedTree encoded = encode_tree(text);
        const auto wire_entries   = round_trip_segments(encoded.entries);

        TransactionDecoder decoder = make_decoder(encoded.scopes, wire_entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        const TypedRecord typed_var =
            decode_typed(decoder, encoded.root.segment, encoded.root.index);
        const std::size_t embedded_texts = embedded_record_text_count(typed_var);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), embedded_texts)
            << name;
        neograph::program::detail::reset_record_json_parse_count();
        const ProgramTransitionPublication typed_direct = decode_typed_transition_publication(
            decoder, encoded.root.segment, encoded.root.index);
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), embedded_texts)
            << name;

        ASSERT_TRUE(std::holds_alternative<ProgramTransitionPublication>(typed_var)) << name;
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);
        EXPECT_EQ(rebuilt, text) << name;
        const ProgramTransitionPublication parsed = ProgramTransitionPublication::parse(rebuilt);

        expect_publication_equal(std::get<ProgramTransitionPublication>(typed_var), parsed, name);
        expect_publication_equal(typed_direct, parsed, name);

        const json stored = neograph::detail::parse_json_strict(rebuilt);
        const auto stored_version =
            stored.at("storage_schema_version").get<std::uint32_t>();
        if (stored_version >= 5) {
            const auto outcome =
                record_v3_oracle::todays_parse(kTransitionPublicationFormat, rebuilt);
            EXPECT_EQ(outcome.canonical, typed_direct.serialize_canonical()) << name;
        } else {
            // A publication read from a version below 5 is written as a later version, so its
            // own bytes are compared with the text parser's canonical form.
            EXPECT_EQ(typed_direct.serialize_canonical(), parsed.serialize_canonical()) << name;
        }
    }
}

TEST(RecordV3Typed, ProgramTransitionPublicationRefusesInvalidRecordsIdentically) {
    for (const auto& [name, bad_text] : publication_bad_records()) {
        const std::size_t embedded_texts = bad_publication_embedded_text_count(bad_text);
        std::string parse_message;
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)ProgramTransitionPublication::parse(bad_text);
            FAIL() << name << ": ProgramTransitionPublication::parse accepted invalid publication";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_GT(neograph::program::detail::record_json_parse_count(), 0u) << name;

        const EncodedTree encoded = encode_tree(bad_text);

        TransactionDecoder var_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed(var_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << name << ": decode_typed accepted invalid publication";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), embedded_texts)
            << name;

        TransactionDecoder direct_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        neograph::program::detail::reset_record_json_parse_count();
        try {
            (void)decode_typed_transition_publication(direct_decoder, encoded.root.segment,
                                                      encoded.root.index);
            FAIL() << name
                   << ": decode_typed_transition_publication accepted invalid publication";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), parse_message) << name;
        }
        EXPECT_EQ(neograph::program::detail::record_json_parse_count(), embedded_texts)
            << name;
    }
}

TEST(RecordV3Typed, ProgramTransitionPublicationRejectsContainerAndTupleViolations) {
    const std::string base = record_v3_cases::publication_v8_lineage().serialize_canonical();
    const EncodedTree encoded      = encode_tree(base);
    const SegmentEntry valid_entry = encoded.entries[encoded.root.segment][encoded.root.index];

    auto run_mutated = [&](SegmentEntry mutated, RecordV3ErrorCode code, std::string_view label) {
        auto entries = encoded.entries;
        entries[encoded.root.segment][encoded.root.index] = std::move(mutated);
        TransactionDecoder decoder = make_decoder(encoded.scopes, entries, encoded.peers);
        expect_v3_error(
            [&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); }, code,
            label);
    };

    {
        std::vector<std::string> items = split_tuple(valid_entry.tuple);
        ASSERT_FALSE(items.empty());
        items.pop_back();
        SegmentEntry short_tuple = valid_entry;
        short_tuple.tuple        = join_tuple(items);
        run_mutated(std::move(short_tuple), RecordV3ErrorCode::TupleLengthMismatch, "short_tuple");
    }
    {
        SegmentEntry trailing = valid_entry;
        trailing.tuple.push_back('\0');
        run_mutated(std::move(trailing), RecordV3ErrorCode::TrailingBytes, "trailing_bytes");
    }
    {
        const std::string other_text     = record_v3_cases::module_link().serialize_canonical();
        const EncodedTree other_encoded  = encode_tree(other_text);
        TransactionDecoder other_decoder = make_decoder(other_encoded.scopes, other_encoded.entries, other_encoded.peers);
        try {
            (void)decode_typed_transition_publication(other_decoder, other_encoded.root.segment,
                                                      other_encoded.root.index);
            FAIL() << "expected format error from decode_typed_transition_publication";
        } catch (const std::invalid_argument& err) {
            EXPECT_EQ(std::string(err.what()), "Stored Program publication has unknown format");
        }
    }
}

TEST(RecordV3Typed, ProgramTransitionPublicationJsonEntryMatchesStoredTextParser) {
    const auto refusal = [](auto&& fn) -> std::pair<std::string, std::string> {
        try {
            fn();
        } catch (const std::exception& err) {
            return {typeid(err).name(), err.what()};
        }
        return {"no-throw", "no-throw"};
    };
    for (const auto& [name, text] : publication_variants()) {
        const auto from_json = TransitionPublicationAccess::parse_json(json::parse(text));
        const auto from_text = ProgramTransitionPublication::parse(text);
        expect_publication_equal(from_json, from_text, name);
    }
    for (const auto& [name, bad_text] : publication_bad_records()) {
        const auto json_outcome = refusal(
            [&] { (void)TransitionPublicationAccess::parse_json(json::parse(bad_text)); });
        const auto text_outcome =
            refusal([&] { (void)ProgramTransitionPublication::parse(bad_text); });
        EXPECT_EQ(json_outcome.first, text_outcome.first) << name;
        EXPECT_EQ(json_outcome.second, text_outcome.second) << name;
    }
}

TEST(RecordV3Typed, ProgramTransitionPublicationParserRejectsInvalidStoredText) {
    for (const auto& [name, bad_text] : publication_bad_records()) {
        EXPECT_THROW((void)ProgramTransitionPublication::parse(bad_text),
                     std::invalid_argument)
            << name;
    }
}

// A schema-6 publication text with @p value in the json slot @p slot.
std::string publication_with_json_slot(std::string_view slot, const json& value) {
    json publication = neograph::detail::parse_json_strict(
        record_v3_cases::publication_v6().serialize_canonical());
    publication[std::string(slot)] = value;
    return neograph::detail::canonical_json_bytes(publication);
}

ProgramContextPublication context_publication_for_run(std::string run_id) {
    const auto artifact = neograph::ContextArtifact::create(neograph::ContextArtifactData{
        neograph::ContextArtifactKind::DerivedContext, "note", record_v3_cases::digest('d'), {},
        0, 0, "text/plain", neograph::ContextPlacement::AfterHistory, 0, false,
        json("context note")});
    std::vector<neograph::ContextArtifact> artifacts{artifact};
    neograph::ContextEpochData epoch_data{std::move(run_id), 1, std::nullopt, {}, 0, 0,
                                          record_v3_cases::digest('9'), {artifact.id()},
                                          neograph::RuntimeGuaranteeProfile::Recorded};
    auto epoch = neograph::ContextEpoch::create(std::move(epoch_data));
    neograph::ContextAssemblyReceiptData receipt_data{
        epoch.id(), record_v3_cases::digest('a'), record_v3_cases::digest('b'),
        epoch.artifact_ids(), {}, 0, 0, 1, 0};
    auto receipt =
        neograph::ContextAssemblyReceipt::create(std::move(receipt_data), epoch, artifacts);
    return {std::move(epoch), std::move(artifacts), std::move(receipt)};
}

json context_publication_json(const ProgramContextPublication& context) {
    json artifacts = json::array();
    for (const auto& artifact : context.artifacts) {
        artifacts.push_back(
            neograph::detail::parse_json_strict(artifact.serialize_canonical()));
    }
    return json{
        {"epoch", neograph::detail::parse_json_strict(context.epoch.serialize_canonical())},
        {"artifacts", std::move(artifacts)},
        {"assembly_receipt", neograph::detail::parse_json_strict(
             context.assembly_receipt.serialize_canonical())}};
}

neograph::HookOutboxEntry hook_outbox_entry_for_run() {
    const auto runtime = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         "owner-golden", "run-golden", json::object()});
    const auto invocation = neograph::HookInvocation::create(
        {{}, record_v3_cases::digest('f'), runtime.id(), "audit",
         neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite,
         {}, {}, json::object()});
    return neograph::HookOutboxEntry::create(
        {invocation, runtime, neograph::HookExecutionState::Pending, 0, 2,
         std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000))});
}

// Both decoders refuse @p text as a publication, with the same type and @p message.
void expect_publication_refusal(const std::string& text, std::string_view message) {
    const auto refusal = [](auto&& fn) -> std::pair<std::string, std::string> {
        try {
            fn();
        } catch (const std::exception& err) {
            return {typeid(err).name(), err.what()};
        }
        return {"no-throw", "no-throw"};
    };
    const auto parsed = refusal([&] { (void)ProgramTransitionPublication::parse(text); });
    const EncodedTree encoded      = encode_tree(text);
    TransactionDecoder decoder     = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
    const auto typed = refusal(
        [&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); });
    EXPECT_EQ(parsed.first, typeid(std::invalid_argument).name());
    EXPECT_EQ(typed.first, parsed.first);
    EXPECT_EQ(typed.second, parsed.second);
    EXPECT_EQ(parsed.second, std::string(message));
}

TEST(RecordV3Typed, ProgramEffectOutboxEntryRefusesInvalidRecordInPublication) {
    json entry = neograph::detail::parse_json_strict(
        ProgramEffectOutboxEntry(1, make_result_ambiguous_effect()).serialize_canonical());
    entry["id"] = record_v3_cases::digest('0');
    const std::string text = publication_with_json_slot("effects", json::array({entry}));
    expect_publication_refusal(text, "Stored Program effect id mismatch");
}

TEST(RecordV3Typed, MigrationPlanRefusesInvalidRecordInPublication) {
    const auto publication = record_v3_cases::publication_v6();
    json plan = neograph::detail::parse_json_strict(
        MigrationPlan::create(MigrationPlanData{
            record_v3_cases::digest('1'), publication.run_record.program_version_id(),
            publication.run_record.owner_scope(), MigrationCompatibility::ForkCompatible, {},
            {}, {}})
            .serialize_canonical());
    plan["id"] = record_v3_cases::digest('0');
    const std::string text = publication_with_json_slot("migration_plan", plan);
    expect_publication_refusal(text,
                               "Stored MigrationPlan identity does not match its content");
}

TEST(RecordV3Typed, ContextEpochRefusesInvalidRecordInPublication) {
    json slot = context_publication_json(context_publication_for_run("run-golden"));
    slot["epoch"]["id"] = record_v3_cases::digest('0');
    const std::string text = publication_with_json_slot("context_publication", slot);
    expect_publication_refusal(text, "Stored ContextEpoch id mismatch");
}

TEST(RecordV3Typed, ContextArtifactRefusesInvalidRecordInPublication) {
    json slot = context_publication_json(context_publication_for_run("run-golden"));
    slot["artifacts"][0]["id"] = record_v3_cases::digest('0');
    const std::string text = publication_with_json_slot("context_publication", slot);
    expect_publication_refusal(text, "Stored ContextArtifact digest mismatch");
}

TEST(RecordV3Typed, ContextAssemblyReceiptRefusesInvalidRecordInPublication) {
    json slot = context_publication_json(context_publication_for_run("run-golden"));
    slot["assembly_receipt"]["id"] = record_v3_cases::digest('0');
    const std::string text = publication_with_json_slot("context_publication", slot);
    expect_publication_refusal(text, "Stored ContextAssemblyReceipt id mismatch");
}

TEST(RecordV3Typed, HookOutboxEntryRefusesInvalidRecordInPublication) {
    json entry =
        neograph::detail::parse_json_strict(hook_outbox_entry_for_run().serialize_canonical());
    entry["id"] = record_v3_cases::digest('0');
    const std::string text =
        publication_with_json_slot("hook_outbox_entries", json::array({entry}));
    expect_publication_refusal(text, "hook outbox entry id mismatch");
}

TEST(RecordV3Typed, ModuleLinkReceiptParserRejectsInvalidStoredText) {
    const std::string base = record_v3_cases::module_link().serialize_canonical();
    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"duplicate_capability",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_capabilities"] = json::array({"cap.dup", "cap.dup"});
         })},
        {"duplicate_effect",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_effects"] = json::array({"eff.dup", "eff.dup"});
         })},
        {"unsorted_capabilities_with_unsorted_id",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_capabilities"] = json::array({"cap.zeta", "cap.alpha"});
         })},
        {"unsorted_effects_with_unsorted_id",
         record_v3_cases::crafted(base, [](json& v) {
             v["granted_effects"] = json::array({"eff.zeta", "eff.alpha"});
         })},
        {"zero_max_concurrency",
         record_v3_cases::crafted(base, [](json& v) { v["budget"]["max_concurrency"] = 0; })},
        {"zero_max_program_operations",
         record_v3_cases::crafted(base, [](json& v) {
             v["budget"]["max_program_operations"] = 0;
         })},
        {"zero_max_core_steps",
         record_v3_cases::crafted(base, [](json& v) { v["budget"]["max_core_steps"] = 0; })},
        {"excessive_max_child_depth",
         record_v3_cases::crafted(base, [](json& v) {
             v["budget"]["max_child_depth"] = MAX_REPRESENTABLE_CHILD_DEPTH + 1;
         })},
        {"empty_execution_guarantee",
         record_v3_cases::crafted(base, [](json& v) { v["minimum_execution_guarantee"] = ""; })},
        {"unknown_execution_guarantee",
         record_v3_cases::crafted(base,
                                  [](json& v) { v["minimum_execution_guarantee"] = "bogus"; })},
        {"uppercase_execution_guarantee",
         record_v3_cases::crafted(base,
                                  [](json& v) { v["minimum_execution_guarantee"] = "STRICT"; })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)ModuleLinkReceipt::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, ProgramChildRelationHeadParserRejectsInvalidStoredText) {
    const std::string base = record_v3_cases::head_open().serialize_canonical();
    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"empty_owner_scope",
         record_v3_cases::crafted(base, [](json& v) { v["owner_scope"] = ""; })},
        {"open_count_exceeds_count",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]      = 3;
             v["count"]      = 2;
             v["open_count"] = 3;
         })},
        {"epoch_below_count",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]      = 1;
             v["count"]      = 2;
             v["open_count"] = 1;
         })},
        {"closed_without_closer",
         record_v3_cases::crafted(base, [](json& v) {
             v["closed"]    = true;
             v["closed_by"] = "";
         })},
        {"open_with_closer",
         record_v3_cases::crafted(base, [](json& v) {
             v["closed"]    = false;
             v["closed_by"] = record_v3_cases::digest('9');
         })},
        {"leased_max_concurrency",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_concurrency"] = 1;
         })},
        {"leased_max_child_depth",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_child_depth"] = 1;
         })},
        {"leased_max_node_retries",
         record_v3_cases::crafted(base, [](json& v) {
             v["committed_budget"]["max_node_retries"] = 2;
         })},
        {"empty_rows_nonzero_committed_budget",
         record_v3_cases::crafted(base, [](json& v) {
             v["epoch"]      = 0;
             v["count"]      = 0;
             v["open_count"] = 0;
             json budget     = json::object();
             budget["wall_time_ms"]           = 5;
             budget["model_tokens"]           = 0;
             budget["monetary_microunits"]    = 0;
             budget["max_concurrency"]        = 0;
             budget["max_program_operations"] = 0;
             budget["max_core_steps"]         = 0;
             budget["max_dynamic_compiles"]   = 0;
             budget["max_child_depth"]        = 0;
             budget["max_total_children"]     = 0;
             v["committed_budget"]            = budget;
         })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)ProgramChildRelationHead::parse(bad_text), std::invalid_argument)
            << name;
    }
}

TEST(RecordV3Typed, ProgramRunGenerationParserRejectsInvalidStoredText) {
    using record_v3_cases::digest;
    const auto [base_gen, base_lineage] = record_v3_cases::generation_and_lineage();
    (void)base_lineage;
    const std::string base = base_gen.serialize_canonical();

    const std::string owner      = "tenant-bad";
    const std::string lineage_id = program_run_lineage_id(owner, "source-run");
    const std::string pred_id    = digest('a');
    const auto valid_rep = make_valid_replacement_receipt(owner, lineage_id, pred_id, 2,
                                                          "target-run", digest('b'), digest('c'));
    const auto valid_transfer = make_valid_transfer_receipt(owner, lineage_id, pred_id, 2,
                                                            "target-run", digest('d'), digest('e'));
    auto gm_fixture = make_valid_graph_migration_receipt_fixture();

    const auto craft_gen = [&](auto&& mutate) {
        return record_v3_cases::crafted(base, std::forward<decltype(mutate)>(mutate));
    };

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"empty_owner_scope", craft_gen([](json& v) { v["owner_scope"] = ""; })},
        {"zero_generation", craft_gen([](json& v) { v["generation"] = 0; })},
        {"gen_one_with_predecessor",
         craft_gen([](json& v) { v["predecessor_generation_id"] = digest('9'); })},
        {"gen_two_without_predecessor", craft_gen([](json& v) { v["generation"] = 2; })},
        {"negative_created_at", craft_gen([](json& v) { v["created_at_ms"] = -1; })},
        {"unbound_replacement_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["replacement_receipt"] =
                 neograph::detail::parse_json_strict(valid_rep.serialize_canonical());
         })},
        {"unbound_graph_migration_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["graph_migration_receipt"]   = neograph::detail::parse_json_strict(
                 gm_fixture.receipt.serialize_canonical());
         })},
        {"multiple_successor_receipts",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["replacement_receipt"] =
                 neograph::detail::parse_json_strict(valid_rep.serialize_canonical());
             v["graph_migration_receipt"] = neograph::detail::parse_json_strict(
                 gm_fixture.receipt.serialize_canonical());
         })},
        {"unbound_transfer_receipt",
         craft_gen([&](json& v) {
             v["generation"]                = 2;
             v["predecessor_generation_id"] = pred_id;
             v["runtime_state_transfer_receipt"] =
                 neograph::detail::parse_json_strict(valid_transfer.serialize_canonical());
         })},
        {"malformed_receipt_json_slot",
         craft_gen([](json& v) {
             json fake                = json::object();
             fake["crafted"]          = "replacement";
             v["replacement_receipt"] = std::move(fake);
         })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)ProgramRunGeneration::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, ProgramEventParserRejectsInvalidStoredText) {
    const auto all_events = record_v3_cases::events();
    const auto find_event_bytes = [&](std::string_view case_name) -> std::string {
        for (const auto& [n, ev] : all_events) {
            if (n == case_name) {
                return ev.serialize_canonical();
            }
        }
        throw std::runtime_error("missing event case: " + std::string(case_name));
    };

    const std::string started_base    = find_event_bytes("started");
    const std::string op_base         = find_event_bytes("operation_started");
    const std::string node_start_base = find_event_bytes("node_start");
    const std::string routing_base    = find_event_bytes("routing");
    const std::string send_base       = find_event_bytes("send_dispatch");
    const std::string raw_base        = find_event_bytes("raw");
    const std::string emit_base       = find_event_bytes("emit");
    const std::string cp_base         = find_event_bytes("checkpoint_published");
    const std::string term_base       = find_event_bytes("terminal");

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"zero_sequence",
         record_v3_cases::crafted(started_base, [](json& v) { v["sequence"] = 0; })},
        {"negative_timestamp",
         record_v3_cases::crafted(started_base, [](json& v) { v["timestamp_ms"] = -1; })},
        {"zero_attempt",
         record_v3_cases::crafted(started_base, [](json& v) { v["attempt"] = 0; })},
        {"non_token_trace_id",
         record_v3_cases::crafted(started_base, [](json& v) { v["trace_id"] = " bad-trace"; })},
        {"unknown_event_kind",
         record_v3_cases::crafted(started_base, [](json& v) { v["kind"] = "bogus"; })},
        {"started_non_object_payload",
         record_v3_cases::crafted(started_base, [](json& v) { v["payload"] = json::array(); })},
        {"started_unknown_payload_field",
         record_v3_cases::crafted(started_base, [](json& v) { v["payload"]["extra"] = 1; })},
        {"started_negative_node_retries",
         record_v3_cases::crafted(started_base,
                                  [](json& v) { v["payload"]["max_node_retries"] = -1; })},
        {"core_non_object_payload",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"] = json(); })},
        {"core_unknown_event_type",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"]["type"] = "bogus"; })},
        {"node_start_unknown_field",
         record_v3_cases::crafted(node_start_base, [](json& v) { v["payload"]["extra"] = 1; })},
        {"routing_nodes_not_array",
         record_v3_cases::crafted(routing_base, [](json& v) { v["payload"]["nodes"] = "x"; })},
        {"routing_node_not_string",
         record_v3_cases::crafted(routing_base,
                                  [](json& v) { v["payload"]["nodes"] = json::array({1}); })},
        {"send_item_not_object",
         record_v3_cases::crafted(send_base,
                                  [](json& v) { v["payload"]["items"] = json::array({1}); })},
        {"send_item_unknown_field",
         record_v3_cases::crafted(send_base,
                                  [](json& v) { v["payload"]["items"][0]["extra"] = 1; })},
        {"raw_unknown_raw_type",
         record_v3_cases::crafted(raw_base, [](json& v) { v["payload"]["raw_type"] = "bogus"; })},
        {"emit_bad_operation_id",
         record_v3_cases::crafted(emit_base,
                                  [](json& v) { v["payload"]["operation_id"] = " bad-op"; })},
        {"operation_empty_kind",
         record_v3_cases::crafted(op_base, [](json& v) { v["payload"]["operation_kind"] = ""; })},
        {"operation_bad_input_digest",
         record_v3_cases::crafted(op_base,
                                  [](json& v) { v["payload"]["input_digest"] = "not-sha256"; })},
        {"checkpoint_bad_generation_id",
         record_v3_cases::crafted(
             cp_base, [](json& v) { v["payload"]["core_generation_id"] = "not-sha256"; })},
        {"checkpoint_zero_schema_version",
         record_v3_cases::crafted(
             cp_base, [](json& v) { v["payload"]["checkpoint_schema_version"] = 0; })},
        {"terminal_unknown_status",
         record_v3_cases::crafted(term_base, [](json& v) { v["payload"]["status"] = "bogus"; })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)ProgramEvent::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, RunInvocationParserRejectsInvalidStoredText) {
    using record_v3_cases::digest;
    const RunInvocation valid_inv = record_v3_cases::invocation_with_artifact();
    const std::string base        = valid_inv.serialize_canonical();
    const ProgramActivation valid_act = ProgramActivation::create(
        ProgramActivationData{valid_inv.owner_scope, valid_inv.program_version_id, 2,
                              digest('p')});
    const json valid_act_json =
        neograph::detail::parse_json_strict(valid_act.serialize_canonical());

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"unsupported_protocol_revision",
         record_v3_cases::crafted(base, [](json& v) { v["protocol_revision"] = 2; })},
        {"zero_protocol_revision",
         record_v3_cases::crafted(base, [](json& v) { v["protocol_revision"] = 0; })},
        {"zero_message_sequence",
         record_v3_cases::crafted(base, [](json& v) { v["message_sequence"] = 0; })},
        {"activation_owner_mismatch",
         record_v3_cases::crafted(base, [&](json& v) {
             const auto wrong_owner_act = ProgramActivation::create(
                 ProgramActivationData{"other-owner", valid_inv.program_version_id, 1,
                                       digest('p')});
             v["selected_activation"] =
                 neograph::detail::parse_json_strict(wrong_owner_act.serialize_canonical());
         })},
        {"activation_version_mismatch",
         record_v3_cases::crafted(base, [&](json& v) {
             const auto wrong_ver_act = ProgramActivation::create(
                 ProgramActivationData{valid_inv.owner_scope, digest('z'), 1, digest('p')});
             v["selected_activation"] =
                 neograph::detail::parse_json_strict(wrong_ver_act.serialize_canonical());
         })},
        {"activation_with_parent_run",
         record_v3_cases::crafted(base, [&](json& v) {
             v["parent_run_id"]       = "parent-1";
             v["selected_activation"] = valid_act_json;
         })},
        {"activation_not_object",
         record_v3_cases::crafted(base, [](json& v) { v["selected_activation"] = 123; })},
        {"activation_unknown_field",
         record_v3_cases::crafted(base, [](json& v) {
             json fake                = json::object();
             fake["crafted"]          = "activation";
             v["selected_activation"] = std::move(fake);
         })},
        {"activation_wrong_format",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["format"]        = "neograph-program-other";
             v["selected_activation"] = std::move(bad_act);
         })},
        {"activation_wrong_schema_version",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act                      = valid_act_json;
             bad_act["storage_schema_version"] = 2;
             v["selected_activation"]          = std::move(bad_act);
         })},
        {"activation_zero_generation",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["generation"]    = 0;
             v["selected_activation"] = std::move(bad_act);
         })},
        {"activation_tampered_id",
         record_v3_cases::crafted(base, [&](json& v) {
             json bad_act             = valid_act_json;
             bad_act["id"]            = digest('0');
             v["selected_activation"] = std::move(bad_act);
         })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)RunInvocation::parse(bad_text), std::invalid_argument) << name;
    }
}

TEST(RecordV3Typed, ProgramResultParserRejectsInvalidStoredText) {
    using record_v3_cases::digest;
    const std::string base =
        record_v3_cases::relation_child_result("child-1").serialize_canonical();
    const auto pending_in = make_result_pending_input();

    ProgramResultData int_data;
    int_data.status             = ProgramTerminalStatus::Interrupted;
    int_data.run_id             = "run-int";
    int_data.program_version_id = digest('1');
    int_data.bundle_id          = digest('2');
    int_data.operation_id       = "root";
    int_data.attempt            = 1;
    int_data.remaining_budget   = record_v3_cases::run_budget();
    int_data.interrupt          = ProgramInterrupt{
        pending_in.core_node(), pending_in.core_interrupt_value(), pending_in, std::nullopt};
    const std::string int_base = ProgramResult::create(std::move(int_data)).serialize_canonical();

    sp::Usage sp_usage;
    const json encoded_empty_usage = neograph::provider_codec::encode_usage(sp_usage);

    const std::vector<std::pair<std::string, std::string>> bad_records = {
        {"unknown_status",
         record_v3_cases::crafted(base,
                                  [](json& v) { v["status"] = "not_a_terminal_status"; })},
        {"zero_attempt", record_v3_cases::crafted(base, [](json& v) { v["attempt"] = 0; })},
        {"zero_checkpoint_schema_version",
         record_v3_cases::crafted(
             base, [](json& v) { v["checkpoint"]["checkpoint_schema_version"] = 0; })},
        {"interrupt_not_object",
         record_v3_cases::crafted(int_base, [](json& v) { v["interrupt"] = "not-an-object"; })},
        {"interrupt_unknown_member",
         record_v3_cases::crafted(int_base, [](json& v) { v["interrupt"]["extra"] = 1; })},
        {"interrupt_bad_pending_input",
         record_v3_cases::crafted(
             int_base, [](json& v) { v["interrupt"]["pending_input"]["format"] = "wrong"; })},
        {"interrupt_bad_pending_effect",
         record_v3_cases::crafted(int_base, [](json& v) {
             v["interrupt"]["pending_input"]  = nullptr;
             v["interrupt"]["pending_effect"] = json{{"format", "wrong"}};
         })},
        {"interrupt_projection_mismatch",
         record_v3_cases::crafted(int_base,
                                  [](json& v) { v["interrupt"]["core_node"] = "other_node"; })},
        {"completed_with_interrupt",
         record_v3_cases::crafted(int_base, [](json& v) { v["status"] = "completed"; })},
        {"interrupted_without_pending",
         record_v3_cases::crafted(int_base,
                                  [](json& v) { v["interrupt"]["pending_input"] = nullptr; })},
        {"ambiguous_with_pending_input",
         record_v3_cases::crafted(int_base,
                                  [](json& v) { v["status"] = "ambiguous_effect"; })},
        {"failure_operation_id_mismatch",
         record_v3_cases::crafted(record_v3_cases::result_cancelled().serialize_canonical(),
                                  [](json& v) { v["failure"]["operation_id"] = "other_op"; })},
        {"authority_committed_mismatch",
         record_v3_cases::crafted(base, [&](json& v) {
             v["provider_budget_authority"] = json{{"charged", 5},
                                                   {"reserved", 2},
                                                   {"provider_effects", json::array({"eff-1"})},
                                                   {"reports", encoded_empty_usage},
                                                   {"has_report", false}};
         })},
        {"authority_unsorted_effects",
         record_v3_cases::crafted(base, [&](json& v) {
             v["usage"]["model_tokens"]     = 7;
             v["provider_budget_authority"] = json{{"charged", 5},
                                                   {"reserved", 2},
                                                   {"provider_effects", json::array({"b", "a"})},
                                                   {"reports", encoded_empty_usage},
                                                   {"has_report", false}};
         })},
        {"empty_monetary_records",
         record_v3_cases::crafted(base, [](json& v) { v["monetary_records"] = json::array(); })},
        {"invalid_monetary_record",
         record_v3_cases::crafted(base, [](json& v) {
             v["monetary_records"] = json::array({json{{"crafted", "bad"}}});
         })},
        {"non_canonical_zero_node_retries",
         record_v3_cases::crafted(base, [](json& v) { v["usage"]["node_retries"] = 0; })},
    };
    for (const auto& [name, bad_text] : bad_records) {
        EXPECT_THROW((void)ProgramResult::parse(bad_text), std::invalid_argument) << name;
    }
}

// Returns the std::invalid_argument message raised by @p decode, or "accepted".
template <typename Decode>
std::string refusal_message(Decode&& decode) {
    try {
        decode();
    } catch (const std::invalid_argument& err) {
        return err.what();
    }
    return "accepted";
}

std::string typed_decode_refusal_message(const std::string& text) {
    const EncodedTree encoded  = encode_tree(text);
    TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
    return refusal_message(
        [&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); });
}

TEST(RecordV3Typed, ModuleLinkReceiptTypedDecodeReportsChildBudgetLimit) {
    const std::string text = record_v3_cases::crafted(
        record_v3_cases::module_link().serialize_canonical(),
        [](json& v) { v["budget"]["max_concurrency"] = 0; });
    EXPECT_EQ(typed_decode_refusal_message(text),
              "Child budget must contain positive finite limits");
}

TEST(RecordV3Typed, ModuleLinkReceiptParserReportsChildBudgetLimit) {
    const std::string text = record_v3_cases::crafted(
        record_v3_cases::module_link().serialize_canonical(),
        [](json& v) { v["budget"]["max_concurrency"] = 0; });
    EXPECT_EQ(refusal_message([&] { (void)ModuleLinkReceipt::parse(text); }),
              "Child budget must contain positive finite limits");
}

TEST(RecordV3Typed, ProgramRunLineageTypedDecodeReportsUnboundLineageId) {
    const auto lineage     = record_v3_cases::generation_and_lineage().second;
    const std::string text = record_v3_cases::crafted(
        lineage.serialize_canonical(), [](json& v) { v["owner_scope"] = "other-owner"; });
    EXPECT_EQ(typed_decode_refusal_message(text),
              "Program run lineage id does not bind its owner and root run");
}

TEST(RecordV3Typed, ProgramRunLineageParserReportsUnboundLineageId) {
    const auto lineage     = record_v3_cases::generation_and_lineage().second;
    const std::string text = record_v3_cases::crafted(
        lineage.serialize_canonical(), [](json& v) { v["owner_scope"] = "other-owner"; });
    EXPECT_EQ(refusal_message([&] { (void)ProgramRunLineage::parse(text); }),
              "Program run lineage id does not bind its owner and root run");
}

TEST(RecordV3Typed, ProgramResultTypedDecodeReportsEmptyMonetaryRecords) {
    const std::string text = record_v3_cases::crafted(
        record_v3_cases::relation_child_result("child-1").serialize_canonical(),
        [](json& v) { v["monetary_records"] = json::array(); });
    EXPECT_EQ(typed_decode_refusal_message(text),
              "Program result monetary_records must be a non-empty array");
}

TEST(RecordV3Typed, ProgramResultParserReportsEmptyMonetaryRecords) {
    const std::string text = record_v3_cases::crafted(
        record_v3_cases::relation_child_result("child-1").serialize_canonical(),
        [](json& v) { v["monetary_records"] = json::array(); });
    EXPECT_EQ(refusal_message([&] { (void)ProgramResult::parse(text); }),
              "Program result monetary_records must be a non-empty array");
}

TEST(RecordV3Typed, ProgramJournalRecordTypedDecodeReportsSchemaFenceMismatch) {
    const auto first        = record_v3_cases::first_journal();
    const std::string text  = record_v3_cases::crafted(
        record_v3_cases::journal_v2(first).serialize_canonical(),
        [](json& v) { v["continuation"]["fence"] = 1; });
    EXPECT_EQ(typed_decode_refusal_message(text),
              "Stored ProgramJournalRecord schema version does not match its fence");
}

TEST(RecordV3Typed, ProgramJournalRecordParserReportsSchemaFenceMismatch) {
    const auto first        = record_v3_cases::first_journal();
    const std::string text  = record_v3_cases::crafted(
        record_v3_cases::journal_v2(first).serialize_canonical(),
        [](json& v) { v["continuation"]["fence"] = 1; });
    EXPECT_EQ(refusal_message([&] { (void)ProgramJournalRecord::parse(text); }),
              "Stored ProgramJournalRecord schema version does not match its fence");
}

TEST(RecordV3Typed, ProgramTransitionPublicationRefusesInvalidEmbeddedChildRecordsIdentically) {
    using record_v3_cases::digest;
    const auto completed      = record_v3_cases::relation_child_result("run-golden");
    const auto cancelled      = record_v3_cases::result_cancelled();
    const auto other_run      = record_v3_cases::relation_child_result("other-child");

    const auto child_json = [&](ProgramChildState state) {
        return neograph::detail::parse_json_strict(serialize_program_child_record(ProgramChildRecord{
            "run-golden", digest('7'), "link-receipt",
            ProgramPersistedInvocation{{{"child", true}}, record_v3_cases::relation_child_grant(),
                                       "child-trace", "", 1},
            state}));
    };

    const auto publication_text = [&](const json& child) {
        return record_v3_cases::crafted(
            record_v3_cases::publication_v8_bare().serialize_canonical(),
            [&](json& publication) {
                json spawn = json::object();
                spawn["parent_run_id"] = "";
                spawn["parent_fence"]  = 1;
                spawn["child"]         = child;
                json relations = json::object();
                relations["spawn"] = spawn;
                publication["child_relations"] = relations;
            });
    };

    const auto completion_text = [&](const json& child) {
        return record_v3_cases::crafted(
            record_v3_cases::publication_v8_bare().serialize_canonical(),
            [&](json& publication) {
                json completion = json::object();
                completion["parent_run_id"] = "";
                completion["child_fence"]   = 1;
                completion["child"]         = child;
                json relations = json::object();
                relations["completion"] = completion;
                publication["child_relations"] = relations;
            });
    };

    struct ChildCase {
        std::string name;
        std::string text;
        std::string expected;
    };

    std::vector<ChildCase> cases;
    {
        json child            = child_json(ProgramChildState::Publishing);
        child["link_receipt"] = "";
        cases.push_back({"empty_link_receipt", publication_text(child),
                         "Program child link receipt must not be empty"});
    }
    {
        json child            = child_json(ProgramChildState::Publishing);
        child["link_receipt"] = "";
        cases.push_back({"completion_empty_link_receipt", completion_text(child),
                         "Program child link receipt must not be empty"});
    }
    {
        json child               = child_json(ProgramChildState::Publishing);
        child["terminal_result"] = neograph::detail::parse_json_strict(completed.serialize_canonical());
        cases.push_back({"publishing_with_result", publication_text(child),
                         "Program child terminal result does not match its lifecycle state"});
    }
    {
        json child     = child_json(ProgramChildState::Publishing);
        child["state"] = "completed";
        cases.push_back({"completed_without_result", publication_text(child),
                         "Program child terminal result does not match its lifecycle state"});
    }
    {
        json child     = child_json(ProgramChildState::Publishing);
        child["state"] = "failed";
        cases.push_back({"failed_without_result", publication_text(child),
                         "Program child terminal result does not match its lifecycle state"});
    }
    {
        json child                   = child_json(ProgramChildState::Publishing);
        child["terminal_generation"] = 2;
        cases.push_back({"generation_without_result", publication_text(child),
                         "Child generation requires a result"});
    }
    {
        json child                = child_json(ProgramChildState::Publishing);
        child["state"]            = "completed";
        child["terminal_result"]  = neograph::detail::parse_json_strict(cancelled.serialize_canonical());
        cases.push_back({"completed_with_cancelled_result", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }
    {
        json child               = child_json(ProgramChildState::Publishing);
        child["state"]           = "cancelled";
        child["terminal_result"] = neograph::detail::parse_json_strict(completed.serialize_canonical());
        cases.push_back({"cancelled_with_completed_result", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }
    {
        json child               = child_json(ProgramChildState::Publishing);
        child["state"]           = "failed";
        child["terminal_result"] = neograph::detail::parse_json_strict(completed.serialize_canonical());
        cases.push_back({"failed_with_completed_result", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }
    {
        json child               = child_json(ProgramChildState::Publishing);
        child["state"]           = "dispatched";
        child["terminal_result"] = neograph::detail::parse_json_strict(completed.serialize_canonical());
        cases.push_back({"dispatched_with_completed_result", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }
    {
        json child                   = child_json(ProgramChildState::Publishing);
        child["state"]               = "completed";
        child["terminal_generation"] = 1;
        child["terminal_result"]     = neograph::detail::parse_json_strict(completed.serialize_canonical());
        cases.push_back({"result_with_generation", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }
    {
        json child               = child_json(ProgramChildState::Publishing);
        child["state"]           = "completed";
        child["terminal_result"] = neograph::detail::parse_json_strict(other_run.serialize_canonical());
        cases.push_back({"result_run_id_mismatch", publication_text(child),
                         "Program child terminal result does not bind its state"});
    }

    for (const auto& c : cases) {
        const EncodedTree encoded  = encode_tree(c.text);
        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        const std::string rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        std::string parse_message;
        try {
            (void)ProgramTransitionPublication::parse(rebuilt);
            FAIL() << c.name << ": parse accepted an invalid embedded child record";
        } catch (const std::invalid_argument& err) {
            parse_message = err.what();
        }
        EXPECT_EQ(parse_message, c.expected) << c.name;

        TransactionDecoder typed_decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        std::string typed_message;
        try {
            (void)decode_typed(typed_decoder, encoded.root.segment, encoded.root.index);
            FAIL() << c.name << ": typed decode accepted an invalid embedded child record";
        } catch (const std::invalid_argument& err) {
            typed_message = err.what();
        }
        EXPECT_EQ(typed_message, parse_message) << c.name;
    }

    {
        json child            = child_json(ProgramChildState::Publishing);
        child["child_run_id"] = "";
        bool bad_token        = false;
        try {
            (void)encode_tree(publication_text(child));
        } catch (const RecordV3Error& err) {
            bad_token = err.code() == RecordV3ErrorCode::BadToken;
        }
        EXPECT_TRUE(bad_token) << "child_run_id_token";
    }
    {
        json child       = child_json(ProgramChildState::Publishing);
        child["link_id"] = "not-a-sha256";
        bool bad_digest  = false;
        try {
            (void)encode_tree(publication_text(child));
        } catch (const RecordV3Error& err) {
            bad_digest = err.code() == RecordV3ErrorCode::BadDigest;
        }
        EXPECT_TRUE(bad_digest) << "child_link_id_digest";
    }
}

bool is_cbor_array(std::string_view item) {
    if (item.empty()) return false;
    CborReader reader(item);
    return reader.peek_head().major == 4;
}

std::vector<std::string> narrow_integer_mutations_in_value(const TypeNode& type,
                                                           std::string_view item);

template <class Decl>
std::vector<std::string> narrow_integer_mutations_in_fields(const Decl&                     decl,
                                                            const std::vector<std::string>& items) {
    std::vector<std::string> out;
    std::size_t              slot = 0;
    for (const FieldDecl& field : fields_of(decl)) {
        const TypeNode& type = type_of(field);
        if (type.kind == FieldKind::Format || type.kind == FieldKind::Version ||
            type.kind == FieldKind::SelfId) {
            continue;
        }
        const std::size_t index = slot++;
        if (index >= items.size()) break;
        if ((type.kind == FieldKind::UInt || type.kind == FieldKind::Int) && type.int_bits < 64) {
            auto mutated = items;
            mutated[index].clear();
            const std::uint64_t above =
                type.kind == FieldKind::UInt
                    ? (std::uint64_t{1} << type.int_bits)
                    : (std::uint64_t{1} << (type.int_bits - 1));
            cbor_append_uint(mutated[index], above);
            out.push_back(join_tuple(mutated));
        } else if (type.kind == FieldKind::Struct || type.kind == FieldKind::List) {
            for (const std::string& value : narrow_integer_mutations_in_value(type, items[index])) {
                auto mutated    = items;
                mutated[index]  = value;
                out.push_back(join_tuple(mutated));
            }
        }
    }
    return out;
}

std::vector<std::string> narrow_integer_mutations_in_value(const TypeNode& type,
                                                           std::string_view item) {
    std::vector<std::string> out;
    if (!is_cbor_array(item)) return out;
    if (type.kind == FieldKind::Struct) {
        return narrow_integer_mutations_in_fields(struct_of(type), split_tuple(item));
    }
    if (type.kind == FieldKind::List) {
        const TypeNode& element = element_of(type);
        if (element.kind != FieldKind::Struct && element.kind != FieldKind::List) return out;
        const auto elements = split_tuple(item);
        for (std::size_t i = 0; i < elements.size(); ++i) {
            for (const std::string& value : narrow_integer_mutations_in_value(element, elements[i])) {
                auto mutated = elements;
                mutated[i]   = value;
                out.push_back(join_tuple(mutated));
            }
        }
    }
    return out;
}

TEST(RecordV3Typed, NarrowIntegerSlotsAreRefusedByTheTupleDecoderBeforeTheTypedReader) {
    std::size_t checked = 0;
    for (const auto& c : record_v3_cases::cases()) {
        const EncodedTree    encoded = encode_tree(c.text);
        const SegmentEntry&  entry   = encoded.entries[encoded.root.segment][encoded.root.index];
        const FormatEntry*   fmt = find_format_code(static_cast<std::uint32_t>(entry.format_code));
        ASSERT_NE(fmt, nullptr) << c.name;
        const FieldTable* table =
            find_table(fmt->code, static_cast<std::uint32_t>(entry.storage_schema_version));
        ASSERT_NE(table, nullptr) << c.name;
        const auto items = split_tuple(entry.tuple);
        for (const std::string& mutated : narrow_integer_mutations_in_fields(*table, items)) {
            auto entries = encoded.entries;
            entries[encoded.root.segment][encoded.root.index].tuple = mutated;
            TransactionDecoder decoder = make_decoder(encoded.scopes, entries, encoded.peers);
            expect_v3_error(
                [&] { (void)decode_typed(decoder, encoded.root.segment, encoded.root.index); },
                RecordV3ErrorCode::IntegerOutOfRange, c.name);
            ++checked;
        }
    }
    EXPECT_GT(checked, 0u);
}

TEST(RecordV3Typed, SubObjectJsonReadersMatchTextParsers) {
    using record_v3_cases::digest;
    const auto refusal = [](auto&& fn) -> std::pair<std::string, std::string> {
        try {
            fn();
        } catch (const std::exception& err) {
            return {typeid(err).name(), err.what()};
        }
        return {"no-throw", "no-throw"};
    };
    const auto expect_same_refusal = [](const auto& json_outcome, const auto& text_outcome) {
        EXPECT_EQ(json_outcome.first, text_outcome.first);
        EXPECT_EQ(json_outcome.second, text_outcome.second);
    };

    {
        const ProgramEffectOutboxEntry entry(1, make_result_ambiguous_effect());
        const std::string text = entry.serialize_canonical();
        const auto from_json = ProgramEffectOutboxEntryAccess::parse_json(json::parse(text));
        const auto from_text = ProgramEffectOutboxEntry::parse(text);
        EXPECT_EQ(from_json.id(), from_text.id());
        EXPECT_EQ(from_json.sequence(), from_text.sequence());
        EXPECT_EQ(from_json.serialize_canonical(), from_text.serialize_canonical());
        EXPECT_EQ(from_json.effect().serialize_canonical(),
                  from_text.effect().serialize_canonical());
        expect_same_refusal(
            refusal([&] { (void)ProgramEffectOutboxEntryAccess::parse_json(json::parse("{}")); }),
            refusal([&] { (void)ProgramEffectOutboxEntry::parse("{}"); }));
    }

    {
        const auto plan = MigrationPlan::create(MigrationPlanData{
            digest('a'), digest('b'), "owner-a", MigrationCompatibility::ForkCompatible, {}, {},
            {}});
        const std::string text = plan.serialize_canonical();
        const auto from_json = MigrationPlanAccess::parse_json(json::parse(text));
        const auto from_text = MigrationPlan::parse(text);
        EXPECT_EQ(from_json.id(), from_text.id());
        EXPECT_EQ(from_json.source_version_id(), from_text.source_version_id());
        EXPECT_EQ(from_json.target_version_id(), from_text.target_version_id());
        EXPECT_EQ(from_json.owner_scope(), from_text.owner_scope());
        EXPECT_EQ(from_json.compatibility(), from_text.compatibility());
        EXPECT_EQ(from_json.serialize_canonical(), from_text.serialize_canonical());
        const std::string incomplete = R"({"format":"neograph-program-migration-plan"})";
        expect_same_refusal(
            refusal([&] { (void)MigrationPlanAccess::parse_json(json::parse(incomplete)); }),
            refusal([&] { (void)MigrationPlan::parse(incomplete); }));
    }

    {
        const auto record = record_v3_cases::publication_v6().child_synthesis_records.front();
        const std::string text = record.serialize_canonical();
        const auto from_json = ProgramChildSynthesisRecordAccess::parse_json(json::parse(text));
        const auto from_text = ProgramChildSynthesisRecord::parse(text);
        EXPECT_EQ(from_json.id(), from_text.id());
        EXPECT_EQ(from_json.serialize_canonical(), from_text.serialize_canonical());
        expect_same_refusal(
            refusal(
                [&] { (void)ProgramChildSynthesisRecordAccess::parse_json(json::parse("{}")); }),
            refusal([&] { (void)ProgramChildSynthesisRecord::parse("{}"); }));
    }
}

struct NullSlotCase {
    std::string              name;
    std::string              text;
    std::vector<std::string> null_fields;
    std::string (*parse)(std::string_view);
};

std::vector<NullSlotCase> null_slot_cases() {
    const auto publication = [](std::string_view text) {
        return ProgramTransitionPublication::parse(text).serialize_canonical();
    };
    const auto invocation = [](std::string_view text) {
        return RunInvocation::parse(text).serialize_canonical();
    };
    const auto result = [](std::string_view text) {
        return ProgramResult::parse(text).serialize_canonical();
    };
    const auto journal = [](std::string_view text) {
        return ProgramJournalRecord::parse(text).serialize_canonical();
    };
    const auto run = [](std::string_view text) {
        return ProgramRunRecord::parse(text).serialize_canonical();
    };

    // The activation names the invocation's own owner and version, and its identity covers its content.
    const auto activation = ProgramActivation::create(
        ProgramActivationData{"owner-golden", record_v3_cases::digest('a'), 1,
                              record_v3_cases::digest('b')});
    // Every member an encoded monetary record carries; the result parser rebuilds it from these.
    const json monetary = json::parse(
        R"({"basis":"list_rates","call_id":"call-1","catalog_digest":"catalog-digest",)"
        R"("catalog_version":"1.0.0","conservative":true,"evidence":"estimated",)"
        R"("may_undercount":false,"microunits":1,"model":"model-1","node":"main",)"
        R"("operation_id":"root","origin":"provider","pricing":{"rate":1},"reason":"",)"
        R"("replayed":false,"reserved_microunits":2})");

    return {
        {"publication_run_lineage",
         record_v3_cases::publication_v8_lineage().serialize_canonical(), {"run_lineage"},
         publication},
        {"publication_fork_source_lineage",
         record_v3_cases::crafted(record_v3_cases::publication_v3_bytes(), [](json& v) {
             v["storage_schema_version"] = 5;
             v["context_publication"]    = nullptr;
             v["hook_outbox_entries"]    = json::array();
         }),
         {"fork_source_lineage"}, publication},
        // The schema ties the source's lineage to a present source, so both slots carry the null.
        {"publication_recorded_replay_source",
         record_v3_cases::crafted(
             record_v3_cases::publication_v7(true).serialize_canonical(), [](json& v) {
                 v["storage_schema_version"] = 8;
                 v["child_relations"]        = json{{"expected_epoch", 1}};
             }),
         {"recorded_replay_source", "recorded_replay_source_lineage"}, publication},
        {"invocation_selected_activation",
         record_v3_cases::crafted(
             record_v3_cases::invocation().serialize_canonical(), [&](json& v) {
                 v["selected_activation"] = json::parse(activation.serialize_canonical());
             }),
         {"selected_activation"}, invocation},
        {"result_monetary_records",
         record_v3_cases::crafted(
             record_v3_cases::relation_child_result("child-1").serialize_canonical(),
             [&](json& v) { v["monetary_records"] = json::array({monetary}); }),
         {"monetary_records"}, result},
        {"journal_previous_id",
         record_v3_cases::second_journal(record_v3_cases::first_journal()).serialize_canonical(),
         {"previous_id"}, journal},
        {"run_record_children", record_v3_cases::run_record_with_children(), {"children"}, run},
    };
}

// Putting a null in each optional slot yields the same object, or the same refusal, as parsing the
// rebuilt text; the rebuilt text is what a store reads through parse.
TEST(RecordV3Typed, NullSlotsMatchParsedRebuiltText) {
    const auto capture = [](auto&& fn) -> std::pair<std::string, std::string> {
        try {
            return {"", fn()};
        } catch (const std::exception& err) {
            return {typeid(err).name(), err.what()};
        }
    };
    const auto slot_index = [](const FieldTable& table, std::string_view name) -> std::size_t {
        std::size_t slot = 0;
        for (const FieldDecl& field : fields_of(table)) {
            const TypeNode& type = type_of(field);
            if (type.kind == FieldKind::Format || type.kind == FieldKind::Version ||
                type.kind == FieldKind::SelfId) {
                continue;
            }
            if (field.name == name) return slot;
            ++slot;
        }
        return std::numeric_limits<std::size_t>::max();
    };

    for (const NullSlotCase& c : null_slot_cases()) {
        EXPECT_NO_THROW((void)c.parse(c.text)) << c.name;

        EncodedTree encoded = encode_tree(c.text);
        {
            const SegmentEntry& entry = encoded.entries[encoded.root.segment][encoded.root.index];
            const FormatEntry*  fmt =
                find_format_code(static_cast<std::uint32_t>(entry.format_code));
            ASSERT_NE(fmt, nullptr) << c.name;
            const FieldTable* table =
                find_table(fmt->code, static_cast<std::uint32_t>(entry.storage_schema_version));
            ASSERT_NE(table, nullptr) << c.name;

            std::vector<std::size_t> indices;
            const std::size_t        slot_count = split_tuple(entry.tuple).size();
            for (const std::string& field : c.null_fields) {
                const std::size_t index = slot_index(*table, field);
                ASSERT_LT(index, slot_count) << c.name << ": " << field;
                indices.push_back(index);
            }

            auto&                    segment_entry =
                encoded.entries[encoded.root.segment][encoded.root.index];
            std::vector<std::string> items = split_tuple(segment_entry.tuple);
            for (const std::size_t index : indices) {
                items[index].clear();
                cbor_append_null(items[index]);
            }
            segment_entry.tuple = join_tuple(items);
        }

        {
            // The rebuilt text carries the entry's own id, so the patched body gets its id.
            TransactionDecoder provisional =
                make_decoder(encoded.scopes, encoded.entries, encoded.peers);
            const std::string provisional_text =
                provisional.rebuild(encoded.root.segment, encoded.root.index);
            const std::string id = compute_own_id(provisional_text);
            auto&             entry =
                encoded.entries[encoded.root.segment][encoded.root.index];
            if (id.empty()) {
                entry.own_id = std::nullopt;
            } else {
                entry.own_id = own_id_bytes(id);
            }
        }

        TransactionDecoder decoder = make_decoder(encoded.scopes, encoded.entries, encoded.peers);
        const std::string  rebuilt =
            decoder.rebuild_and_verify(encoded.root.segment, encoded.root.index);

        const auto typed = capture([&] {
            const TypedRecord record =
                decode_typed(decoder, encoded.root.segment, encoded.root.index);
            return std::visit(
                [](const auto& value) -> std::string {
                    if constexpr (requires { value.serialize_canonical(); }) {
                        return value.serialize_canonical();
                    } else {
                        return std::string{};
                    }
                },
                record);
        });
        const auto parsed = capture([&] { return c.parse(rebuilt); });
        EXPECT_EQ(typed.first, parsed.first) << c.name;
        EXPECT_EQ(typed.second, parsed.second) << c.name;
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// A reference-only record that is visible to a segment (in its stream's first segment or in its restart frame's earlier
// segments) is named by its id and is not an entry of the transaction. The typed decoders read it from the stored text
// the resolved reference carries.
// ---------------------------------------------------------------------------------------------------------------------

namespace visible_targets {

VisibleEntry visible_of(std::uint64_t sequence, const std::string& text) {
    const neograph::json record = neograph::detail::parse_json_strict(text);
    const SchemaData&    data   = schema_data();
    const FormatEntry*   format = find_format(record[std::string(data.format_member)].get<std::string_view>());
    EXPECT_NE(format, nullptr);
    return VisibleEntry{sequence,
                        format->code,
                        record[std::string(format->version_member)].get<std::uint32_t>(),
                        own_id_bytes(compute_own_id(text)),
                        text};
}

struct Encoded {
    StreamScope                            scope;
    std::vector<std::vector<SegmentEntry>> entries;
    EntryRef                               root;
};

// `text` in one segment of the scope, which sees the given visible entries.
Encoded encode_in(StreamScope scope, const std::string& text) {
    TransactionEncoder encoder(kLimits);
    const std::size_t  segment = encoder.add_segment(scope);
    const EntryRef     root    = encoder.add_record(segment, text);
    return Encoded{std::move(scope), encoder.finish(), root};
}

std::size_t count_format(const Encoded& encoded, std::string_view name) {
    std::size_t n = 0;
    for (const SegmentEntry& entry : encoded.entries.at(0)) {
        n += find_format_code(static_cast<std::uint32_t>(entry.format_code))->format == name ? 1u : 0u;
    }
    return n;
}

TransactionDecoder decoder_of(const Encoded& encoded) {
    TransactionDecoder decoder(kLimits);
    (void)decoder.add_segment(encoded.scope, encoded.entries.at(0), {});
    return decoder;
}

}  // namespace visible_targets

TEST(RecordV3Typed, ARunRecordReadsItsInvocationFromTheFirstSegmentOfItsStream) {
    using namespace visible_targets;
    const auto run = record_v3_cases::run_record(record_v3_cases::first_journal());
    StreamScope scope{StreamKind::Run, 2, {visible_of(1, run.invocation().serialize_canonical())}, {}};
    const Encoded encoded = encode_in(std::move(scope), run.serialize_canonical());
    ASSERT_EQ(count_format(encoded, kRunInvocationFormat), 0u) << "the invocation is named by id, not written again";
    TransactionDecoder decoder = decoder_of(encoded);
    const ProgramRunRecord decoded = decode_typed_run_record(decoder, 0, encoded.root.index);
    EXPECT_EQ(decoded.serialize_canonical(), run.serialize_canonical());
    EXPECT_EQ(decoded.invocation().serialize_canonical(), run.invocation().serialize_canonical());
}

TEST(RecordV3Typed, ARunRecordReadsItsTerminalResultFromTheFrameThatPrecedesItsSegment) {
    using namespace visible_targets;
    // The fixture's run ended by the result of another run: here the run ends by its own result.
    const auto first = record_v3_cases::first_journal();
    const auto base  = record_v3_cases::run_record(first);
    const CoreCheckpointIdentity checkpoint{"main", record_v3_cases::digest('c'),
                                            program_root_core_thread_id(base.run_id(), record_v3_cases::digest('c')),
                                            "checkpoint-2", 1};
    const auto journal = ProgramJournalRecord::create({first.id, first.run_id, first.program_version_id, first.bundle_id,
                                                       2, {"root", ContinuationState::Completed, 1},
                                                       record_v3_cases::run_budget(), {}, checkpoint, 20});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Completed;
    result_data.run_id             = base.run_id();
    result_data.program_version_id = base.program_version_id();
    result_data.bundle_id          = base.bundle_id();
    result_data.attempt            = 1;
    result_data.output             = neograph::json{{"ok", true}};
    result_data.remaining_budget   = record_v3_cases::run_budget();
    result_data.checkpoint         = checkpoint;
    ProgramRunRecordData data;
    data.owner_scope         = base.owner_scope();
    data.run_id              = base.run_id();
    data.program_version_id  = base.program_version_id();
    data.bundle_id           = base.bundle_id();
    data.binding_fingerprint = base.binding_fingerprint();
    data.invocation          = base.invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.exact_checkpoint    = checkpoint;
    data.terminal_result     = ProgramResult::create(std::move(result_data));
    data.journal_head        = journal.id;
    data.event_sequence      = 2;
    data.created_at_ms       = base.created_at_ms();
    data.updated_at_ms       = 20;
    const auto run = ProgramRunRecord::create(std::move(data));
    ASSERT_TRUE(run.terminal_result().has_value());
    StreamScope scope{StreamKind::Run,
                      3,
                      {visible_of(1, run.invocation().serialize_canonical())},
                      {visible_of(2, run.terminal_result()->serialize_canonical())}};
    const Encoded encoded = encode_in(std::move(scope), run.serialize_canonical());
    ASSERT_EQ(count_format(encoded, kResultFormat), 0u);
    TransactionDecoder decoder = decoder_of(encoded);
    const ProgramRunRecord decoded = decode_typed_run_record(decoder, 0, encoded.root.index);
    EXPECT_EQ(decoded.serialize_canonical(), run.serialize_canonical());
    ASSERT_TRUE(decoded.terminal_result().has_value());
    EXPECT_EQ(decoded.terminal_result()->id(), run.terminal_result()->id());
}

TEST(RecordV3Typed, AChildRelationReadsItsTerminalResultFromTheFrameThatPrecedesItsSegment) {
    using namespace visible_targets;
    const auto row = record_v3_cases::relation_completed(2);
    ASSERT_TRUE(row.child().terminal_result.has_value());
    StreamScope scope{StreamKind::Relation, 2, {}, {visible_of(1, row.child().terminal_result->serialize_canonical())}};
    const Encoded encoded = encode_in(std::move(scope), row.serialize_canonical());
    ASSERT_EQ(count_format(encoded, kResultFormat), 0u);
    TransactionDecoder decoder = decoder_of(encoded);
    const ProgramChildRelation decoded = decode_typed_child_relation(decoder, 0, encoded.root.index);
    EXPECT_EQ(decoded.serialize_canonical(), row.serialize_canonical());
}

// A visible record is admitted only as the record its text holds: the id the reference names is the id of the text.
TEST(RecordV3Typed, AVisibleTargetWhoseTextIsNotTheRecordItIsNamedAsIsRefused) {
    using namespace visible_targets;
    const auto run = record_v3_cases::run_record(record_v3_cases::first_journal());
    VisibleEntry entry = visible_of(1, run.invocation().serialize_canonical());
    entry.own_id[0] = static_cast<char>(entry.own_id[0] ^ 1);
    StreamScope scope{StreamKind::Run, 2, {std::move(entry)}, {}};
    TransactionEncoder encoder(kLimits);
    try {
        (void)encoder.add_segment(scope);
        ADD_FAILURE() << "a visible entry whose id is not its text's must be refused";
    } catch (const RecordV3Error&) {
    }
}

}  // namespace neograph::program::detail::record_v3

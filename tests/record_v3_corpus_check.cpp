#include "fixtures/record_v3_oracle.h"
#include "canonical_json.h"
#include "record_v3_schema.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include "../src/core/canonical_json.h"

#include <neograph/json.h>
#include <neograph/provider_outcome_codec.h>
#include <sqlite3.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
using namespace neograph::program::detail::record_v3;

struct ColumnSpec {
    std::string table;
    std::string column;
    std::string format;
};

std::string read_file_bytes(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        throw std::runtime_error("cannot open file: " + p.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::string quote_ident(std::string_view ident) {
    std::string out = "\"";
    for (char c : ident) {
        if (c == '"') {
            out += "\"\"";
        } else {
            out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

// The version a record text of the format names under the name the format's tables give the version field.
std::uint64_t parse_top_level_schema_version(std::string_view text, std::string_view format) {
    const auto* fmt = find_format(format);
    if (fmt == nullptr) {
        throw std::runtime_error("unregistered column format: " + std::string(format));
    }
    const std::string key(fmt->version_member);
    const auto parsed = neograph::detail::parse_json_strict(text);
    if (!parsed.is_object() || !parsed.contains(key) || !parsed[key].is_number_unsigned()) {
        throw std::runtime_error("missing unsigned version member " + key);
    }
    return parsed[key].get<unsigned long long>();
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
// Each child synthesis record embeds seven record texts in its sub-record slots and one in the
// proposal's source. ProgramRunRecord emits its embedded invocation and any pending input, pending
// effect, terminal result, and fork receipt directly without re-parsing their canonical text.
constexpr std::size_t kTextsPerChildSynthesisRecord = 8;

std::size_t embedded_record_text_count(const TypedRecord& record) {
    if (!std::holds_alternative<neograph::program::ProgramTransitionPublication>(record)) return 0;
    return std::get<neograph::program::ProgramTransitionPublication>(record)
               .child_synthesis_records.size() *
           kTextsPerChildSynthesisRecord;
}
#endif

class TempDir {
public:
    TempDir() {
#if defined(_WIN32)
        const auto pid = static_cast<unsigned long>(_getpid());
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        static unsigned long counter = 0;
        const auto base = fs::temp_directory_path();
        for (int attempt = 0; attempt < 1000; ++attempt) {
            ++counter;
            fs::path candidate = base / ("neograph-corpus-" + std::to_string(pid) + "-" + std::to_string(counter));
            std::error_code ec;
            if (fs::create_directory(candidate, ec)) {
                path_ = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("failed to create temporary directory");
    }
    ~TempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(path_, ec);
        }
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    [[nodiscard]] const fs::path& path() const noexcept { return path_; }

private:
    fs::path path_;
};

void verify_module_link_equal(const neograph::program::ModuleLinkReceipt& actual,
                              const neograph::program::ModuleLinkReceipt& expected) {
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.owner_scope() != expected.owner_scope() ||
        actual.parent_module_id() != expected.parent_module_id() ||
        actual.dependency_merkle_root() != expected.dependency_merkle_root() ||
        actual.child_name() != expected.child_name() ||
        actual.child_program_version_id() != expected.child_program_version_id() ||
        actual.child_bundle_id() != expected.child_bundle_id() ||
        actual.child_input_contract_fingerprint() != expected.child_input_contract_fingerprint() ||
        actual.child_output_contract_fingerprint() != expected.child_output_contract_fingerprint() ||
        actual.granted_capabilities() != expected.granted_capabilities() ||
        actual.granted_effects() != expected.granted_effects() ||
        actual.budget() != expected.budget() ||
        actual.minimum_execution_guarantee() != expected.minimum_execution_guarantee()) {
        throw std::runtime_error("typed ModuleLinkReceipt differs from parsed receipt");
    }
}

void verify_child_relation_head_equal(const neograph::program::ProgramChildRelationHead& actual,
                                      const neograph::program::ProgramChildRelationHead& expected) {
    const auto& ad = actual.data();
    const auto& ed = expected.data();
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.epoch() != expected.epoch() ||
        actual.count() != expected.count() ||
        actual.open_count() != expected.open_count() ||
        actual.committed_budget() != expected.committed_budget() ||
        actual.closed() != expected.closed() ||
        ad.owner_scope != ed.owner_scope ||
        ad.parent_run_id != ed.parent_run_id ||
        ad.epoch != ed.epoch ||
        ad.count != ed.count ||
        ad.open_count != ed.open_count ||
        ad.committed_budget != ed.committed_budget ||
        ad.closed != ed.closed ||
        ad.closed_by != ed.closed_by) {
        throw std::runtime_error("typed ProgramChildRelationHead differs from parsed head");
    }
}

void verify_run_lineage_equal(const neograph::program::ProgramRunLineage& actual,
                              const neograph::program::ProgramRunLineage& expected) {
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.owner_scope() != expected.owner_scope() ||
        actual.lineage_id() != expected.lineage_id() ||
        actual.root_run_id() != expected.root_run_id() ||
        actual.active_generation() != expected.active_generation() ||
        actual.active_generation_id() != expected.active_generation_id() ||
        actual.active_run_record_id() != expected.active_run_record_id() ||
        actual.active_journal_head() != expected.active_journal_head() ||
        actual.remaining_budget() != expected.remaining_budget() ||
        actual.inflight_reservation() != expected.inflight_reservation() ||
        actual.predecessor_head_id() != expected.predecessor_head_id() ||
        actual.created_at_ms() != expected.created_at_ms() ||
        actual.updated_at_ms() != expected.updated_at_ms() ||
        actual.committed_descendant_budget() != expected.committed_descendant_budget()) {
        throw std::runtime_error("typed ProgramRunLineage differs from parsed lineage");
    }
}

void verify_run_generation_equal(const neograph::program::ProgramRunGeneration& actual,
                                 const neograph::program::ProgramRunGeneration& expected) {
    const auto actual_rep   = actual.replacement_receipt();
    const auto expected_rep = expected.replacement_receipt();
    const auto actual_gm    = actual.graph_migration_receipt();
    const auto expected_gm  = expected.graph_migration_receipt();
    const auto actual_tr    = actual.runtime_state_transfer_receipt();
    const auto expected_tr  = expected.runtime_state_transfer_receipt();
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.owner_scope() != expected.owner_scope() ||
        actual.lineage_id() != expected.lineage_id() ||
        actual.generation() != expected.generation() ||
        actual.run_id() != expected.run_id() ||
        actual.program_version_id() != expected.program_version_id() ||
        actual.bundle_id() != expected.bundle_id() ||
        actual.initial_run_record_id() != expected.initial_run_record_id() ||
        actual.initial_journal_head() != expected.initial_journal_head() ||
        actual.predecessor_generation_id() != expected.predecessor_generation_id() ||
        actual.created_at_ms() != expected.created_at_ms() ||
        actual.child_depth() != expected.child_depth() ||
        actual_rep.has_value() != expected_rep.has_value() ||
        (actual_rep.has_value() &&
         actual_rep->serialize_canonical() != expected_rep->serialize_canonical()) ||
        actual_gm.has_value() != expected_gm.has_value() ||
        (actual_gm.has_value() &&
         actual_gm->serialize_canonical() != expected_gm->serialize_canonical()) ||
        actual_tr.has_value() != expected_tr.has_value() ||
        (actual_tr.has_value() &&
         actual_tr->serialize_canonical() != expected_tr->serialize_canonical())) {
        throw std::runtime_error("typed ProgramRunGeneration differs from parsed generation");
    }
}

bool json_bytes_equal(const neograph::json& a, const neograph::json& b) {
    return neograph::detail::canonical_json_bytes(a) == neograph::detail::canonical_json_bytes(b);
}

void verify_child_relation_equal(const neograph::program::ProgramChildRelation& actual,
                                 const neograph::program::ProgramChildRelation& expected) {
    const auto& ad = actual.data();
    const auto& ed = expected.data();
    const auto& ac = actual.child();
    const auto& ec = expected.child();
    const bool  same_result = ac.terminal_result.has_value() == ec.terminal_result.has_value() &&
                             (!ac.terminal_result.has_value() ||
                              ac.terminal_result->serialize_canonical() ==
                                  ec.terminal_result->serialize_canonical());
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        ad.owner_scope != ed.owner_scope || ad.parent_run_id != ed.parent_run_id ||
        ad.ordinal != ed.ordinal || ad.row_version != ed.row_version ||
        actual.is_open() != expected.is_open() || ac.child_run_id != ec.child_run_id ||
        ac.link_id != ec.link_id || ac.link_receipt != ec.link_receipt || ac.state != ec.state ||
        ac.terminal_generation != ec.terminal_generation ||
        ac.invocation.parent_run_id != ec.invocation.parent_run_id ||
        ac.invocation.child_depth != ec.invocation.child_depth ||
        ac.invocation.trace_id != ec.invocation.trace_id ||
        ac.invocation.granted_budget != ec.invocation.granted_budget ||
        !json_bytes_equal(ac.invocation.input, ec.invocation.input) || !same_result) {
        throw std::runtime_error("typed ProgramChildRelation differs from parsed relation");
    }
}

void verify_run_record_equal(const neograph::program::ProgramRunRecord& actual,
                             const neograph::program::ProgramRunRecord& expected) {
    const auto actual_settled   = actual.settled_branches();
    const auto expected_settled = expected.settled_branches();
    const auto actual_input     = actual.pending_input();
    const auto expected_input   = expected.pending_input();
    const auto actual_effect    = actual.pending_effect();
    const auto expected_effect  = expected.pending_effect();
    const auto actual_terminal  = actual.terminal_result();
    const auto expected_terminal = expected.terminal_result();
    const auto actual_fork      = actual.fork_receipt();
    const auto expected_fork    = expected.fork_receipt();
    const auto same_json = [](const std::optional<neograph::json>& a,
                              const std::optional<neograph::json>& b) {
        return a.has_value() == b.has_value() &&
               (!a.has_value() || json_bytes_equal(*a, *b));
    };
    const bool same_result = actual_terminal.has_value() == expected_terminal.has_value() &&
                             (!actual_terminal.has_value() ||
                              actual_terminal->serialize_canonical() ==
                                  expected_terminal->serialize_canonical());
    const bool same_input = actual_input.has_value() == expected_input.has_value() &&
                            (!actual_input.has_value() ||
                             actual_input->serialize_canonical() ==
                                 expected_input->serialize_canonical());
    const bool same_effect = actual_effect.has_value() == expected_effect.has_value() &&
                             (!actual_effect.has_value() ||
                              actual_effect->serialize_canonical() ==
                                  expected_effect->serialize_canonical());
    const bool same_fork = actual_fork.has_value() == expected_fork.has_value() &&
                           (!actual_fork.has_value() ||
                            actual_fork->serialize_canonical() ==
                                expected_fork->serialize_canonical());
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.owner_scope() != expected.owner_scope() || actual.run_id() != expected.run_id() ||
        actual.logical_run_id() != expected.logical_run_id() ||
        actual.program_version_id() != expected.program_version_id() ||
        actual.bundle_id() != expected.bundle_id() ||
        actual.binding_fingerprint() != expected.binding_fingerprint() ||
        actual.child_depth() != expected.child_depth() ||
        !(actual.continuation() == expected.continuation()) ||
        actual.remaining_budget() != expected.remaining_budget() ||
        actual.exact_checkpoint() != expected.exact_checkpoint() ||
        actual.exact_checkpoint_content_id() != expected.exact_checkpoint_content_id() ||
        actual.attempt_resume() != expected.attempt_resume() ||
        actual.journal_head() != expected.journal_head() ||
        actual.event_sequence() != expected.event_sequence() ||
        actual.effect_sequence() != expected.effect_sequence() ||
        actual.created_at_ms() != expected.created_at_ms() ||
        actual.updated_at_ms() != expected.updated_at_ms() ||
        actual.fork_source_run_id() != expected.fork_source_run_id() ||
        actual.fork_source_program_version_id() !=
            expected.fork_source_program_version_id() ||
        actual.fork_source_checkpoint_id() != expected.fork_source_checkpoint_id() ||
        actual.recorded_binding_set_fingerprint() !=
            expected.recorded_binding_set_fingerprint() ||
        !(actual.invocation() == expected.invocation()) ||
        !(actual.legacy_children_for_migration() ==
          expected.legacy_children_for_migration()) ||
        !same_json(actual_settled, expected_settled) || !same_input || !same_effect ||
        !same_result || !same_fork) {
        throw std::runtime_error("typed ProgramRunRecord differs from parsed record");
    }
}

void verify_publication_equal(
    const neograph::program::ProgramTransitionPublication& actual,
    const neograph::program::ProgramTransitionPublication& expected) {
    const auto same_optional = [](const auto& a, const auto& b) {
        return a.has_value() == b.has_value();
    };
    if (actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.run_record.id() != expected.run_record.id() ||
        actual.journal_record.id != expected.journal_record.id ||
        actual.events.size() != expected.events.size() ||
        actual.effects.size() != expected.effects.size() ||
        actual.commands.size() != expected.commands.size() ||
        !same_optional(actual.migration_plan, expected.migration_plan) ||
        !same_optional(actual.run_generation, expected.run_generation) ||
        !same_optional(actual.run_lineage, expected.run_lineage) ||
        !same_optional(actual.fork_source_lineage, expected.fork_source_lineage) ||
        !same_optional(actual.context_publication, expected.context_publication) ||
        actual.hook_outbox_entries.size() != expected.hook_outbox_entries.size() ||
        actual.child_synthesis_records.size() != expected.child_synthesis_records.size() ||
        !same_optional(actual.recorded_replay_source, expected.recorded_replay_source) ||
        !same_optional(actual.recorded_replay_source_lineage,
                       expected.recorded_replay_source_lineage) ||
        !same_optional(actual.child_relations, expected.child_relations)) {
        throw std::runtime_error(
            "typed ProgramTransitionPublication differs from parsed publication");
    }
}

bool typed_graph_event_equal(const neograph::graph::TypedGraphEvent& actual,
                             const neograph::graph::TypedGraphEvent& expected) {
    if (actual.index() != expected.index()) {
        return false;
    }
    if (const auto* a = std::get_if<neograph::graph::NodeStartEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::NodeStartEvent>(expected);
        return a->node_name == e.node_name && a->retry_attempt == e.retry_attempt &&
               json_bytes_equal(a->data, e.data);
    }
    if (const auto* a = std::get_if<neograph::graph::NodeEndEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::NodeEndEvent>(expected);
        return a->node_name == e.node_name && a->command_goto == e.command_goto &&
               a->send_count == e.send_count && json_bytes_equal(a->data, e.data);
    }
    if (const auto* a = std::get_if<neograph::graph::LlmTokenEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::LlmTokenEvent>(expected);
        return a->node_name == e.node_name && a->token == e.token;
    }
    if (const auto* a = std::get_if<neograph::graph::ChannelWriteEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::ChannelWriteEvent>(expected);
        return a->node_name == e.node_name && a->channel == e.channel &&
               json_bytes_equal(a->value, e.value);
    }
    if (const auto* a = std::get_if<neograph::graph::StateSnapshotEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::StateSnapshotEvent>(expected);
        return json_bytes_equal(a->state, e.state);
    }
    if (const auto* a = std::get_if<neograph::graph::RoutingEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::RoutingEvent>(expected);
        return a->command_goto == e.command_goto && a->next_nodes == e.next_nodes &&
               a->step == e.step && json_bytes_equal(a->data, e.data);
    }
    if (const auto* a = std::get_if<neograph::graph::SendDispatchEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::SendDispatchEvent>(expected);
        if (a->sends.size() != e.sends.size()) {
            return false;
        }
        for (std::size_t i = 0; i < a->sends.size(); ++i) {
            if (a->sends[i].target_node != e.sends[i].target_node ||
                !json_bytes_equal(a->sends[i].input, e.sends[i].input) ||
                a->sends[i].source_node != e.sends[i].source_node) {
                return false;
            }
        }
        return true;
    }
    if (const auto* a = std::get_if<neograph::graph::InterruptEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::InterruptEvent>(expected);
        return a->node_name == e.node_name && a->phase == e.phase &&
               a->checkpoint_id == e.checkpoint_id && json_bytes_equal(a->data, e.data);
    }
    if (const auto* a = std::get_if<neograph::graph::ErrorEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::ErrorEvent>(expected);
        return a->node_name == e.node_name && a->message == e.message &&
               json_bytes_equal(a->data, e.data);
    }
    if (const auto* a = std::get_if<neograph::graph::RawGraphEvent>(&actual)) {
        const auto& e = std::get<neograph::graph::RawGraphEvent>(expected);
        return a->event.type == e.event.type && a->event.node_name == e.event.node_name &&
               json_bytes_equal(a->event.data, e.event.data);
    }
    return false;
}

void verify_event_equal(const neograph::program::ProgramEvent& actual,
                        const neograph::program::ProgramEvent& expected) {
    bool payload_equal = actual.payload.index() == expected.payload.index();
    if (payload_equal) {
        if (const auto* a = std::get_if<neograph::program::ProgramStartedEvent>(&actual.payload)) {
            payload_equal = (*a == std::get<neograph::program::ProgramStartedEvent>(expected.payload));
        } else if (const auto* a = std::get_if<neograph::graph::TypedGraphEvent>(&actual.payload)) {
            payload_equal = typed_graph_event_equal(
                *a, std::get<neograph::graph::TypedGraphEvent>(expected.payload));
        } else if (const auto* a = std::get_if<neograph::program::ProgramEmitEvent>(&actual.payload)) {
            const auto& e = std::get<neograph::program::ProgramEmitEvent>(expected.payload);
            payload_equal = (a->operation_id == e.operation_id && json_bytes_equal(a->value, e.value));
        } else if (const auto* a =
                       std::get_if<neograph::program::ProgramCheckpointEvent>(&actual.payload)) {
            payload_equal =
                (*a == std::get<neograph::program::ProgramCheckpointEvent>(expected.payload));
        } else if (const auto* a =
                       std::get_if<neograph::program::ProgramTerminalEvent>(&actual.payload)) {
            payload_equal = (*a == std::get<neograph::program::ProgramTerminalEvent>(expected.payload));
        } else if (const auto* a =
                       std::get_if<neograph::program::ProgramOperationEvent>(&actual.payload)) {
            payload_equal =
                (*a == std::get<neograph::program::ProgramOperationEvent>(expected.payload));
        }
    }
    if (actual.id != expected.id ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.sequence != expected.sequence ||
        actual.timestamp_ms != expected.timestamp_ms ||
        actual.run_id != expected.run_id ||
        actual.program_version_id != expected.program_version_id ||
        actual.bundle_id != expected.bundle_id ||
        actual.operation_id != expected.operation_id ||
        actual.core_generation_id != expected.core_generation_id ||
        actual.core_run_id != expected.core_run_id ||
        actual.trace_id != expected.trace_id ||
        actual.attempt != expected.attempt ||
        actual.kind != expected.kind ||
        !payload_equal) {
        throw std::runtime_error("typed ProgramEvent differs from parsed event");
    }
}

void verify_run_invocation_equal(const neograph::program::RunInvocation& actual,
                                 const neograph::program::RunInvocation& expected) {
    if (actual.canonical_identity() != expected.canonical_identity() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.protocol_revision != expected.protocol_revision ||
        actual.owner_scope != expected.owner_scope ||
        actual.agent_id != expected.agent_id ||
        actual.program_version_id != expected.program_version_id ||
        actual.run_id != expected.run_id ||
        actual.parent_run_id != expected.parent_run_id ||
        actual.budget != expected.budget ||
        !json_bytes_equal(actual.input, expected.input) ||
        actual.message_sequence != expected.message_sequence ||
        actual.idempotency_key != expected.idempotency_key ||
        actual.correlation_id != expected.correlation_id ||
        actual.artifact != expected.artifact ||
        actual.selected_activation.has_value() != expected.selected_activation.has_value() ||
        (actual.selected_activation.has_value() &&
         actual.selected_activation->serialize_canonical() !=
             expected.selected_activation->serialize_canonical()) ||
        !(actual == expected)) {
        throw std::runtime_error("typed RunInvocation differs from parsed invocation");
    }
}

void verify_result_equal(const neograph::program::ProgramResult& actual,
                         const neograph::program::ProgramResult& expected) {
    if (actual.id() != expected.id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.status() != expected.status() ||
        actual.run_id() != expected.run_id() ||
        actual.program_version_id() != expected.program_version_id() ||
        actual.bundle_id() != expected.bundle_id() ||
        actual.operation_id() != expected.operation_id() ||
        actual.attempt() != expected.attempt() ||
        !json_bytes_equal(actual.output(), expected.output()) ||
        actual.usage() != expected.usage() ||
        actual.remaining_budget() != expected.remaining_budget() ||
        actual.checkpoint() != expected.checkpoint() ||
        actual.execution_trace() != expected.execution_trace() ||
        actual.monetary_records() != expected.monetary_records()) {
        throw std::runtime_error("typed ProgramResult scalar/list members differ from parsed result");
    }

    const auto actual_interrupt   = actual.interrupt();
    const auto expected_interrupt = expected.interrupt();
    if (actual_interrupt.has_value() != expected_interrupt.has_value()) {
        throw std::runtime_error("typed ProgramResult interrupt presence differs");
    }
    if (actual_interrupt.has_value()) {
        if (actual_interrupt->core_node != expected_interrupt->core_node ||
            !json_bytes_equal(actual_interrupt->value, expected_interrupt->value) ||
            actual_interrupt->pending_input != expected_interrupt->pending_input ||
            actual_interrupt->pending_effect != expected_interrupt->pending_effect) {
            throw std::runtime_error("typed ProgramResult interrupt differs");
        }
    }

    std::optional<std::string> expected_failure_error;
    std::optional<neograph::program::ProgramFailure> expected_failure;
    try {
        expected_failure = expected.failure();
    } catch (const std::invalid_argument& err) {
        expected_failure_error = err.what();
    }
    if (expected_failure_error.has_value()) {
        bool caught = false;
        try {
            (void)actual.failure();
        } catch (const std::invalid_argument& err) {
            caught = (std::string(err.what()) == *expected_failure_error);
        }
        if (!caught) {
            throw std::runtime_error("typed ProgramResult unresolved failure error differs");
        }
    } else {
        const auto actual_failure = actual.failure();
        if (actual_failure != expected_failure) {
            throw std::runtime_error("typed ProgramResult failure differs");
        }
        if (actual_failure.has_value()) {
            if (static_cast<bool>(actual_failure->provider_outcome) !=
                static_cast<bool>(expected_failure->provider_outcome)) {
                throw std::runtime_error("typed ProgramResult provider_outcome presence differs");
            }
            if (expected_failure->provider_outcome &&
                !json_bytes_equal(
                    neograph::provider_codec::observe_outcome(*actual_failure->provider_outcome),
                    neograph::provider_codec::observe_outcome(*expected_failure->provider_outcome))) {
                throw std::runtime_error("typed ProgramResult provider_outcome differs");
            }
        }
    }

    const auto& actual_auth   = actual.provider_budget_authority();
    const auto& expected_auth = expected.provider_budget_authority();
    if (actual_auth.has_value() != expected_auth.has_value()) {
        throw std::runtime_error("typed ProgramResult provider_budget_authority presence differs");
    }
    if (actual_auth.has_value()) {
        if (actual_auth->charged != expected_auth->charged ||
            actual_auth->reserved != expected_auth->reserved ||
            actual_auth->provider_effects != expected_auth->provider_effects ||
            actual_auth->has_report != expected_auth->has_report ||
            !json_bytes_equal(neograph::provider_codec::encode_usage(actual_auth->reports),
                              neograph::provider_codec::encode_usage(expected_auth->reports))) {
            throw std::runtime_error("typed ProgramResult provider_budget_authority differs");
        }
    }
}

bool optional_json_equal(const std::optional<neograph::json>& actual,
                         const std::optional<neograph::json>& expected) {
    if (actual.has_value() != expected.has_value()) {
        return false;
    }
    return !actual.has_value() || json_bytes_equal(*actual, *expected);
}

void verify_command_journal_entry_equal(
    const neograph::program::ProgramJavaScriptCommandJournalEntry& actual,
    const neograph::program::ProgramJavaScriptCommandJournalEntry& expected) {
    if (actual.id() != expected.id() ||
        actual.coordinate_id() != expected.coordinate_id() ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.sequence() != expected.sequence() ||
        actual.bundle_id() != expected.bundle_id() ||
        actual.command_ordinal() != expected.command_ordinal() ||
        actual.command() != expected.command() ||
        actual.effect_identity() != expected.effect_identity() ||
        !optional_json_equal(actual.terminal_result(), expected.terminal_result()) ||
        !optional_json_equal(actual.settled_members(), expected.settled_members()) ||
        !optional_json_equal(actual.await_started_at(), expected.await_started_at()) ||
        actual.pending() != expected.pending() ||
        actual.completed() != expected.completed()) {
        throw std::runtime_error(
            "typed ProgramJavaScriptCommandJournalEntry differs from parsed entry");
    }
}

void verify_journal_record_equal(const neograph::program::ProgramJournalRecord& actual,
                                 const neograph::program::ProgramJournalRecord& expected) {
    if (actual.id != expected.id ||
        actual.serialize_canonical() != expected.serialize_canonical() ||
        actual.previous_id != expected.previous_id || actual.run_id != expected.run_id ||
        actual.program_version_id != expected.program_version_id ||
        actual.bundle_id != expected.bundle_id || actual.sequence != expected.sequence ||
        !(actual.continuation == expected.continuation) ||
        actual.remaining_budget != expected.remaining_budget ||
        actual.inflight_reservation != expected.inflight_reservation ||
        actual.core_checkpoint != expected.core_checkpoint ||
        actual.timestamp_ms != expected.timestamp_ms) {
        throw std::runtime_error("typed ProgramJournalRecord differs from parsed record");
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string columns_path;
    std::string expect_cells_path;
    std::optional<std::size_t> max_depth;
    bool parse_only = false;
    bool typed_mode = false;
    std::vector<std::string> db_paths;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--columns") {
            if (i + 1 >= argc) return 2;
            columns_path = argv[++i];
        } else if (arg == "--expect-cells") {
            if (i + 1 >= argc) return 2;
            expect_cells_path = argv[++i];
        } else if (arg == "--max-depth") {
            if (i + 1 >= argc) return 2;
            const std::string val(argv[++i]);
            if (val.empty()) return 2;
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(val.c_str(), &end, 10);
            if (end == nullptr || *end != '\0') return 2;
            max_depth = static_cast<std::size_t>(parsed);
        } else if (arg == "--parse-only") {
            parse_only = true;
        } else if (arg == "--typed") {
            typed_mode = true;
        } else if (arg == "--db") {
            if (i + 1 >= argc) return 2;
            while (i + 1 < argc && std::string_view(argv[i + 1]).substr(0, 2) != "--") {
                db_paths.emplace_back(argv[++i]);
            }
        } else {
            return 2;
        }
    }

    if (columns_path.empty() || !max_depth.has_value() || db_paths.empty() ||
        (parse_only && typed_mode)) {
        return 2;
    }

    std::vector<ColumnSpec> columns;
    try {
        const auto doc = neograph::json::parse(read_file_bytes(columns_path));
        if (!doc.is_object() || !doc.contains("columns") || !doc["columns"].is_array()) {
            return 2;
        }
        for (const auto& item : doc["columns"]) {
            if (!item.is_object() || !item.contains("table") || !item.contains("column") || !item.contains("format")) {
                return 2;
            }
            columns.push_back(ColumnSpec{
                item["table"].get<std::string>(),
                item["column"].get<std::string>(),
                item["format"].get<std::string>(),
            });
        }
    } catch (...) {
        return 2;
    }

    neograph::json expected_cells;
    if (!expect_cells_path.empty()) {
        try {
            const auto doc = neograph::json::parse(read_file_bytes(expect_cells_path));
            if (!doc.is_object() || !doc.contains("cells") || !doc["cells"].is_object()) {
                return 2;
            }
            expected_cells = doc["cells"];
        } catch (...) {
            return 2;
        }
    }

    std::map<std::string, std::uint64_t> cell_counts;
    std::map<std::string, std::uint64_t> entry_counts;
    std::vector<std::string> failures;

    for (std::size_t db_idx = 0; db_idx < db_paths.size(); ++db_idx) {
        const fs::path orig_db(db_paths[db_idx]);
        const std::string db_label = orig_db.filename().string();
        try {
            TempDir temp_dir;
            const fs::path copied_db = temp_dir.path() / ("copy_" + std::to_string(db_idx) + "_" + db_label);
            fs::copy_file(orig_db, copied_db, fs::copy_options::overwrite_existing);

            sqlite3* db = nullptr;
            if (sqlite3_open_v2(copied_db.string().c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
                std::string msg = db ? sqlite3_errmsg(db) : "sqlite3_open_v2 failed";
                if (db) sqlite3_close(db);
                failures.push_back(db_label + ": " + msg);
                continue;
            }

            struct DbCloser {
                sqlite3* handle = nullptr;
                ~DbCloser() {
                    if (handle) sqlite3_close(handle);
                }
            } closer{db};

            std::map<std::string, bool> existing_tables;
            {
                sqlite3_stmt* stmt = nullptr;
                const char* sql = "SELECT name FROM sqlite_master WHERE type='table'";
                if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
                    while (sqlite3_step(stmt) == SQLITE_ROW) {
                        const auto* blob = sqlite3_column_blob(stmt, 0);
                        const int len = sqlite3_column_bytes(stmt, 0);
                        if (blob && len > 0) {
                            existing_tables[std::string(static_cast<const char*>(blob), static_cast<std::size_t>(len))] = true;
                        }
                    }
                }
                sqlite3_finalize(stmt);
            }

            for (const auto& col : columns) {
                if (existing_tables.find(col.table) == existing_tables.end()) {
                    continue;
                }
                const std::string sql = "SELECT rowid, " + quote_ident(col.column) + " FROM " +
                                        quote_ident(col.table) + " WHERE " + quote_ident(col.column) +
                                        " IS NOT NULL ORDER BY rowid";
                sqlite3_stmt* statement = nullptr;
                const int prepared = sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr);
                if (prepared != SQLITE_OK) {
                    failures.push_back(db_label + ":" + col.table + "." + col.column + ": " + sqlite3_errmsg(db));
                    sqlite3_finalize(statement);
                    continue;
                }
                while (sqlite3_step(statement) == SQLITE_ROW) {
                    const sqlite3_int64 rowid = sqlite3_column_int64(statement, 0);
                    const auto* blob = sqlite3_column_blob(statement, 1);
                    const int bytes_len = sqlite3_column_bytes(statement, 1);
                    const std::string cell =
                        blob ? std::string(static_cast<const char*>(blob), static_cast<std::size_t>(bytes_len))
                             : std::string();
                    const std::string prefix = db_label + ":" + col.table + "." + col.column + " rowid " +
                                               std::to_string(rowid) + ": ";

                    try {
                        if (parse_only) {
                            const auto ver = parse_top_level_schema_version(cell, col.format);
                            ++cell_counts[col.format + "/v" + std::to_string(ver)];
                            const auto outcome = record_v3_oracle::todays_parse(col.format, cell);
                            if (outcome.canonical != cell) {
                                throw std::runtime_error("oracle canonical bytes differ from cell");
                            }
                        } else {
                            TransactionEncoder encoder(RecordLimits{*max_depth});
                            std::vector<StreamScope> scopes;
                            std::map<StreamKind, std::size_t> seg_by_kind;
                            const auto segment_of_kind = [&](StreamKind kind) -> std::optional<std::size_t> {
                                auto it = seg_by_kind.find(kind);
                                if (it != seg_by_kind.end()) {
                                    return it->second;
                                }
                                StreamScope sc{kind, 1, {}, {}};
                                const std::size_t idx = encoder.add_segment(sc);
                                scopes.push_back(std::move(sc));
                                seg_by_kind[kind] = idx;
                                return idx;
                            };

                            // The record's stream, from the format the cell's column holds; the cell is checked against
                            // the format below.
                            const FormatEntry* const column_format = find_format(col.format);
                            if (column_format == nullptr) {
                                throw std::runtime_error("column format is not registered");
                            }
                            const std::size_t root_segment = *segment_of_kind(column_format->owning_stream);
                            const EntryRef own_ref = encoder.add_record_tree(root_segment, cell, segment_of_kind);
                            const auto all_entries = encoder.finish();

                            const auto& own_entry = all_entries[own_ref.segment][own_ref.index];
                            const auto* own_fmt = find_format_code(static_cast<std::uint32_t>(own_entry.format_code));
                            if (own_fmt == nullptr || own_fmt->format != col.format) {
                                throw std::runtime_error("cell format does not match column format");
                            }
                            if (parse_top_level_schema_version(cell, col.format) != own_entry.storage_schema_version) {
                                throw std::runtime_error("parse_top_level_schema_version mismatch");
                            }
                            ++cell_counts[std::string(own_fmt->format) + "/v" +
                                          std::to_string(own_entry.storage_schema_version)];

                            for (const auto& seg_entries : all_entries) {
                                for (const auto& e : seg_entries) {
                                    const auto* f = find_format_code(static_cast<std::uint32_t>(e.format_code));
                                    if (f != nullptr) {
                                        ++entry_counts[std::string(f->format) + "/v" +
                                                       std::to_string(e.storage_schema_version)];
                                    }
                                }
                            }

                            TransactionDecoder decoder(RecordLimits{*max_depth});
                            TransactionDecoder typed_decoder(RecordLimits{*max_depth});
                            for (std::size_t s = 0; s < all_entries.size(); ++s) {
                                (void)decoder.add_segment(scopes[s], all_entries[s], encoder.peers(s));
                                if (typed_mode) {
                                    (void)typed_decoder.add_segment(scopes[s], all_entries[s], encoder.peers(s));
                                }
                            }

                            const std::string own_rebuilt = decoder.rebuild_and_verify(own_ref.segment, own_ref.index);
                            if (own_rebuilt != cell) {
                                throw std::runtime_error("rebuilt cell text differs from stored cell");
                            }

                            for (std::size_t s = 0; s < all_entries.size(); ++s) {
                                for (std::size_t i = 0; i < all_entries[s].size(); ++i) {
                                    const std::string rebuilt = decoder.rebuild_and_verify(s, i);
                                    const auto& e = all_entries[s][i];
                                    const auto* fmt = find_format_code(static_cast<std::uint32_t>(e.format_code));
                                    if (fmt == nullptr) {
                                        throw std::runtime_error("unknown format code on entry");
                                    }
                                    const auto outcome = record_v3_oracle::todays_parse(fmt->format, rebuilt);
                                    if (outcome.canonical != rebuilt) {
                                        throw std::runtime_error("oracle canonical text differs from rebuilt text");
                                    }
                                    if (fmt->own_id) {
                                        if (!e.own_id.has_value() || outcome.id != own_id_text(*e.own_id)) {
                                            throw std::runtime_error("oracle id differs from entry own_id");
                                        }
                                    }
                                    if (typed_mode) {
#if defined(NEOGRAPH_PROGRAM_TESTING)
                                        neograph::program::detail::reset_record_json_parse_count();
#endif
                                        const TypedRecord typed = decode_typed(typed_decoder, s, i);
#if defined(NEOGRAPH_PROGRAM_TESTING)
                                        if (neograph::program::detail::record_json_parse_count() !=
                                            embedded_record_text_count(typed)) {
                                            throw std::runtime_error(
                                                "typed decode parsed an unexpected number of record JSON texts");
                                        }
#endif
                                        if (const auto* not_yet = std::get_if<NotYetTyped>(&typed)) {
                                            if (is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error("typed format returned NotYetTyped");
                                            }
                                            if (not_yet->format_code != fmt->code ||
                                                not_yet->format != fmt->format ||
                                                not_yet->storage_schema_version != e.storage_schema_version) {
                                                throw std::runtime_error("NotYetTyped metadata mismatch");
                                            }
                                        } else if (const auto* link =
                                                       std::get_if<neograph::program::ModuleLinkReceipt>(&typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error("untyped format returned ModuleLinkReceipt");
                                            }
                                            if (link->serialize_canonical() != outcome.canonical ||
                                                link->id() != outcome.id) {
                                                throw std::runtime_error("typed ModuleLinkReceipt differs from oracle");
                                            }
                                            verify_module_link_equal(
                                                *link, neograph::program::ModuleLinkReceipt::parse(rebuilt));
                                        } else if (const auto* head =
                                                       std::get_if<neograph::program::ProgramChildRelationHead>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramChildRelationHead");
                                            }
                                            if (head->serialize_canonical() != outcome.canonical ||
                                                head->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramChildRelationHead differs from oracle");
                                            }
                                            verify_child_relation_head_equal(
                                                *head,
                                                neograph::program::ProgramChildRelationHead::parse(rebuilt));
                                        } else if (const auto* lineage =
                                                       std::get_if<neograph::program::ProgramRunLineage>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramRunLineage");
                                            }
                                            if (lineage->serialize_canonical() != outcome.canonical ||
                                                lineage->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramRunLineage differs from oracle");
                                            }
                                            verify_run_lineage_equal(
                                                *lineage,
                                                neograph::program::ProgramRunLineage::parse(rebuilt));
                                        } else if (const auto* gen =
                                                       std::get_if<neograph::program::ProgramRunGeneration>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramRunGeneration");
                                            }
                                            if (gen->serialize_canonical() != outcome.canonical ||
                                                gen->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramRunGeneration differs from oracle");
                                            }
                                            verify_run_generation_equal(
                                                *gen,
                                                neograph::program::ProgramRunGeneration::parse(rebuilt));
                                        } else if (const auto* ev =
                                                       std::get_if<neograph::program::ProgramEvent>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramEvent");
                                            }
                                            if (ev->serialize_canonical() != outcome.canonical ||
                                                ev->id != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramEvent differs from oracle");
                                            }
                                            verify_event_equal(
                                                *ev,
                                                neograph::program::ProgramEvent::parse(rebuilt));
                                        } else if (const auto* inv =
                                                       std::get_if<neograph::program::RunInvocation>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned RunInvocation");
                                            }
                                            if (inv->serialize_canonical() != outcome.canonical ||
                                                inv->canonical_identity() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed RunInvocation differs from oracle");
                                            }
                                            verify_run_invocation_equal(
                                                *inv,
                                                neograph::program::RunInvocation::parse(rebuilt));
                                        } else if (const auto* res =
                                                       std::get_if<neograph::program::ProgramResult>(
                                                           &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramResult");
                                            }
                                            if (res->serialize_canonical() != outcome.canonical ||
                                                res->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramResult differs from oracle");
                                            }
                                            verify_result_equal(
                                                *res,
                                                neograph::program::ProgramResult::parse(rebuilt));
                                        } else if (
                                            const auto* cmd_entry = std::get_if<
                                                neograph::program::ProgramJavaScriptCommandJournalEntry>(
                                                &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned "
                                                    "ProgramJavaScriptCommandJournalEntry");
                                            }
                                            if (cmd_entry->serialize_canonical() !=
                                                    outcome.canonical ||
                                                cmd_entry->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramJavaScriptCommandJournalEntry "
                                                    "differs from oracle");
                                            }
                                            verify_command_journal_entry_equal(
                                                *cmd_entry,
                                                neograph::program::
                                                    ProgramJavaScriptCommandJournalEntry::parse(
                                                        rebuilt));
                                        } else if (
                                            const auto* journal = std::get_if<
                                                neograph::program::ProgramJournalRecord>(&typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramJournalRecord");
                                            }
                                            if (journal->serialize_canonical() !=
                                                    outcome.canonical ||
                                                journal->id != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramJournalRecord differs from oracle");
                                            }
                                            verify_journal_record_equal(
                                                *journal,
                                                neograph::program::ProgramJournalRecord::parse(
                                                    rebuilt));
                                        } else if (
                                            const auto* relation = std::get_if<
                                                neograph::program::ProgramChildRelation>(&typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramChildRelation");
                                            }
                                            if (relation->serialize_canonical() !=
                                                    outcome.canonical ||
                                                relation->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramChildRelation differs from oracle");
                                            }
                                            verify_child_relation_equal(
                                                *relation,
                                                neograph::program::ProgramChildRelation::parse(
                                                    rebuilt));
                                        } else if (
                                            const auto* run = std::get_if<
                                                neograph::program::ProgramRunRecord>(&typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned ProgramRunRecord");
                                            }
                                            if (run->serialize_canonical() != outcome.canonical ||
                                                run->id() != outcome.id) {
                                                throw std::runtime_error(
                                                    "typed ProgramRunRecord differs from oracle");
                                            }
                                            verify_run_record_equal(
                                                *run,
                                                neograph::program::ProgramRunRecord::parse(
                                                    rebuilt));
                                        } else if (
                                            const auto* publication = std::get_if<
                                                neograph::program::ProgramTransitionPublication>(
                                                &typed)) {
                                            if (!is_typed_format_code(fmt->code)) {
                                                throw std::runtime_error(
                                                    "untyped format returned "
                                                    "ProgramTransitionPublication");
                                            }
                                            const auto parsed =
                                                neograph::program::ProgramTransitionPublication::
                                                    parse(rebuilt);
                                            verify_publication_equal(*publication, parsed);
                                            // A publication stored below version 5 is written as
                                            // a later version, so its own bytes are compared with
                                            // the text parser's canonical form there.
                                            if (e.storage_schema_version >= 5 &&
                                                publication->serialize_canonical() !=
                                                    outcome.canonical) {
                                                throw std::runtime_error(
                                                    "typed ProgramTransitionPublication differs "
                                                    "from oracle");
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    } catch (const std::exception& ex) {
                        failures.push_back(prefix + ex.what());
                    }
                }
                sqlite3_finalize(statement);
            }
        } catch (const std::exception& ex) {
            failures.push_back(db_label + ": " + ex.what());
        }
    }

    neograph::json cells_json = neograph::json::object();
    for (const auto& [k, v] : cell_counts) {
        cells_json[k] = neograph::json(static_cast<unsigned long long>(v));
    }
    neograph::json entries_json = neograph::json::object();
    for (const auto& [k, v] : entry_counts) {
        entries_json[k] = neograph::json(static_cast<unsigned long long>(v));
    }
    neograph::json failures_json = neograph::json::array();
    for (const auto& f : failures) {
        failures_json.push_back(f);
    }

    neograph::json report = neograph::json::object();
    report["cells"] = cells_json;
    report["entries"] = entries_json;
    report["failures"] = failures_json;

    std::cout << neograph::detail::canonical_json_bytes(report) << "\n";

    if (!failures.empty()) {
        return 1;
    }
    if (!expect_cells_path.empty() && cells_json != expected_cells) {
        return 1;
    }
    return 0;
}

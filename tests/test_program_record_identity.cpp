// Pinned identities of representative Program records (#478). A record's id
// is the SHA-256 of its canonical body, so a change in how a body is built
// that changes one byte changes an id here, and stored records would no
// longer validate. The values were produced by the record codecs before
// their bodies moved to the one-document builder.
#include <neograph/program/child_relation.h>
#include <neograph/program/command_journal.h>
#include <neograph/program/event.h>
#include <neograph/program/graph_migration.h>
#include <neograph/program/invocation.h>
#include <neograph/program/journal.h>
#include <neograph/program/lineage.h>
#include <neograph/program/run_record.h>
#include <neograph/provider_outcome_codec.h>

#include "../src/core/json_tree.h"
#include "../src/program/canonical_json.h"
#include "../src/program/record_v3_typed.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;

std::string digest(char c) {
    return "sha256:" + std::string(64, c);
}

ProgramEvent event(ProgramEventKind kind, ProgramEventPayload payload) {
    ProgramEvent value;
    value.sequence           = 7;
    value.timestamp_ms       = 1700000000123;
    value.run_id             = "run-golden";
    value.program_version_id = digest('a');
    value.bundle_id          = digest('b');
    value.operation_id       = "root";
    value.core_generation_id = digest('c');
    value.core_run_id        = program_root_core_thread_id(value.run_id, digest('c'));
    value.trace_id           = "trace-golden";
    value.attempt            = 2;
    value.kind               = kind;
    value.payload            = std::move(payload);
    return ProgramEvent::create(std::move(value));
}

ProgramEvent core(TypedGraphEvent payload) {
    return event(ProgramEventKind::Core, std::move(payload));
}

std::vector<std::pair<std::string, ProgramEvent>> events() {
    RunBudget budget{1000, 200, 300, 4, 50, 60, 2, 3, 9};
    RunBudget retries = budget;
    retries.max_node_retries = 5;
    const CoreCheckpointIdentity checkpoint{
        "main", digest('c'), program_root_core_thread_id("run-golden", digest('c')),
        "checkpoint-1", 1};
    return {
        {"started", event(ProgramEventKind::Started, ProgramStartedEvent{budget})},
        {"started_node_retries", event(ProgramEventKind::Started, ProgramStartedEvent{retries})},
        {"operation_started",
         event(ProgramEventKind::OperationStarted, ProgramOperationEvent{"call_core", digest('d')})},
        {"node_start", core(NodeStartEvent{"a", 2, json{{"k", 1}}})},
        {"node_start_bare", core(NodeStartEvent{"b", std::nullopt, json()})},
        {"node_end", core(NodeEndEvent{"a", "b", 3, json{{"x", "y"}}})},
        {"node_end_bare", core(NodeEndEvent{"a", std::nullopt, 0, json()})},
        {"llm_token", core(LlmTokenEvent{"llm", "tok\"en\n\xc3\xa9"})},
        {"channel_write", core(ChannelWriteEvent{"a", "counter", json(42)})},
        {"state_snapshot",
         core(StateSnapshotEvent{json{{"counter", -3}, {"list", json::array({1, 2.5, "s", nullptr})}}})},
        {"routing", core(RoutingEvent{"c", {"x", "y"}, 4, json{{"why", "because"}}})},
        {"routing_bare", core(RoutingEvent{std::nullopt, {}, std::nullopt, json()})},
        {"send_dispatch",
         core(SendDispatchEvent{{Send{"t1", json{{"i", 1}}, "src"}, Send{"t2", json(), ""}}})},
        {"interrupt", core(InterruptEvent{"n", "before", "cp-1", json{{"q", true}}})},
        {"interrupt_bare", core(InterruptEvent{"n", std::nullopt, std::nullopt, json()})},
        {"error", core(ErrorEvent{"n", "boom", json{{"code", 7}}})},
        {"raw", core(RawGraphEvent{GraphEvent{GraphEvent::Type::LLM_TOKEN, "raw-node", json{{"r", 1}}}})},
        {"emit",
         event(ProgramEventKind::Emit,
               ProgramEmitEvent{"emit-op", json{{"value", json::array({"a", 1, nullptr, false})}}})},
        {"checkpoint_published",
         event(ProgramEventKind::CheckpointPublished, ProgramCheckpointEvent{checkpoint})},
        {"terminal",
         event(ProgramEventKind::Terminal, ProgramTerminalEvent{ProgramTerminalStatus::Completed})},
    };
}

const std::map<std::string, std::string> kPinnedEventIds{
    {"started",
     "sha256:78b02c1c54a74476581d1002fde261330e5b6c97abc3b88a1c68a54fcb9acd63"},
    {"started_node_retries",
     "sha256:4deff3795fca0fb75782a4fb272412d6647e5681ade6cc7f19ac82dec9bfe958"},
    {"operation_started",
     "sha256:b16357c6cd9c8bdb19d1914df183cfd21bb6a832a94bb063ce3daf21fc9adf0a"},
    {"node_start",
     "sha256:a71034440d0769ee66f4e0726f605fec21297397c4ebf6754eade435abc98e8b"},
    {"node_start_bare",
     "sha256:2ac3a5a8c1a56973f137ee4b182ccdf556ec4933852c47cfcd7716a95247731b"},
    {"node_end",
     "sha256:0042b5f7e7514b253542008192aa21ee98887ac439c4ee8110ea1865ba992611"},
    {"node_end_bare",
     "sha256:74797307a0a69af2326a3c0c660355c7d316d42c11610524153178869b500b1e"},
    {"llm_token",
     "sha256:9af9017966e39824aa20162705f458cf37447a1479077391504703628239678f"},
    {"channel_write",
     "sha256:b6adf97d4a4ef9bbfcc50655a9d8e2e73df43dd63a93a428596873c541f547c9"},
    {"state_snapshot",
     "sha256:f916970e735717c1bf1f9f5ff4de80c20954030a253f59b205e969fb681f974b"},
    {"routing",
     "sha256:de8d52ef3cdaad06a633f7fea2673708cd5200ba69229bef956dc765c273935b"},
    {"routing_bare",
     "sha256:12225822ed210dba11477c932592e1720ef01291d1f7535e1d8477312a2d6f27"},
    {"send_dispatch",
     "sha256:03850a1296acc92e471f40196f6e06ac015e6d895f0dd7e1ad75849096c44d17"},
    {"interrupt",
     "sha256:e5c4ba286d5bceced034d726467bdfc863b824846516a3cbe68ace7d2f6800c2"},
    {"interrupt_bare",
     "sha256:1242f6d05267ea6fb5b58eaaf2d464db516a7428f091b0169a5e8a483b60961a"},
    {"error",
     "sha256:984c8bc38e3e9cf530b9fb34618916dbcd819a00ce37675ead4b410f7fe38152"},
    {"raw",
     "sha256:5f667316f05d047cc6f9ff187cec179feffbf56849ca343d5b836b9292a2a0e8"},
    {"emit",
     "sha256:a19f059958b5ba32a2bc50e125a5d2167db18984f9648011cfa75eb7a0f36cb6"},
    {"checkpoint_published",
     "sha256:e70513fd5c57ee7a762427fec37c15415bd7ab4fe87f705bf9f9d2971aae6199"},
    {"terminal",
     "sha256:1021c14181146323ae0196e7124152774914b9e224247a11bcf29c854e80fd33"},
};

// Records as the transition store tests build them.
RunBudget run_budget() {
    return {1000, 100, 100, 1, 1, 10, 0, 0, 0};
}

ProgramJournalRecord first_journal() {
    return ProgramJournalRecord::create({{}, "run-golden", digest('a'), digest('b'), 1,
                                         {"root", ContinuationState::Running, 1}, run_budget(),
                                         {}, std::nullopt, 10});
}

ProgramJournalRecord second_journal(const ProgramJournalRecord& first) {
    RunBudget reserved{10, 5, 0, 1, 1, 2, 0, 0, 0};
    reserved.max_node_retries = 3;
    return ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2,
         {"root", ContinuationState::Running, 1}, run_budget(), reserved,
         CoreCheckpointIdentity{"main", digest('c'),
                                program_root_core_thread_id("run-golden", digest('c')),
                                "checkpoint-2", 1},
         20});
}

RunInvocation invocation() {
    RunInvocation value;
    value.owner_scope        = "owner-golden";
    value.agent_id           = "agent-golden";
    value.program_version_id = digest('a');
    value.run_id             = "run-golden";
    value.budget             = run_budget();
    value.input              = {{"input", 1}, {"text", "h\xc3\xa9llo"}, {"list", json::array({1, -1})}};
    value.message_sequence   = 1;
    value.idempotency_key    = "idem-golden";
    value.correlation_id     = "trace-golden";
    return value;
}

ProgramRunRecord run_record(const ProgramJournalRecord& journal) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = journal.run_id;
    data.program_version_id  = journal.program_version_id;
    data.bundle_id           = journal.bundle_id;
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = journal.continuation;
    data.remaining_budget    = journal.remaining_budget;
    data.journal_head        = journal.id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    return ProgramRunRecord::create(std::move(data));
}

ProgramJavaScriptCommandJournalEntry command_entry(std::uint64_t sequence, bool completed) {
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, digest('b'), 1,
        JavaScriptCommand::call_core("journal:golden", "main", json{{"input", 1}}), digest('8'),
        completed ? std::optional<json>{json{{"status", "completed"}, {"value", 2.5}}}
                  : std::nullopt});
}

std::vector<std::pair<std::string, std::string>> record_ids() {
    const auto first   = first_journal();
    const auto second  = second_journal(first);
    const auto run     = run_record(first);
    const auto lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    const auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(),
        run.id(), run.journal_head(), std::nullopt, run.created_at_ms()});
    const auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(),
        run.journal_head(), first.remaining_budget, first.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    const auto pending   = command_entry(1, false);
    const auto completed = command_entry(2, true);
    return {
        {"journal_first", first.id},
        {"journal_second", second.id},
        {"invocation", invocation().canonical_identity()},
        // Its stored bytes, through a hash so the source stays ASCII.
        {"invocation_bytes", neograph::program::detail::sha256_identity(
                                 "record-identity-golden/v1", invocation().serialize_canonical())},
        {"run_record", run.id()},
        {"generation", generation.id()},
        {"lineage", lineage.id()},
        {"command_pending", pending.id()},
        {"command_pending_coordinate", pending.coordinate_id()},
        {"command_completed", completed.id()},
        {"command_completed_coordinate", completed.coordinate_id()},
    };
}

const std::map<std::string, std::string> kPinnedRecordIds{
    {"journal_first",
     "sha256:6268dc604aef3ad76ef2597085755eb5421b5e266d1cf3fb655e836492a68e20"},
    {"journal_second",
     "sha256:804727df24ffd118ccd9fdee6e72dc29f381fac4b224d32b4ef056298ee62446"},
    {"invocation",
     "sha256:8b67aba6993070581ea757994cd6de95e39dd7ca2c24e18f6ad070c97669d31b"},
    {"invocation_bytes",
     "sha256:088256735fbe073a6acd589f2ba77fab4f7b0da6f7f41ca99bd780a9a17e2fb4"},
    {"run_record",
     "sha256:8ad7bf803d1174d1d704860e8c8706a4d219a551a76ced3d075f3dad5fbe2f9c"},
    {"generation",
     "sha256:b2525d01c7b705ea47e45f46fa727abb5f6788445535b99b3eb8b156ad2672ae"},
    {"lineage",
     "sha256:d8639dc083bcb1af3826446bd779d1b905f9f4b9977a0897e2696568cee57aaa"},
    {"command_pending",
     "sha256:8f858f35db27cd0246b0043c154787d3ae281da4f1cc17adcbd8a15698fb3526"},
    {"command_pending_coordinate",
     "sha256:3a676634282aba4f3bf2513d48d97adb94a895db645e2f5c320b622eb037a075"},
    {"command_completed",
     "sha256:a0bce8122dbaa066af0a677d83eb5f626bcbad6598d19d4393760012601aa100"},
    {"command_completed_coordinate",
     "sha256:3a676634282aba4f3bf2513d48d97adb94a895db645e2f5c320b622eb037a075"},
};

ProgramResult completed_result(std::string_view                      run_id  = "run-golden",
                               std::uint64_t                         attempt = 1,
                               json                                  out     = json{{"ok", true}},
                               std::optional<CoreCheckpointIdentity> cp      = std::nullopt) {
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Completed;
    data.run_id             = std::string(run_id);
    data.program_version_id = digest('a');
    data.bundle_id          = digest('b');
    data.operation_id       = "root";
    data.attempt            = attempt;
    data.output             = std::move(out);
    data.checkpoint         = std::move(cp);
    return ProgramResult::create(std::move(data));
}

ProgramResult unpersistable_failed_result(std::string_view run_id  = "run-golden",
                                          std::uint64_t    attempt = 1) {
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Failed;
    data.run_id             = std::string(run_id);
    data.program_version_id = digest('a');
    data.bundle_id          = digest('b');
    data.operation_id       = "root";
    data.attempt            = attempt;

    auto outcome   = std::make_shared<const sp::Outcome>(sp::Completion{});
    auto witnessed = neograph::provider_codec::observe_outcome(*outcome);
    witnessed["native_archive_reference"] = "archive-ref-1";

    ProgramFailure failure;
    failure.code             = "PROVIDER_ERROR";
    failure.message          = "provider failed";
    failure.operation_id     = "root";
    failure.core_node        = "step";
    failure.attempts         = 1;
    failure.witness          = json{{"provider_outcome", std::move(witnessed)}};
    failure.provider_outcome = std::move(outcome);
    data.failure             = std::move(failure);
    return neograph::program::detail::ProgramResultAccess::create_for_runtime(
        std::move(data), "owner-golden", nullptr);
}

ProgramRunRecordData base_run_data(std::uint64_t fence = 1) {
    ProgramRunRecordData data;
    data.owner_scope         = "owner-golden";
    data.run_id              = "run-golden";
    data.program_version_id  = digest('a');
    data.bundle_id           = digest('b');
    data.binding_fingerprint = digest('3');
    data.invocation          = invocation();
    data.continuation        = {"root", ContinuationState::Running, 1, fence};
    data.remaining_budget    = run_budget();
    data.journal_head        = first_journal().id;
    data.event_sequence      = 1;
    data.created_at_ms       = 10;
    data.updated_at_ms       = 10;
    return data;
}

json budget_preimage(const RunBudget& b) {
    json out{{"wall_time_ms", b.wall_time_ms},
             {"model_tokens", b.model_tokens},
             {"monetary_microunits", b.monetary_microunits},
             {"max_concurrency", b.max_concurrency},
             {"max_program_operations", b.max_program_operations},
             {"max_core_steps", b.max_core_steps},
             {"max_dynamic_compiles", b.max_dynamic_compiles},
             {"max_child_depth", b.max_child_depth},
             {"max_total_children", b.max_total_children}};
    if (b.max_node_retries) out["max_node_retries"] = *b.max_node_retries;
    return out;
}

json hand_built_shallow_run_preimage(const ProgramRunRecordData& d) {
    json continuation{{"operation_id", d.continuation.operation_id},
                      {"state", std::string(to_string(d.continuation.state))},
                      {"attempt", d.continuation.attempt},
                      {"fence", d.continuation.fence}};
    json exact_cp = nullptr;
    if (d.exact_checkpoint) {
        exact_cp = json{{"core_name", d.exact_checkpoint->core_name},
                        {"core_generation_id", d.exact_checkpoint->core_generation_id},
                        {"core_thread_id", d.exact_checkpoint->core_thread_id},
                        {"checkpoint_id", d.exact_checkpoint->checkpoint_id},
                        {"checkpoint_schema_version", d.exact_checkpoint->checkpoint_schema_version}};
    }
    json preimage{
        {"format", "neograph-program-run-record"},
        {"storage_schema_version", 8},
        {"owner_scope", d.owner_scope},
        {"run_id", d.run_id},
        {"program_version_id", d.program_version_id},
        {"bundle_id", d.bundle_id},
        {"binding_fingerprint", d.binding_fingerprint},
        {"invocation", neograph::program::detail::RunInvocationAccess::content_digest(d.invocation)},
        {"child_depth", d.child_depth},
        {"continuation", std::move(continuation)},
        {"remaining_budget", budget_preimage(d.remaining_budget)},
        {"exact_checkpoint", std::move(exact_cp)},
        {"exact_checkpoint_content_id",
         d.exact_checkpoint_content_id ? json(*d.exact_checkpoint_content_id) : json(nullptr)},
        {"pending_input",
         d.pending_input
             ? neograph::detail::parse_json_strict(d.pending_input->serialize_canonical())
             : json(nullptr)},
        {"pending_effect",
         d.pending_effect
             ? neograph::detail::parse_json_strict(d.pending_effect->serialize_canonical())
             : json(nullptr)},
        {"terminal_result",
         d.terminal_result
             ? json(neograph::program::detail::ProgramResultAccess::content_digest(
                   *d.terminal_result))
             : json(nullptr)},
        {"fork_receipt",
         d.fork_receipt
             ? neograph::detail::parse_json_strict(d.fork_receipt->serialize_canonical())
             : json(nullptr)},
        {"fork_source_run_id",
         d.fork_source_run_id ? json(*d.fork_source_run_id) : json(nullptr)},
        {"fork_source_program_version_id",
         d.fork_source_program_version_id ? json(*d.fork_source_program_version_id)
                                          : json(nullptr)},
        {"fork_source_checkpoint_id",
         d.fork_source_checkpoint_id ? json(*d.fork_source_checkpoint_id) : json(nullptr)},
        {"recorded_binding_set_fingerprint",
         d.recorded_binding_set_fingerprint ? json(*d.recorded_binding_set_fingerprint)
                                            : json(nullptr)},
        {"journal_head", d.journal_head},
        {"event_sequence", d.event_sequence},
        {"effect_sequence", d.effect_sequence},
        {"created_at_ms", d.created_at_ms},
        {"updated_at_ms", d.updated_at_ms},
    };
    if (!d.logical_run_id.empty()) preimage["logical_run_id"] = d.logical_run_id;
    if (d.attempt_resume) {
        preimage["attempt_resume"] = json{{"checkpoint_id", d.attempt_resume->checkpoint_id},
                                          {"value", d.attempt_resume->value}};
    }
    if (d.settled_branches) preimage["settled_branches"] = *d.settled_branches;
    return preimage;
}

json hand_built_shallow_relation_preimage(const ProgramChildRelationData& d) {
    json invocation_json{
        {"input", d.child.invocation.input},
        {"granted_budget", budget_preimage(d.child.invocation.granted_budget)},
        {"trace_id", d.child.invocation.trace_id}};
    if (!d.child.invocation.parent_run_id.empty()) {
        invocation_json["parent_run_id"] = d.child.invocation.parent_run_id;
    }
    if (d.child.invocation.child_depth != 0) {
        invocation_json["child_depth"] = d.child.invocation.child_depth;
    }
    json child_json{
        {"child_run_id", d.child.child_run_id},
        {"link_id", d.child.link_id},
        {"link_receipt", d.child.link_receipt},
        {"invocation", std::move(invocation_json)},
        {"state", d.child.state == ProgramChildState::Publishing ? "publishing"
                  : d.child.state == ProgramChildState::Dispatched ? "dispatched"
                  : d.child.state == ProgramChildState::Completed  ? "completed"
                  : d.child.state == ProgramChildState::Cancelled  ? "cancelled"
                                                                   : "failed"}};
    if (d.child.terminal_generation != 0) {
        child_json["terminal_generation"] = d.child.terminal_generation;
    }
    if (d.child.terminal_result) {
        child_json["terminal_result"] =
            neograph::program::detail::ProgramResultAccess::content_digest(*d.child.terminal_result);
    }
    return json{
        {"format", "neograph-program-child-relation"},
        {"storage_schema_version", 2},
        {"owner_scope", d.owner_scope},
        {"parent_run_id", d.parent_run_id},
        {"ordinal", d.ordinal},
        {"row_version", d.row_version},
        {"child", std::move(child_json)}};
}

}  // namespace

TEST(ProgramRecordIdentity, EventIdsArePinned) {
    for (const auto& [name, value] : events()) {
        const auto pinned = kPinnedEventIds.find(name);
        if (pinned == kPinnedEventIds.end()) {
            ADD_FAILURE() << "no pinned id for " << name << ": " << value.id;
            continue;
        }
        EXPECT_EQ(value.id, pinned->second) << name;
    }
}

TEST(ProgramRecordIdentity, EventsRoundTripThroughTheirStoredBytes) {
    for (const auto& [name, value] : events()) {
        const auto bytes  = value.serialize_canonical();
        const auto parsed = ProgramEvent::parse(bytes);
        EXPECT_EQ(parsed.id, value.id) << name;
        EXPECT_EQ(parsed.serialize_canonical(), bytes) << name;
    }
}

int schema_version_of(const std::string& stored_bytes) {
    return neograph::detail::parse_json_strict(stored_bytes).at("storage_schema_version").get<int>();
}

bool carries_fence(const std::string& stored_bytes) {
    return neograph::detail::parse_json_strict(stored_bytes).at("continuation").contains("fence");
}

// The schema that carries the ownership fence is written only for a run that was taken over (fence other than 1).
// A record with fence 1 is the bytes and the id it had before the fence existed: no fence field, its previous schema
// version, the pinned id. A taken-over record carries the field under the newer schema and parses back with it.
TEST(ProgramRecordIdentity, OnlyATakenOverRecordCarriesTheFenceSchema) {
    const auto first = first_journal();
    const auto run   = run_record(first);

    // Fence 1: the previous bytes, byte for byte.
    ASSERT_EQ(first.continuation.fence, 1U);
    ASSERT_EQ(run.continuation().fence, 1U);
    const auto journal_bytes = first.serialize_canonical();
    const auto run_bytes     = run.serialize_canonical();
    EXPECT_EQ(schema_version_of(journal_bytes), 1);
    EXPECT_FALSE(carries_fence(journal_bytes));
    EXPECT_EQ(schema_version_of(run_bytes), 3);
    EXPECT_FALSE(carries_fence(run_bytes));
    EXPECT_EQ(first.id, kPinnedRecordIds.at("journal_first"));
    EXPECT_EQ(run.id(), kPinnedRecordIds.at("run_record"));
    EXPECT_EQ(ProgramJournalRecord::parse(journal_bytes).continuation.fence, 1U);
    EXPECT_EQ(ProgramRunRecord::parse(run_bytes).continuation().fence, 1U);

    // Fence 2: the takeover record uses the fence schema and parses back with fence 2.
    auto taken_continuation  = first.continuation;
    taken_continuation.fence = 2;
    const auto taken_journal = ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2, taken_continuation, run_budget(), {},
         std::nullopt, 20});
    const auto taken_run = run_record(taken_journal);
    ASSERT_EQ(taken_journal.continuation.fence, 2U);
    ASSERT_EQ(taken_run.continuation().fence, 2U);

    const auto taken_journal_bytes = taken_journal.serialize_canonical();
    const auto taken_run_bytes     = taken_run.serialize_canonical();
    EXPECT_EQ(schema_version_of(taken_journal_bytes), 2);
    EXPECT_TRUE(carries_fence(taken_journal_bytes));
    EXPECT_EQ(schema_version_of(taken_run_bytes), 7);
    EXPECT_TRUE(carries_fence(taken_run_bytes));
    const auto parsed_journal = ProgramJournalRecord::parse(taken_journal_bytes);
    EXPECT_EQ(parsed_journal.continuation.fence, 2U);
    EXPECT_EQ(parsed_journal.id, taken_journal.id);
    EXPECT_EQ(parsed_journal.serialize_canonical(), taken_journal_bytes);
    const auto parsed_run = ProgramRunRecord::parse(taken_run_bytes);
    EXPECT_EQ(parsed_run.continuation().fence, 2U);
    EXPECT_EQ(parsed_run.id(), taken_run.id());
    EXPECT_EQ(parsed_run.serialize_canonical(), taken_run_bytes);
    EXPECT_NE(taken_run.id(), run.id());
}

TEST(ProgramRecordIdentity, RecordIdsArePinned) {
    for (const auto& [name, value] : record_ids()) {
        const auto pinned = kPinnedRecordIds.find(name);
        if (pinned == kPinnedRecordIds.end()) {
            ADD_FAILURE() << "no pinned id for " << name << ": " << value;
            continue;
        }
        EXPECT_EQ(value, pinned->second) << name;
    }
}

// Shallow ProgramRunRecord uses storage_schema_version 8, accepts fence 1 as
// well as takeover fences, and hashes its reference pre-image under
// program-run-record/v2.
TEST(ProgramRecordIdentity, ShallowRunRecordMatchesReferencePreImageAtInitialAndTakenOverFences) {
    for (const std::uint64_t fence : {std::uint64_t{1}, std::uint64_t{2}}) {
        for (const bool with_result : {false, true}) {
            for (const bool with_recorded_binding : {false, true}) {
                auto d = base_run_data(fence);
                if (with_result) {
                    d.continuation.state = ContinuationState::Completed;
                    d.terminal_result    = completed_result();
                }
                if (with_recorded_binding) {
                    d.recorded_binding_set_fingerprint = digest('9');
                }

                const auto defaulted = ProgramRunRecord::create(d);
                const auto explicit_text = ProgramRunRecord::create(d, IdentityRule::Text);
                EXPECT_EQ(defaulted.id(), explicit_text.id());
                EXPECT_EQ(defaulted.serialize_canonical(), explicit_text.serialize_canonical());

                const auto shallow   = ProgramRunRecord::create(d, IdentityRule::Shallow);
                const auto wire      = shallow.serialize_canonical();
                const auto wire_json = neograph::detail::parse_json_strict(wire);
                EXPECT_EQ(schema_version_of(wire), 8);
                EXPECT_TRUE(carries_fence(wire));
                EXPECT_EQ(wire_json.at("continuation").at("fence").get<std::uint64_t>(), fence);
                EXPECT_TRUE(wire_json.at("invocation").is_object());
                if (with_result) {
                    EXPECT_TRUE(wire_json.at("terminal_result").is_object());
                } else {
                    EXPECT_TRUE(wire_json.at("terminal_result").is_null());
                }

                const auto expected_id = neograph::program::detail::sha256_identity(
                    "NeoGraph Program identity v1", "program-run-record/v2",
                    neograph::detail::canonical_json_bytes(hand_built_shallow_run_preimage(d)));
                EXPECT_EQ(shallow.id(), expected_id);

                const auto parsed = ProgramRunRecord::parse(wire);
                EXPECT_EQ(parsed.id(), shallow.id());
                EXPECT_EQ(parsed.continuation().fence, fence);
                EXPECT_EQ(parsed.serialize_canonical(), wire);
            }
        }
    }
}

// Shallow ProgramRunRecord hashes every field and child digest in its pre-image,
// rejects unpersistable results before pre-image construction, and orders
// migrated legacy children in parsed records.
TEST(ProgramRecordIdentity, ShallowRunRecordBindsEveryFieldAndRefusesUnpersistableResults) {
    const auto base    = base_run_data(1);
    const auto base_id = ProgramRunRecord::create(base, IdentityRule::Shallow).id();

    {
        auto m                   = base;
        m.owner_scope            = "owner-other";
        m.invocation.owner_scope = "owner-other";
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m              = base;
        m.run_id            = "run-other";
        m.invocation.run_id = "run-other";
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                          = base;
        m.program_version_id            = digest('e');
        m.invocation.program_version_id = digest('e');
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m      = base;
        m.bundle_id = digest('f');
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                = base;
        m.binding_fingerprint = digest('e');
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m             = base;
        m.invocation.input = json{{"changed", 1}};
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto       orig = base.invocation;
        const auto d0   = neograph::program::detail::RunInvocationAccess::content_digest(orig);
        (void)d0;
        auto copy             = orig;
        copy.idempotency_key  = "idem-mutated";
        EXPECT_EQ(copy.id(), orig.id());
        auto m       = base;
        m.invocation = std::move(copy);
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                    = base;
        m.child_depth             = 1;
        m.invocation.parent_run_id = "parent-golden";
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                    = base;
        m.continuation.operation_id = "step-1";
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                = base;
        m.continuation.attempt = 2;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m              = base;
        m.continuation.fence = 2;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                              = base;
        m.remaining_budget.max_core_steps   = 11;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                                = base;
        m.remaining_budget.max_node_retries   = 4;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    const CoreCheckpointIdentity cp{
        "main", digest('c'), program_root_core_thread_id("run-golden", digest('c')), "cp-1", 1};
    {
        auto m             = base;
        m.exact_checkpoint = cp;
        const auto cp_id   = ProgramRunRecord::create(m, IdentityRule::Shallow).id();
        EXPECT_NE(cp_id, base_id);

        auto m_content                        = m;
        m_content.exact_checkpoint_content_id = digest('d');
        EXPECT_NE(ProgramRunRecord::create(m_content, IdentityRule::Shallow).id(), cp_id);

        auto m_resume           = m;
        m_resume.attempt_resume = ProgramAttemptResume{"cp-1", json{{"resume", 1}}};
        EXPECT_NE(ProgramRunRecord::create(m_resume, IdentityRule::Shallow).id(), cp_id);

        auto m_settled             = m;
        m_settled.settled_branches = json{{"op-1", json{{"settled", true}}}};
        EXPECT_NE(ProgramRunRecord::create(m_settled, IdentityRule::Shallow).id(), cp_id);
    }
    {
        auto m          = base;
        m.pending_input = ProgramPendingInput(ProgramPendingInputData{
            "root",
            "call-1",
            ProgramPendingInputKind::Input,
            json::object(),
            json{{"prompt", "q"}},
            std::nullopt,
            "ask",
            json{{"ask", 1}},
            ProgramPendingState::Consumed,
            json{{"answer", 2}},
            ""});
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto d1                = base;
        d1.continuation.state  = ContinuationState::Completed;
        d1.terminal_result     = completed_result("run-golden", 1, json{{"ok", true}});
        auto d2                = base;
        d2.continuation.state  = ContinuationState::Completed;
        d2.terminal_result     = completed_result("run-golden", 1, json{{"ok", false}});
        EXPECT_NE(ProgramRunRecord::create(d1, IdentityRule::Shallow).id(),
                  ProgramRunRecord::create(d2, IdentityRule::Shallow).id());
    }
    {
        auto m                               = base;
        m.recorded_binding_set_fingerprint   = digest('7');
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m         = base;
        m.journal_head = digest('6');
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m           = base;
        m.event_sequence = 2;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m            = base;
        m.effect_sequence = 1;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m          = base;
        m.created_at_ms = 5;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m          = base;
        m.updated_at_ms = 20;
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m           = base;
        m.logical_run_id = "logical-golden";
        EXPECT_NE(ProgramRunRecord::create(m, IdentityRule::Shallow).id(), base_id);
    }

    const ProgramChildRecord c1{
        "child-1",
        digest('4'),
        "{\"receipt\":1}",
        {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Completed,
        completed_result("child-1"),
        0,
    };
    const ProgramChildRecord c2{
        "child-2",
        digest('5'),
        "{\"receipt\":2}",
        {json{{"x", 2}}, run_budget(), "trace-c2", "run-golden", 1},
        ProgramChildState::Publishing,
        std::nullopt,
        0,
    };
    {
        const auto c1_json = neograph::detail::parse_json_strict(serialize_program_child_record(c1));
        const auto c2_json = neograph::detail::parse_json_strict(serialize_program_child_record(c2));
        auto       c1_shallow = c1_json;
        c1_shallow["terminal_result"] = c1.terminal_result->id();

        const auto base_pre = hand_built_shallow_run_preimage(base);
        auto       pre_12   = base_pre;
        pre_12["children"]  = json::array({c1_shallow, c2_json});
        auto       pre_21   = base_pre;
        pre_21["children"]  = json::array({c2_json, c1_shallow});
        auto       pre_exp  = base_pre;
        pre_exp["children"] = json::array({c1_json, c2_json});

        const auto id_12 = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v2",
            neograph::detail::canonical_json_bytes(pre_12));
        const auto id_21 = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v2",
            neograph::detail::canonical_json_bytes(pre_21));
        const auto id_exp = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v2",
            neograph::detail::canonical_json_bytes(pre_exp));
        EXPECT_NE(id_12, id_21);
        EXPECT_NE(id_12, id_exp);

        auto wire_12 = neograph::detail::parse_json_strict(
            ProgramRunRecord::create(base, IdentityRule::Shallow).serialize_canonical());
        wire_12["children"] = json::array({c1_json, c2_json});
        wire_12["id"]       = id_12;
        const auto parsed_12 = ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(wire_12));
        EXPECT_EQ(parsed_12.id(), id_12);
        EXPECT_EQ(parsed_12.legacy_children_for_migration().size(), 2u);

        auto wire_wrong_order = wire_12;
        wire_wrong_order["id"] = id_21;
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(wire_wrong_order)),
                     std::invalid_argument);

        auto wire_expanded = wire_12;
        wire_expanded["id"] = id_exp;
        EXPECT_THROW(
            (void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(wire_expanded)),
            std::invalid_argument);
    }

    {
        auto bad               = base;
        bad.continuation.state = ContinuationState::Failed;
        bad.terminal_result    = unpersistable_failed_result();
        EXPECT_THROW((void)ProgramRunRecord::create(bad, IdentityRule::Shallow), std::runtime_error);
        EXPECT_THROW((void)ProgramRunRecord::create(bad, IdentityRule::Text), std::runtime_error);
    }
    {
        auto bad_child            = c1;
        bad_child.state           = ProgramChildState::Failed;
        bad_child.terminal_result = unpersistable_failed_result("child-1");
        EXPECT_THROW((void)serialize_program_child_record(bad_child), std::runtime_error);
    }
}

// Version 7 and version 8 keep separate domains, pre-image rules, and fence 1 rules.
TEST(ProgramRecordIdentity, ShallowAndTextRunRecordsSeparateVersionsDomainsAndFences) {
    const auto d2 = base_run_data(2);
    const auto v7 = ProgramRunRecord::create(d2, IdentityRule::Text);
    const auto v8 = ProgramRunRecord::create(d2, IdentityRule::Shallow);
    EXPECT_EQ(schema_version_of(v7.serialize_canonical()), 7);
    EXPECT_EQ(schema_version_of(v8.serialize_canonical()), 8);
    EXPECT_NE(v7.id(), v8.id());

    const auto v8_preimage_bytes =
        neograph::detail::canonical_json_bytes(hand_built_shallow_run_preimage(d2));
    {
        auto v8_old_domain  = neograph::detail::parse_json_strict(v8.serialize_canonical());
        v8_old_domain["id"] = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v1", v8_preimage_bytes);
        EXPECT_THROW(
            (void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(v8_old_domain)),
            std::invalid_argument);
    }
    {
        auto       v8_text_rule = neograph::detail::parse_json_strict(v8.serialize_canonical());
        v8_text_rule.erase("id");
        const auto text_bytes = neograph::detail::canonical_json_bytes(v8_text_rule);
        for (const std::string_view domain :
             {std::string_view{"program-run-record/v2"}, std::string_view{"program-run-record/v1"}}) {
            auto bad  = v8_text_rule;
            bad["id"] = neograph::program::detail::sha256_identity(
                "NeoGraph Program identity v1", domain, text_bytes);
            EXPECT_THROW((void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(bad)),
                         std::invalid_argument);
        }
    }
    {
        auto       v7_shallow_inv = neograph::detail::parse_json_strict(v7.serialize_canonical());
        v7_shallow_inv.erase("id");
        v7_shallow_inv["invocation"] =
            neograph::program::detail::RunInvocationAccess::content_digest(v7.invocation());
        v7_shallow_inv["id"] = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v1",
            neograph::detail::canonical_json_bytes(v7_shallow_inv));
        EXPECT_THROW(
            (void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(v7_shallow_inv)),
            std::invalid_argument);
    }
    {
        auto v7_f1                     = neograph::detail::parse_json_strict(v7.serialize_canonical());
        v7_f1.erase("id");
        v7_f1["continuation"]["fence"] = 1;
        v7_f1["id"]                    = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v1",
            neograph::detail::canonical_json_bytes(v7_f1));
        EXPECT_THROW((void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(v7_f1)),
                     std::invalid_argument);
    }
    {
        const auto v8_f1 = ProgramRunRecord::create(base_run_data(1), IdentityRule::Shallow);
        EXPECT_EQ(v8_f1.continuation().fence, 1u);
        EXPECT_EQ(ProgramRunRecord::parse(v8_f1.serialize_canonical()).continuation().fence, 1u);

        EXPECT_THROW((void)ProgramRunRecord::create(base_run_data(0), IdentityRule::Shallow),
                     std::invalid_argument);

        auto v8_f0                     = neograph::detail::parse_json_strict(v8.serialize_canonical());
        v8_f0["continuation"]["fence"] = 0;
        auto d0_pre                    = hand_built_shallow_run_preimage(d2);
        d0_pre["continuation"]["fence"] = 0;
        v8_f0["id"]                     = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v2",
            neograph::detail::canonical_json_bytes(d0_pre));
        EXPECT_THROW((void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(v8_f0)),
                     std::invalid_argument);
    }
}

// Shallow ProgramRunRecord embeds v1/v2 children alongside Text parents,
// re-emits canonical JSON on parse(), and defers wire serialization until
// serialize_canonical().
TEST(ProgramRecordIdentity, ShallowRunRecordCanonicalisesParsedInputAndSerialisesChildrenLazily) {
    auto d1               = base_run_data(1);
    d1.continuation.state = ContinuationState::Completed;
    d1.terminal_result    = completed_result();

    const auto text_run    = ProgramRunRecord::create(d1, IdentityRule::Text);
    const auto shallow_run = ProgramRunRecord::create(d1, IdentityRule::Shallow);
    const auto parsed_text = ProgramRunRecord::parse(text_run.serialize_canonical());
    const auto parsed_shallow = ProgramRunRecord::parse(shallow_run.serialize_canonical());

    EXPECT_EQ(parsed_text.invocation().serialize_canonical(),
              d1.invocation.serialize_canonical());
    EXPECT_EQ(parsed_shallow.invocation().serialize_canonical(),
              d1.invocation.serialize_canonical());
    ASSERT_TRUE(parsed_text.terminal_result().has_value());
    ASSERT_TRUE(parsed_shallow.terminal_result().has_value());
    EXPECT_EQ(parsed_text.terminal_result()->serialize_canonical(),
              d1.terminal_result->serialize_canonical());
    EXPECT_EQ(parsed_shallow.terminal_result()->serialize_canonical(),
              d1.terminal_result->serialize_canonical());

    const std::string pretty =
        neograph::detail::parse_json_strict(shallow_run.serialize_canonical()).dump(2);
    ASSERT_NE(pretty, shallow_run.serialize_canonical());
    const auto reparsed = ProgramRunRecord::parse(pretty);
    EXPECT_EQ(reparsed.id(), shallow_run.id());
    EXPECT_EQ(reparsed.serialize_canonical(), shallow_run.serialize_canonical());
    EXPECT_NE(reparsed.serialize_canonical(), pretty);

    const auto d_lazy = d1;
    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();

    const auto lazy_run = ProgramRunRecord::create(d_lazy, IdentityRule::Shallow);
    EXPECT_EQ(lazy_run.id(), shallow_run.id());
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts().strict_parses, 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts().identity_hashes, 2u);

    const auto first_wire = lazy_run.serialize_canonical();
    EXPECT_EQ(first_wire, shallow_run.serialize_canonical());

    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();
    const auto second_wire = lazy_run.serialize_canonical();
    EXPECT_EQ(second_wire, first_wire);
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts(),
              (neograph::program::detail::V3WorkCounts{0, 0, 0}));
}

// Shallow ProgramChildRelation uses storage_schema_version 2 and hashes the
// child record with terminal_result replaced by its content digest under
// program-child-relation/v2.
TEST(ProgramRecordIdentity, ShallowChildRelationMatchesReferencePreImageWithAndWithoutResult) {
    const ProgramChildRecord publishing_child{
        "child-1",
        digest('4'),
        "{\"receipt\":1}",
        {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Publishing,
        std::nullopt,
        0,
    };
    const ProgramChildRecord completed_child{
        "child-2",
        digest('4'),
        "{\"receipt\":2}",
        {json{{"x", 2}}, run_budget(), "trace-c2", "run-golden", 1},
        ProgramChildState::Completed,
        completed_result("child-2"),
        0,
    };
    const ProgramChildRecord replacement_child{
        "child-3",
        digest('4'),
        "{\"receipt\":3}",
        {json{{"x", 3}}, run_budget(), "trace-c3", "run-golden", 1},
        ProgramChildState::Completed,
        completed_result("child-3-gen2"),
        2,
    };

    for (const auto& child : {publishing_child, completed_child, replacement_child}) {
        const ProgramChildRelationData d{"owner-golden", "run-golden", 0, child, 1};
        const auto                     defaulted = ProgramChildRelation::create(d);
        const auto explicit_text = ProgramChildRelation::create(d, IdentityRule::Text);
        EXPECT_EQ(defaulted.id(), explicit_text.id());
        EXPECT_EQ(defaulted.serialize_canonical(), explicit_text.serialize_canonical());
        EXPECT_EQ(schema_version_of(defaulted.serialize_canonical()), 1);

        const auto shallow   = ProgramChildRelation::create(d, IdentityRule::Shallow);
        const auto wire      = shallow.serialize_canonical();
        const auto wire_json = neograph::detail::parse_json_strict(wire);
        EXPECT_EQ(schema_version_of(wire), 2);
        if (child.terminal_result) {
            EXPECT_TRUE(wire_json.at("child").at("terminal_result").is_object());
        } else {
            EXPECT_FALSE(wire_json.at("child").contains("terminal_result"));
        }

        const auto expected_id = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-child-relation/v2",
            neograph::detail::canonical_json_bytes(hand_built_shallow_relation_preimage(d)));
        EXPECT_EQ(shallow.id(), expected_id);

        const auto parsed = ProgramChildRelation::parse(wire);
        EXPECT_EQ(parsed.id(), shallow.id());
        EXPECT_EQ(schema_version_of(parsed.serialize_canonical()), 2);
        EXPECT_EQ(parsed.serialize_canonical(), wire);
    }
}

// Shallow ProgramChildRelation binds every relation and child field, keeps
// version 1 and version 2 domains/rules separate, and rejects unpersistable
// results before pre-image construction.
TEST(ProgramRecordIdentity, ShallowAndTextChildRelationsSeparateVersionsDomainsAndRules) {
    const ProgramChildRecord child{
        "child-1",
        digest('4'),
        "{\"receipt\":1}",
        {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Completed,
        completed_result("child-1"),
        0,
    };
    const ProgramChildRelationData base{"owner-golden", "run-golden", 0, child, 1};
    const auto                     v1      = ProgramChildRelation::create(base, IdentityRule::Text);
    const auto                     v2      = ProgramChildRelation::create(base, IdentityRule::Shallow);
    const auto                     base_id = v2.id();
    EXPECT_NE(v1.id(), v2.id());

    {
        auto m        = base;
        m.owner_scope = "owner-other";
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                         = base;
        m.parent_run_id                = "run-other";
        m.child.invocation.parent_run_id = "run-other";
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m    = base;
        m.ordinal = 1;
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m        = base;
        m.row_version = 2;
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m              = base;
        m.child.child_run_id = "child-other";
        m.child.terminal_result = completed_result("child-other");
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m         = base;
        m.child.link_id = digest('9');
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m              = base;
        m.child.link_receipt = "{\"receipt\":2}";
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                  = base;
        m.child.invocation.input = json{{"x", 2}};
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m            = base;
        m.child.state     = ProgramChildState::Publishing;
        m.child.terminal_result.reset();
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                  = base;
        m.child.terminal_result = completed_result("child-1", 1, json{{"ok", 2}});
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), base_id);
    }
    {
        auto m                      = base;
        m.child.child_run_id        = "child-gen";
        m.child.terminal_result     = completed_result("child-1");
        m.child.terminal_generation = 2;
        const auto gen2_id          = ProgramChildRelation::create(m, IdentityRule::Shallow).id();
        m.child.terminal_generation = 3;
        EXPECT_NE(ProgramChildRelation::create(m, IdentityRule::Shallow).id(), gen2_id);
    }

    const auto preimage_bytes =
        neograph::detail::canonical_json_bytes(hand_built_shallow_relation_preimage(base));
    {
        auto old_domain  = neograph::detail::parse_json_strict(v2.serialize_canonical());
        old_domain["id"] = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-child-relation/v1", preimage_bytes);
        EXPECT_THROW(
            (void)ProgramChildRelation::parse(neograph::detail::canonical_json_bytes(old_domain)),
            std::invalid_argument);
    }
    {
        auto expanded  = neograph::detail::parse_json_strict(v2.serialize_canonical());
        expanded.erase("id");
        const auto expanded_bytes = neograph::detail::canonical_json_bytes(expanded);
        expanded["id"]            = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-child-relation/v2", expanded_bytes);
        EXPECT_THROW(
            (void)ProgramChildRelation::parse(neograph::detail::canonical_json_bytes(expanded)),
            std::invalid_argument);
    }
    {
        auto text_with_digest = neograph::detail::parse_json_strict(v1.serialize_canonical());
        text_with_digest.erase("id");
        text_with_digest["child"]["terminal_result"] = child.terminal_result->id();
        text_with_digest["id"]                       = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-child-relation/v1",
            neograph::detail::canonical_json_bytes(text_with_digest));
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(text_with_digest)),
                     std::invalid_argument);
    }
    {
        auto bad                 = base;
        bad.child.state          = ProgramChildState::Failed;
        bad.child.terminal_result = unpersistable_failed_result("child-1");
        EXPECT_THROW((void)ProgramChildRelation::create(bad, IdentityRule::Shallow),
                     std::runtime_error);
        EXPECT_THROW((void)ProgramChildRelation::create(bad, IdentityRule::Text),
                     std::runtime_error);
    }
}

// Shallow ProgramChildRelation re-emits canonical JSON from parse() and builds
// canonical bytes lazily only when serialize_canonical() is called.
TEST(ProgramRecordIdentity, ShallowChildRelationCanonicalisesParsedInputAndSerialisesChildLazily) {
    const ProgramChildRelationData d{
        "owner-golden",
        "run-golden",
        0,
        {
            "child-1",
            digest('4'),
            "{\"receipt\":1}",
            {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
            ProgramChildState::Completed,
            completed_result("child-1"),
            0,
        },
        1,
    };

    const auto        v2     = ProgramChildRelation::create(d, IdentityRule::Shallow);
    const std::string pretty = neograph::detail::parse_json_strict(v2.serialize_canonical()).dump(2);
    ASSERT_NE(pretty, v2.serialize_canonical());
    const auto reparsed = ProgramChildRelation::parse(pretty);
    EXPECT_EQ(reparsed.id(), v2.id());
    EXPECT_EQ(reparsed.serialize_canonical(), v2.serialize_canonical());
    EXPECT_NE(reparsed.serialize_canonical(), pretty);

    const auto d_lazy = d;
    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();

    const auto lazy_row = ProgramChildRelation::create(d_lazy, IdentityRule::Shallow);
    EXPECT_EQ(lazy_row.id(), v2.id());
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts().strict_parses, 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts().identity_hashes, 1u);

    const auto first_wire = lazy_row.serialize_canonical();
    EXPECT_EQ(first_wire, v2.serialize_canonical());

    neograph::program::detail::reset_v3_work_counts();
    neograph::program::detail::reset_record_json_parse_count();
    const auto second_wire = lazy_row.serialize_canonical();
    EXPECT_EQ(second_wire, first_wire);
    EXPECT_EQ(neograph::program::detail::record_json_parse_count(), 0u);
    EXPECT_EQ(neograph::program::detail::v3_work_counts(),
              (neograph::program::detail::V3WorkCounts{0, 0, 0}));
}

// Shallow ProgramChildRelation (v2) and ProgramRunRecord (v8) refuse JSON null
// for absent-unless-set members, while existing Text versions keep accepting
// what they accept today.
TEST(ProgramRecordIdentity,
     NewVersionsRefuseNullForAbsentUnlessSetWhileExistingVersionsKeepAcceptance) {
    const ProgramChildRecord open_child{
        "child-1",
        digest('4'),
        "{\"receipt\":1}",
        {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Dispatched,
        std::nullopt,
        0,
    };
    const ProgramChildRelationData open_data{"owner-golden", "run-golden", 0, open_child, 1};

    auto splice_after = [](std::string wire, std::string_view marker,
                           std::string_view insertion) -> std::string {
        const auto pos = wire.find(marker);
        if (pos == std::string::npos) {
            throw std::logic_error("Expected canonical marker not found");
        }
        wire.insert(pos + marker.size(), insertion);
        return wire;
    };

    // New relation version (v2, Shallow): null terminal_result and other
    // absent-unless-set members must be refused.
    const auto rel_v2      = ProgramChildRelation::create(open_data, IdentityRule::Shallow);
    const auto rel_v2_wire = rel_v2.serialize_canonical();
    EXPECT_THROW((void)ProgramChildRelation::parse(
                     splice_after(rel_v2_wire, "\"state\":\"dispatched\"", ",\"terminal_result\":null")),
                 std::invalid_argument);
    EXPECT_THROW((void)ProgramChildRelation::parse(splice_after(
                     rel_v2_wire, "\"state\":\"dispatched\"", ",\"terminal_generation\":null")),
                 std::invalid_argument);
    {
        auto null_budget_retry = neograph::detail::parse_json_strict(rel_v2_wire);
        null_budget_retry["child"]["invocation"]["granted_budget"]["max_node_retries"] = nullptr;
        EXPECT_THROW((void)ProgramChildRelation::parse(
                         neograph::detail::canonical_json_bytes(null_budget_retry)),
                     std::invalid_argument);
    }

    // Existing relation version (v1, Text) and standalone child parser keep
    // accepting null terminal_result as today, with unchanged id and bytes.
    const auto rel_v1      = ProgramChildRelation::create(open_data, IdentityRule::Text);
    const auto rel_v1_wire = rel_v1.serialize_canonical();
    const auto parsed_v1   = ProgramChildRelation::parse(
        splice_after(rel_v1_wire, "\"state\":\"dispatched\"", ",\"terminal_result\":null"));
    EXPECT_EQ(parsed_v1.id(), rel_v1.id());
    EXPECT_FALSE(parsed_v1.child().terminal_result.has_value());
    EXPECT_EQ(parsed_v1.serialize_canonical(), rel_v1_wire);

    const auto child_wire   = serialize_program_child_record(open_child);
    const auto parsed_child = parse_program_child_record(
        splice_after(child_wire, "\"state\":\"dispatched\"", ",\"terminal_result\":null"));
    EXPECT_FALSE(parsed_child.terminal_result.has_value());
    EXPECT_EQ(serialize_program_child_record(parsed_child), child_wire);

    // New run-record version (v8, Shallow): null for any absent-unless-set
    // member, including a nested child's terminal_result, must be refused.
    const auto base        = base_run_data(1);
    const auto run_v8      = ProgramRunRecord::create(base, IdentityRule::Shallow);
    const auto run_v8_wire = run_v8.serialize_canonical();
    for (const std::string_view key :
         {"logical_run_id", "attempt_resume", "settled_branches", "children"}) {
        auto mutated               = neograph::detail::parse_json_strict(run_v8_wire);
        mutated[std::string(key)]  = nullptr;
        EXPECT_THROW(
            (void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(mutated)),
            std::invalid_argument);
    }
    {
        auto mutated = neograph::detail::parse_json_strict(run_v8_wire);
        mutated["remaining_budget"]["max_node_retries"] = nullptr;
        EXPECT_THROW(
            (void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(mutated)),
            std::invalid_argument);
    }
    {
        const auto child_json =
            neograph::detail::parse_json_strict(serialize_program_child_record(open_child));
        auto pre_with_child        = hand_built_shallow_run_preimage(base);
        pre_with_child["children"] = json::array({child_json});
        const auto id_with_child   = neograph::program::detail::sha256_identity(
            "NeoGraph Program identity v1", "program-run-record/v2",
            neograph::detail::canonical_json_bytes(pre_with_child));

        auto child_with_null_result               = child_json;
        child_with_null_result["terminal_result"] = nullptr;
        auto wire_with_null_child_result          = neograph::detail::parse_json_strict(run_v8_wire);
        wire_with_null_child_result["children"]   = json::array({child_with_null_result});
        wire_with_null_child_result["id"]         = id_with_child;
        EXPECT_THROW((void)ProgramRunRecord::parse(
                         neograph::detail::canonical_json_bytes(wire_with_null_child_result)),
                     std::invalid_argument);
    }
}

TEST(ProgramRecordIdentity, DoublyInvalidCreateChecksStructuralFieldsBeforeCustodyAndUsesDeclaredTables) {
    auto bad                                = base_run_data(1);
    bad.continuation.state                  = ContinuationState::Failed;
    bad.terminal_result                     = unpersistable_failed_result();
    bad.recorded_binding_set_fingerprint    = "not-a-sha256";
    EXPECT_THROW((void)ProgramRunRecord::create(bad, IdentityRule::Shallow), std::invalid_argument);
    EXPECT_THROW((void)ProgramRunRecord::create(bad, IdentityRule::Text), std::invalid_argument);
}

namespace {

namespace v3 = neograph::program::detail::record_v3;

// One member of a table or struct that the schema declares absent-unless-set, with the value that stands for "unset" in
// its type: what a text may restate without changing the record.
struct DefaultedMember {
    std::vector<std::string> path;  // the struct members to enter, from the record's top
    std::string              name;
    json                     value;
};

json default_value_of(const v3::SchemaData& data, const v3::TypeNode& type) {
    switch (type.kind) {
        case v3::FieldKind::UInt:
        case v3::FieldKind::Int:
            return json(0);
        case v3::FieldKind::Bool:
            return json(false);
        case v3::FieldKind::List:
            return json::array();
        case v3::FieldKind::Text:
        case v3::FieldKind::Token:
        case v3::FieldKind::Digest:
        case v3::FieldKind::Link:
            return json("");
        case v3::FieldKind::Struct:
            return json::object();
        default:
            return json(nullptr);
    }
}

void collect_defaulted_members(const v3::SchemaData& data, std::span<const v3::FieldDecl> fields,
                               const std::vector<std::string>& path, std::vector<DefaultedMember>& out) {
    for (const v3::FieldDecl& field : fields) {
        const v3::TypeNode& type = data.types[field.type];
        if (field.presence == v3::Presence::AbsentUnlessSet) {
            out.push_back({path, std::string(field.name), default_value_of(data, type)});
        }
        if (type.kind == v3::FieldKind::Struct && field.presence == v3::Presence::Required) {
            const v3::StructDecl& decl = data.structs[type.struct_index];
            auto                  next = path;
            next.emplace_back(field.name);
            collect_defaulted_members(
                data, std::span<const v3::FieldDecl>(data.fields.data() + decl.fields_begin, decl.fields_count), next,
                out);
        }
    }
}

std::vector<DefaultedMember> defaulted_members_of(std::string_view format, std::uint32_t version) {
    const v3::SchemaData& data = v3::schema_data();
    const v3::FormatEntry* fmt = v3::find_format(data, format);
    const v3::FieldTable*  table = fmt == nullptr ? nullptr : v3::find_table(data, fmt->code, version);
    std::vector<DefaultedMember> out;
    if (table != nullptr) {
        collect_defaulted_members(
            data, std::span<const v3::FieldDecl>(data.fields.data() + table->fields_begin, table->fields_count), {},
            out);
    }
    return out;
}

// Sets `name` to `value` in the struct at `path` of `root`. The members are reached through chained element access:
// an element of a json is a handle into the document, so the chain writes into `root`.
void set_member(json& root, const std::vector<std::string>& path, const std::string& name, const json& value) {
    switch (path.size()) {
        case 0:
            root[name] = value;
            return;
        case 1:
            root[path[0]][name] = value;
            return;
        case 2:
            root[path[0]][path[1]][name] = value;
            return;
        case 3:
            root[path[0]][path[1]][path[2]][name] = value;
            return;
        default:
            ADD_FAILURE() << "a member nested deeper than the test follows";
    }
}

}  // namespace

// A record of a shallow table has one text. A text that restates, beside the member the record leaves out, the value
// that stands for "unset" is another text of the same record, so it is refused, for every absent-unless-set member the
// schema declares for the two tables (the stored id stays the record's own, so only the canonical-text rule can refuse
// a value that changes nothing).
TEST(ProgramRecordIdentity, NewVersionsRefuseASplicedDefaultOfEveryAbsentUnlessSetMember) {
    const auto run_members = defaulted_members_of("neograph-program-run-record", 8);
    const auto rel_members = defaulted_members_of("neograph-program-child-relation", 2);
    ASSERT_FALSE(run_members.empty());
    ASSERT_FALSE(rel_members.empty());

    const auto run_v8 = ProgramRunRecord::create(base_run_data(1), IdentityRule::Shallow);
    const json run_wire = neograph::detail::parse_json_strict(run_v8.serialize_canonical());
    for (const DefaultedMember& member : run_members) {
        SCOPED_TRACE("run record member " + member.name);
        json spliced = run_wire;
        set_member(spliced, member.path, member.name, member.value);
        EXPECT_THROW((void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(spliced)),
                     std::invalid_argument);
    }

    const ProgramChildRecord open_child{
        "child-1", digest('4'), "{\"receipt\":1}", {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Dispatched, std::nullopt, 0};
    const auto rel_v2 = ProgramChildRelation::create(
        ProgramChildRelationData{"owner-golden", "run-golden", 0, open_child, 1}, IdentityRule::Shallow);
    const json rel_wire = neograph::detail::parse_json_strict(rel_v2.serialize_canonical());
    for (const DefaultedMember& member : rel_members) {
        SCOPED_TRACE("child relation member " + member.name);
        json spliced = rel_wire;
        set_member(spliced, member.path, member.name, member.value);
        EXPECT_THROW((void)ProgramChildRelation::parse(neograph::detail::canonical_json_bytes(spliced)),
                     std::invalid_argument);
    }
    // The child record the relation holds has members of its own: the generation is among those that were spliced.
    EXPECT_TRUE(std::any_of(rel_members.begin(), rel_members.end(), [](const DefaultedMember& member) {
        return member.name == "terminal_generation" && member.path == std::vector<std::string>{"child"};
    }));
}

// The same record written by create, and read back from its text, is one record with one id: for the shallow versions
// over a corpus of the shapes the tests build, and when the text names the run itself as its logical run (create
// clears that member, so a second id for the record is refused whoever signed it).
TEST(ProgramRecordIdentity, ShallowParseReturnsTheRecordCreateBuildsAndRefusesALogicalRunThatNamesTheRun) {
    std::vector<ProgramRunRecordData> corpus;
    corpus.push_back(base_run_data(1));
    corpus.push_back(base_run_data(2));
    {
        auto d             = base_run_data(1);
        d.logical_run_id   = "logical-1";
        corpus.push_back(d);
    }
    {
        const auto cp = CoreCheckpointIdentity{
            "main", digest('c'), program_root_core_thread_id("run-golden", digest('c')), "cp-1", 1};
        auto d              = base_run_data(1);
        d.exact_checkpoint  = cp;
        d.attempt_resume    = ProgramAttemptResume{"cp-1", json{{"resume", 1}}};
        corpus.push_back(d);
        d.attempt_resume.reset();
        d.settled_branches = json{{"op-1", json{{"settled", true}}}};
        corpus.push_back(d);
    }
    {
        auto d                = base_run_data(1);
        d.continuation.state  = ContinuationState::Completed;
        d.terminal_result     = completed_result();
        corpus.push_back(d);
    }
    for (const ProgramRunRecordData& data : corpus) {
        const auto created = ProgramRunRecord::create(data, IdentityRule::Shallow);
        const auto parsed  = ProgramRunRecord::parse(created.serialize_canonical());
        EXPECT_EQ(parsed.id(), created.id());
        EXPECT_EQ(parsed.serialize_canonical(), created.serialize_canonical());
        EXPECT_EQ(parsed.logical_run_id(), created.logical_run_id());
    }

    const auto base       = base_run_data(1);
    const auto created    = ProgramRunRecord::create(base, IdentityRule::Shallow);
    auto       pre        = hand_built_shallow_run_preimage(base);
    pre["logical_run_id"] = base.run_id;
    const auto second_id  = neograph::program::detail::sha256_identity(
        "NeoGraph Program identity v1", "program-run-record/v2", neograph::detail::canonical_json_bytes(pre));
    ASSERT_NE(second_id, created.id());
    auto wire               = neograph::detail::parse_json_strict(created.serialize_canonical());
    wire["logical_run_id"]  = base.run_id;
    wire["id"]              = second_id;
    EXPECT_THROW((void)ProgramRunRecord::parse(neograph::detail::canonical_json_bytes(wire)), std::invalid_argument);
}

// Existing run-record versions and the relation version keep the ids they were written with: the ids are pinned as
// literals for the versions the other identity tests only compare against create.
TEST(ProgramRecordIdentity, ExistingRunRecordAndRelationVersionsKeepTheirPinnedIds) {
    const auto pinned_run = [](ProgramRunRecordData d, int version) {
        const auto record = ProgramRunRecord::create(std::move(d), IdentityRule::Text);
        EXPECT_EQ(schema_version_of(record.serialize_canonical()), version);
        return record.id();
    };
    const auto cp = CoreCheckpointIdentity{
        "main", digest('c'), program_root_core_thread_id("run-golden", digest('c')), "cp-1", 1};
    EXPECT_EQ(pinned_run(base_run_data(1), 3), "sha256:8ad7bf803d1174d1d704860e8c8706a4d219a551a76ced3d075f3dad5fbe2f9c");
    {
        auto d             = base_run_data(1);
        d.logical_run_id   = "logical-1";
        EXPECT_EQ(pinned_run(d, 4), "sha256:aac294038bb9ca4e1c1587150352d70563cb3e36d205acf19f1206853e67d296");
    }
    {
        auto d             = base_run_data(1);
        d.exact_checkpoint = cp;
        d.attempt_resume   = ProgramAttemptResume{"cp-1", json{{"resume", 1}}};
        EXPECT_EQ(pinned_run(d, 5), "sha256:2e32eb256062de45415eea4eefd6662d90acca6825736a6206ed4e42e8c6799e");
    }
    EXPECT_EQ(pinned_run(base_run_data(2), 7), "sha256:370759c1f3e7f02691679a57cef0012c7cad37616c462797e7f54ab818338138");
    const ProgramChildRecord open_child{
        "child-1", digest('4'), "{\"receipt\":1}", {json{{"x", 1}}, run_budget(), "trace-c1", "run-golden", 1},
        ProgramChildState::Dispatched, std::nullopt, 0};
    EXPECT_EQ(ProgramChildRelation::create(ProgramChildRelationData{"owner-golden", "run-golden", 0, open_child, 1},
                                           IdentityRule::Text)
                  .id(),
              "sha256:05726bc341cf977b4d432c9294a7fb017e22fdc39531e4b631e0164ea529398d");
}

// What create does today with a number that is an integer in one record and a floating-point value in another (not
// changed by this work): the canonical writer gives both the same text, so both rules give both records one id while the
// two values stay different in memory. Recorded here for the reader side, which must refuse a float-encoded integer.
TEST(ProgramRecordIdentity, CreateGivesAnIntegerAndAnIntegralFloatInAJsonMemberOneIdUnderBothRules) {
    const auto relation_with_input = [](json input, IdentityRule rule) {
        ProgramChildRecord child{
            "child-1", digest('4'), "{\"receipt\":1}",
            {std::move(input), run_budget(), "trace-c1", "run-golden", 1},
            ProgramChildState::Dispatched, std::nullopt, 0};
        return ProgramChildRelation::create(ProgramChildRelationData{"owner-golden", "run-golden", 0, std::move(child), 1},
                                            rule);
    };
    for (const IdentityRule rule : {IdentityRule::Text, IdentityRule::Shallow}) {
        const auto as_integer = relation_with_input(json{{"k", 1}}, rule);
        const auto as_float   = relation_with_input(json{{"k", 1.0}}, rule);
        EXPECT_TRUE(as_float.child().invocation.input["k"].is_number_float());
        EXPECT_FALSE(as_integer.child().invocation.input["k"].is_number_float());
        EXPECT_EQ(as_integer.serialize_canonical(), as_float.serialize_canonical());
        EXPECT_EQ(as_integer.id(), as_float.id());
    }
}

namespace {

json hand_built_checkpoint_json(const CoreCheckpointIdentity& cp) {
    return json{{"core_name", cp.core_name},
                {"core_generation_id", cp.core_generation_id},
                {"core_thread_id", cp.core_thread_id},
                {"checkpoint_id", cp.checkpoint_id},
                {"checkpoint_schema_version", cp.checkpoint_schema_version}};
}

std::string hand_built_journal_canonical(const ProgramJournalRecord& record) {
    const std::uint32_t schema_version = record.continuation.fence == 1 ? 1u : 2u;
    json continuation{{"operation_id", record.continuation.operation_id},
                      {"state", std::string(to_string(record.continuation.state))},
                      {"attempt", record.continuation.attempt}};
    if (schema_version >= 2) continuation["fence"] = record.continuation.fence;
    json body{{"format", "neograph-program-journal-record"},
              {"storage_schema_version", schema_version},
              {"previous_id", record.previous_id},
              {"run_id", record.run_id},
              {"program_version_id", record.program_version_id},
              {"bundle_id", record.bundle_id},
              {"sequence", record.sequence},
              {"continuation", std::move(continuation)},
              {"remaining_budget", budget_preimage(record.remaining_budget)},
              {"inflight_reservation", budget_preimage(record.inflight_reservation)},
              {"core_checkpoint",
               record.core_checkpoint ? hand_built_checkpoint_json(*record.core_checkpoint)
                                      : json(nullptr)},
              {"timestamp_ms", record.timestamp_ms}};
    body["id"] = neograph::program::detail::sha256_identity(
        "program-journal-record/v1", neograph::detail::canonical_json_bytes(body));
    return neograph::detail::canonical_json_bytes(body);
}

std::string_view raw_graph_type_string(neograph::graph::GraphEvent::Type type) {
    using Type = neograph::graph::GraphEvent::Type;
    switch (type) {
        case Type::NODE_START: return "node_start";
        case Type::NODE_END: return "node_end";
        case Type::LLM_TOKEN: return "llm_token";
        case Type::CHANNEL_WRITE: return "channel_write";
        case Type::INTERRUPT: return "interrupt";
        case Type::ERROR: return "error";
    }
    return "unknown";
}

json hand_built_typed_graph_event_json(const neograph::graph::TypedGraphEvent& payload) {
    using namespace neograph::graph;
    if (const auto* x = std::get_if<NodeStartEvent>(&payload)) {
        return json{{"type", "node_start"},
                    {"node", x->node_name},
                    {"retry", x->retry_attempt ? json(*x->retry_attempt) : json(nullptr)},
                    {"data", x->data}};
    }
    if (const auto* x = std::get_if<NodeEndEvent>(&payload)) {
        return json{{"type", "node_end"},
                    {"node", x->node_name},
                    {"goto", x->command_goto ? json(*x->command_goto) : json(nullptr)},
                    {"sends", x->send_count},
                    {"data", x->data}};
    }
    if (const auto* x = std::get_if<LlmTokenEvent>(&payload)) {
        return json{{"type", "llm_token"}, {"node", x->node_name}, {"token", x->token}};
    }
    if (const auto* x = std::get_if<ChannelWriteEvent>(&payload)) {
        return json{{"type", "channel_write"},
                    {"node", x->node_name},
                    {"channel", x->channel},
                    {"value", x->value}};
    }
    if (const auto* x = std::get_if<StateSnapshotEvent>(&payload)) {
        return json{{"type", "state_snapshot"}, {"state", x->state}};
    }
    if (const auto* x = std::get_if<RoutingEvent>(&payload)) {
        return json{{"type", "routing"},
                    {"goto", x->command_goto ? json(*x->command_goto) : json(nullptr)},
                    {"nodes", x->next_nodes},
                    {"step", x->step ? json(*x->step) : json(nullptr)},
                    {"data", x->data}};
    }
    if (const auto* x = std::get_if<SendDispatchEvent>(&payload)) {
        json items = json::array();
        for (const auto& s : x->sends) {
            items.push_back(
                json{{"target", s.target_node}, {"input", s.input}, {"source", s.source_node}});
        }
        return json{{"type", "send_dispatch"}, {"items", std::move(items)}};
    }
    if (const auto* x = std::get_if<InterruptEvent>(&payload)) {
        return json{{"type", "interrupt"},
                    {"node", x->node_name},
                    {"phase", x->phase ? json(*x->phase) : json(nullptr)},
                    {"checkpoint", x->checkpoint_id ? json(*x->checkpoint_id) : json(nullptr)},
                    {"data", x->data}};
    }
    if (const auto* x = std::get_if<ErrorEvent>(&payload)) {
        return json{
            {"type", "error"}, {"node", x->node_name}, {"message", x->message}, {"data", x->data}};
    }
    const auto& raw = std::get<RawGraphEvent>(payload);
    return json{{"type", "raw"},
                {"raw_type", std::string(raw_graph_type_string(raw.event.type))},
                {"node", raw.event.node_name},
                {"data", raw.event.data}};
}

json hand_built_event_payload_json(const ProgramEvent& ev) {
    switch (ev.kind) {
        case ProgramEventKind::Started:
            return budget_preimage(std::get<ProgramStartedEvent>(ev.payload).budget);
        case ProgramEventKind::OperationStarted: {
            const auto& op = std::get<ProgramOperationEvent>(ev.payload);
            return json{{"operation_kind", op.operation_kind}, {"input_digest", op.input_digest}};
        }
        case ProgramEventKind::Core:
            return hand_built_typed_graph_event_json(
                std::get<neograph::graph::TypedGraphEvent>(ev.payload));
        case ProgramEventKind::Emit: {
            const auto& em = std::get<ProgramEmitEvent>(ev.payload);
            return json{{"operation_id", em.operation_id}, {"value", em.value}};
        }
        case ProgramEventKind::CheckpointPublished:
            return hand_built_checkpoint_json(
                std::get<ProgramCheckpointEvent>(ev.payload).checkpoint);
        case ProgramEventKind::Terminal:
            return json{{"status", std::string(to_string(
                                       std::get<ProgramTerminalEvent>(ev.payload).status))}};
    }
    throw std::logic_error("unreachable ProgramEventKind");
}

std::string hand_built_event_canonical(const ProgramEvent& ev) {
    json body{{"format", "neograph-program-event"},
              {"storage_schema_version", ProgramEvent::STORAGE_SCHEMA_VERSION},
              {"sequence", ev.sequence},
              {"timestamp_ms", ev.timestamp_ms},
              {"run_id", ev.run_id},
              {"program_version_id", ev.program_version_id},
              {"bundle_id", ev.bundle_id},
              {"operation_id", ev.operation_id},
              {"core_generation_id", ev.core_generation_id},
              {"core_run_id", ev.core_run_id},
              {"trace_id", ev.trace_id},
              {"attempt", ev.attempt},
              {"kind", std::string(to_string(ev.kind))},
              {"payload", hand_built_event_payload_json(ev)}};
    body["id"] = neograph::program::detail::sha256_identity(
        "program-event/v1", neograph::detail::canonical_json_bytes(body));
    return neograph::detail::canonical_json_bytes(body);
}

json nested_array_around_null(std::size_t depth) {
    json value = nullptr;
    for (std::size_t i = 0; i < depth; ++i) {
        json arr = json::array();
        arr.push_back(std::move(value));
        value = std::move(arr);
    }
    return value;
}

}  // namespace

TEST(ProgramRecordIdentity, DirectJournalEmitterMatchesReferenceCanonicalBytesAndRefusesInvalid) {
    const std::string quoted_utf8 = "cp\"\\slash/\xc3\xa9";

    const auto first  = first_journal();
    const auto second = second_journal(first);
    const auto v2_bare = ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2,
         {"root", ContinuationState::Running, 1, 2}, run_budget(), {}, std::nullopt, 20});

    RunBudget retries_budget = run_budget();
    retries_budget.max_node_retries = 7;
    const auto v1_escaped_cp = ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 2,
         {"root", ContinuationState::Interrupted, 2, 1}, retries_budget, {},
         CoreCheckpointIdentity{"main", digest('c'), "thread\"\\/\xc3\xa9", quoted_utf8, 1},
         12345});
    const auto v2_escaped_cp = ProgramJournalRecord::create(
        {first.id, "run-golden", digest('a'), digest('b'), 3,
         {"root", ContinuationState::Completed, 4, 99}, retries_budget, {},
         CoreCheckpointIdentity{"main", digest('c'), "thread\"\\/\xc3\xa9", quoted_utf8, 2},
         98765});

    for (const auto& [name, rec] : std::vector<std::pair<std::string, ProgramJournalRecord>>{
             {"v1_first", first},
             {"v1_second", second},
             {"v2_bare", v2_bare},
             {"v1_escaped_cp", v1_escaped_cp},
             {"v2_escaped_cp", v2_escaped_cp},
         }) {
        const auto actual   = rec.serialize_canonical();
        const auto expected = hand_built_journal_canonical(rec);
        EXPECT_EQ(actual, expected) << name;
        const auto parsed = ProgramJournalRecord::parse(actual);
        EXPECT_EQ(parsed.id, rec.id) << name;
        EXPECT_EQ(parsed.serialize_canonical(), expected) << name;
    }

    // Non-root operation_id is refused by construction and direct emission does not mask a tampered one.
    EXPECT_THROW(
        (void)ProgramJournalRecord::create(
            {first.id, "run-golden", digest('a'), digest('b'), 2,
             {"op\"\\\n\xc3\xa9", ContinuationState::Running, 1, 1}, run_budget(), {},
             std::nullopt, 20}),
        std::invalid_argument);
    EXPECT_THROW(
        (void)ProgramJournalRecord::create(
            {first.id, "run-golden", digest('a'), digest('b'), 2,
             {"root", ContinuationState::Running, 1, 1}, run_budget(), {},
             CoreCheckpointIdentity{"main", digest('c'), "thread", "bad\nctrl", 1}, 20}),
        std::invalid_argument);
    {
        auto mutated = first;
        mutated.continuation.operation_id = "op-other";
        EXPECT_THROW((void)mutated.serialize_canonical(), std::invalid_argument);
    }
    {
        auto tampered = first;
        tampered.id   = digest('0');
        EXPECT_THROW((void)tampered.serialize_canonical(), std::invalid_argument);
    }
    EXPECT_THROW(
        (void)ProgramJournalRecord::create(
            {first.id, "run-golden", digest('a'), digest('b'), 2,
             {"root", ContinuationState::Running, 1, 1}, run_budget(), {},
             CoreCheckpointIdentity{"main", digest('c'), "thread", "\xff", 1}, 20}),
        std::invalid_argument);

    try {
        (void)ProgramJournalRecord::create(
            {first.id, "run-golden", digest('a'), digest('b'), 2,
             {"root", ContinuationState::Running, 1, 1}, run_budget(), {},
             CoreCheckpointIdentity{"main", digest('c'), "thread",
                                    std::string(neograph::detail::MAX_JSON_BYTES, 'x'), 1},
             20});
        FAIL() << "expected JsonLimitExceeded";
    } catch (const neograph::detail::JsonLimitExceeded& err) {
        EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Bytes);
    }
}

TEST(ProgramRecordIdentity, DirectEventEmitterMatchesReferenceCanonicalBytesAndEnforcesLimits) {
    using namespace neograph::graph;
    const std::string escaped_utf8 = "val\"\\ctrl\b\f\n\r\t\x01\x1f\xc3\xa9";

    auto all_events = events();
    {
        std::vector<Send> many_sends;
        many_sends.reserve(60);
        for (int i = 0; i < 60; ++i) {
            many_sends.push_back(Send{
                "target-" + std::to_string(i),
                json{{"i", i}, {"msg", escaped_utf8}, {"neg", -i - 1}},
                "src-" + std::to_string(i),
            });
        }
        all_events.emplace_back("send_dispatch_60", core(SendDispatchEvent{std::move(many_sends)}));
        all_events.emplace_back(
            "node_start_neg_retry",
            core(NodeStartEvent{"node\"a", -3, json{{"text", escaped_utf8}}}));
        all_events.emplace_back(
            "routing_neg_step",
            core(RoutingEvent{"next", {"n1", "n2"}, -7, json{{"escaped", escaped_utf8}}}));
        all_events.emplace_back(
            "llm_token_controls", core(LlmTokenEvent{"llm", escaped_utf8}));
        all_events.emplace_back(
            "error_controls",
            core(ErrorEvent{"n", escaped_utf8, json{{"ok", false}, {"arr", json::array({1, -2})}}}));
        all_events.emplace_back(
            "emit_controls",
            event(ProgramEventKind::Emit,
                  ProgramEmitEvent{"emit-op", json{{"text", escaped_utf8}, {"k", 1}}}));
    }

    for (const auto& [name, ev] : all_events) {
        const auto actual   = ev.serialize_canonical();
        const auto expected = hand_built_event_canonical(ev);
        EXPECT_EQ(actual, expected) << name;
        const auto parsed = ProgramEvent::parse(actual);
        EXPECT_EQ(parsed.id, ev.id) << name;
        EXPECT_EQ(parsed.serialize_canonical(), expected) << name;
    }

    // Tampered id and invalid UTF-8 refusals.
    {
        auto tampered = all_events.front().second;
        tampered.id   = digest('0');
        EXPECT_THROW((void)tampered.serialize_canonical(), std::invalid_argument);
    }
    EXPECT_THROW((void)core(LlmTokenEvent{"llm", "\xff"}), std::invalid_argument);

    // Exact MAX_JSON_DEPTH boundary for Emit (root = 1, payload = 2 => 253 nested arrays around null succeeds, 254 throws).
    {
        const auto max_ok = event(
            ProgramEventKind::Emit,
            ProgramEmitEvent{"emit-depth-ok", nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 3)});
        EXPECT_EQ(max_ok.serialize_canonical(), hand_built_event_canonical(max_ok));

        try {
            (void)event(ProgramEventKind::Emit,
                        ProgramEmitEvent{"emit-depth-over",
                                         nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 2)});
            FAIL() << "expected JsonLimitExceeded(Depth) for Emit";
        } catch (const neograph::detail::JsonLimitExceeded& err) {
            EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Depth);
        }
    }

    // Exact MAX_JSON_DEPTH boundary for SendDispatch (root = 1, payload = 2, items = 3, item = 4 => 251 nested arrays succeeds, 252 throws).
    {
        const auto max_ok = core(SendDispatchEvent{
            {Send{"t1", nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 5), "s1"}}});
        EXPECT_EQ(max_ok.serialize_canonical(), hand_built_event_canonical(max_ok));

        try {
            (void)core(SendDispatchEvent{
                {Send{"t1", nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 4), "s1"}}});
            FAIL() << "expected JsonLimitExceeded(Depth) for SendDispatchEvent";
        } catch (const neograph::detail::JsonLimitExceeded& err) {
            EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Depth);
        }
    }

    // MAX_JSON_BYTES boundary on Emit payload string.
    try {
        (void)event(ProgramEventKind::Emit,
                    ProgramEmitEvent{"emit-bytes-over",
                                     json(std::string(neograph::detail::MAX_JSON_BYTES, 'x'))});
        FAIL() << "expected JsonLimitExceeded(Bytes) for Emit";
    } catch (const neograph::detail::JsonLimitExceeded& err) {
        EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Bytes);
    }
}

namespace {

json hand_built_invocation_payload_json(const RunInvocation& inv) {
    json value{
        {"agent_id", inv.agent_id},
        {"artifact", inv.artifact
                         ? json{{"artifact_identity", inv.artifact->artifact_identity},
                                {"media_type", inv.artifact->media_type},
                                {"size_bytes", inv.artifact->size_bytes},
                                {"uri", inv.artifact->uri}}
                         : json(nullptr)},
        {"budget", budget_preimage(inv.budget)},
        {"correlation_id", inv.correlation_id},
        {"input", inv.input},
        {"message_sequence", inv.message_sequence},
        {"owner_scope", inv.owner_scope},
        {"parent_run_id", inv.parent_run_id},
        {"program_version_id", inv.program_version_id},
        {"protocol_revision", inv.protocol_revision},
        {"run_id", inv.run_id},
    };
    if (inv.selected_activation) {
        value["selected_activation"] = neograph::detail::parse_json_strict(
            inv.selected_activation->serialize_canonical());
    }
    return value;
}

std::string hand_built_invocation_canonical(const RunInvocation& inv) {
    auto       payload = hand_built_invocation_payload_json(inv);
    const auto id      = neograph::program::detail::sha256_identity(
        "program-run-invocation/v1", neograph::detail::canonical_json_bytes(payload));
    payload["format"]                 = "neograph-program-run-invocation";
    payload["storage_schema_version"] = RunInvocation::STORAGE_SCHEMA_VERSION;
    payload["id"]                     = id;
    payload["idempotency_key"]        = inv.idempotency_key;
    return neograph::detail::canonical_json_bytes(payload);
}

std::string hand_built_full_run_canonical(const ProgramRunRecordData& d,
                                          std::uint32_t               schema_version) {
    json continuation{{"attempt", d.continuation.attempt},
                      {"operation_id", d.continuation.operation_id},
                      {"state", std::string(to_string(d.continuation.state))}};
    if (schema_version >= 7) continuation["fence"] = d.continuation.fence;
    json body{
        {"binding_fingerprint", d.binding_fingerprint},
        {"bundle_id", d.bundle_id},
        {"child_depth", d.child_depth},
        {"continuation", std::move(continuation)},
        {"created_at_ms", d.created_at_ms},
        {"effect_sequence", d.effect_sequence},
        {"event_sequence", d.event_sequence},
        {"exact_checkpoint",
         d.exact_checkpoint ? hand_built_checkpoint_json(*d.exact_checkpoint) : json(nullptr)},
        {"exact_checkpoint_content_id",
         d.exact_checkpoint_content_id ? json(*d.exact_checkpoint_content_id) : json(nullptr)},
        {"fork_receipt",
         d.fork_receipt ? neograph::detail::parse_json_strict(d.fork_receipt->serialize_canonical())
                        : json(nullptr)},
        {"fork_source_checkpoint_id",
         d.fork_source_checkpoint_id ? json(*d.fork_source_checkpoint_id) : json(nullptr)},
        {"fork_source_program_version_id",
         d.fork_source_program_version_id ? json(*d.fork_source_program_version_id)
                                          : json(nullptr)},
        {"fork_source_run_id", d.fork_source_run_id ? json(*d.fork_source_run_id) : json(nullptr)},
        {"format", "neograph-program-run-record"},
        {"invocation", neograph::detail::parse_json_strict(d.invocation.serialize_canonical())},
        {"journal_head", d.journal_head},
        {"owner_scope", d.owner_scope},
        {"pending_effect",
         d.pending_effect
             ? neograph::detail::parse_json_strict(d.pending_effect->serialize_canonical())
             : json(nullptr)},
        {"pending_input",
         d.pending_input ? neograph::detail::parse_json_strict(d.pending_input->serialize_canonical())
                         : json(nullptr)},
        {"program_version_id", d.program_version_id},
        {"recorded_binding_set_fingerprint",
         d.recorded_binding_set_fingerprint ? json(*d.recorded_binding_set_fingerprint)
                                            : json(nullptr)},
        {"remaining_budget", budget_preimage(d.remaining_budget)},
        {"run_id", d.run_id},
        {"storage_schema_version", schema_version},
        {"terminal_result",
         d.terminal_result
             ? neograph::detail::parse_json_strict(d.terminal_result->serialize_canonical())
             : json(nullptr)},
        {"updated_at_ms", d.updated_at_ms},
    };
    if (!d.logical_run_id.empty()) body["logical_run_id"] = d.logical_run_id;
    if (d.attempt_resume) {
        body["attempt_resume"] = json{{"checkpoint_id", d.attempt_resume->checkpoint_id},
                                      {"value", d.attempt_resume->value}};
    }
    if (d.settled_branches) body["settled_branches"] = *d.settled_branches;
    body["id"] = neograph::program::detail::sha256_identity(
        "NeoGraph Program identity v1", "program-run-record/v1",
        neograph::detail::canonical_json_bytes(body));
    return neograph::detail::canonical_json_bytes(body);
}

std::string hand_built_relation_head_canonical(const ProgramChildRelationHeadData& d) {
    json body{{"format", "neograph-program-child-relation-head"},
              {"storage_schema_version", ProgramChildRelationHead::STORAGE_SCHEMA_VERSION},
              {"owner_scope", d.owner_scope},
              {"parent_run_id", d.parent_run_id},
              {"epoch", d.epoch},
              {"count", d.count},
              {"open_count", d.open_count},
              {"committed_budget", budget_preimage(d.committed_budget)},
              {"closed", d.closed},
              {"closed_by", d.closed_by}};
    body["id"] = neograph::program::detail::sha256_identity(
        "program-child-relation-head/v1", neograph::detail::canonical_json_bytes(body));
    return neograph::detail::canonical_json_bytes(body);
}

}  // namespace

TEST(ProgramRecordIdentity, DirectInvocationRunRecordAndRelationEmittersMatchReferenceAndEnforceLimits) {
    namespace pd = neograph::program::detail;
    const std::string escaped_utf8 = "val\"\\ctrl\b\f\n\r\t\x01\x1f\xc3\xa9";

    RunInvocation rich_inv = invocation();
    rich_inv.owner_scope   = "owner\"\\/\xc3\xa9";
    rich_inv.correlation_id = "corr\"\\/\xc3\xa9";
    rich_inv.idempotency_key = "idem\"\\/\xc3\xa9";
    rich_inv.budget.max_node_retries = 5;
    rich_inv.input         = json{{"escaped", escaped_utf8}, {"arr", json::array({1, -7, true, nullptr})}};
    rich_inv.artifact      = InvocationArtifactReference{digest('e'), "uri://a\"b", "application/json", 4096};
    rich_inv.selected_activation = ProgramActivation::create({rich_inv.owner_scope, digest('a'), 3, digest('5')});

    EXPECT_EQ(rich_inv.serialize_canonical(), hand_built_invocation_canonical(rich_inv));
    EXPECT_EQ(rich_inv.canonical_payload(),
              neograph::detail::canonical_json_bytes(hand_built_invocation_payload_json(rich_inv)));

    const auto make_case = [&](std::uint64_t fence, bool logical, bool resume, bool settled, bool effect,
                               bool terminal) {
        ProgramRunRecordData d = base_run_data(fence);
        d.owner_scope          = rich_inv.owner_scope;
        d.invocation           = rich_inv;
        d.recorded_binding_set_fingerprint = digest('7');
        const CoreCheckpointIdentity cp{
            "main\"\\/\xc3\xa9",
            terminal ? digest('c') : std::string("gen\"\\/\xc3\xa9"),
            program_root_core_thread_id(d.run_id, digest('c')),
            "cp\"1",
            2};
        d.exact_checkpoint            = cp;
        d.exact_checkpoint_content_id = digest('d');
        if (logical) d.logical_run_id = "logical-run\"1";
        if (resume) d.attempt_resume = ProgramAttemptResume{"cp\"1", json{{"k", escaped_utf8}}};
        if (settled) d.settled_branches = json{{"op-1", json{{"ok", true}, {"msg", escaped_utf8}}}};
        d.pending_input = ProgramPendingInput(ProgramPendingInputData{
            "root", "call-1", ProgramPendingInputKind::Input, json::object(), json{{"p", escaped_utf8}},
            std::nullopt, "ask", json{{"v", 1}}, ProgramPendingState::Consumed, json{{"ans", 2}}, "int-1"});
        if (effect) {
            d.pending_input.reset();
            d.pending_effect = ProgramPendingEffect(ProgramPendingEffectData{
                "root", "call-2", "eff-1", json::object(), json{{"e", escaped_utf8}}, std::nullopt,
                EffectMode::Brokered, ProgramEffectIdempotency::Idempotent, "node-e", json{{"v", 2}},
                ProgramPendingState::Consumed, ProgramEffectReconciliation::Completed, json{{"res", true}},
                "int-2"});
        }
        d.fork_receipt = ForkCompatibilityReceipt({
            d.owner_scope, "src-run", digest('a'), "src-cp", d.program_version_id,
            ForkCompatibilityStatus::Compatible, {},
        }).with_initial_resume_binding(std::nullopt, json{{"fork", 1}});
        d.fork_source_run_id             = "src-run";
        d.fork_source_program_version_id = digest('a');
        d.fork_source_checkpoint_id      = "src-cp";
        if (terminal) {
            d.continuation.state = ContinuationState::Completed;
            d.terminal_result    = completed_result(d.run_id, d.continuation.attempt, json{{"out", escaped_utf8}}, cp);
        }
        return d;
    };

    struct CaseSpec {
        const char*          name;
        ProgramRunRecordData data;
        std::uint32_t        schema_version;
    };
    std::vector<CaseSpec> cases{
        {"v3_base", make_case(1, false, false, false, false, true), 3},
        {"v4_logical", make_case(1, true, false, false, true, false), 4},
        {"v5_resume", make_case(1, true, true, false, false, false), 5},
        {"v6_settled", make_case(1, true, true, true, false, false), 6},
        {"v7_fenced", make_case(4, true, true, true, true, false), 7},
    };
    for (const auto& c : cases) {
        const auto expected = hand_built_full_run_canonical(c.data, c.schema_version);
        const auto rec      = ProgramRunRecord::create(c.data, IdentityRule::Text);
        EXPECT_EQ(rec.serialize_canonical(), expected) << c.name;
        const auto parsed = ProgramRunRecord::parse(expected);
        EXPECT_EQ(parsed.id(), rec.id()) << c.name;

        const auto measured = pd::RunRecordAccess::create_measured(c.data);
        EXPECT_EQ(measured.serialize_canonical(), expected) << c.name;
        const auto walks_before = pd::RunRecordAccess::text_measure_walks_for_testing();
        const auto tm           = pd::RunRecordAccess::text_measure(measured);
        EXPECT_EQ(pd::RunRecordAccess::text_measure_walks_for_testing(), walks_before) << c.name;
        const auto direct_tm = neograph::detail::canonical_json_text_measure(expected);
        EXPECT_EQ(tm.charge, direct_tm.charge) << c.name;
        EXPECT_EQ(tm.depth, direct_tm.depth) << c.name;
        EXPECT_EQ(tm.input_charge, neograph::detail::canonical_json_value_charge(c.data.invocation.input)) << c.name;
    }

    // create_derived: reuse, parsed-previous reuse, fallback on modified invocation, and identity guard refusal.
    {
        auto d0          = make_case(1, true, false, false, false, false);
        const auto first = pd::RunRecordAccess::create_measured(d0);

        auto d1                     = d0;
        d1.event_sequence           = 9;
        d1.updated_at_ms            = 55;
        const auto derived_text     = pd::RunRecordAccess::create_derived(first, d1, IdentityRule::Text);
        const auto fresh_text       = ProgramRunRecord::create(d1, IdentityRule::Text);
        EXPECT_EQ(derived_text.id(), fresh_text.id());
        EXPECT_EQ(derived_text.serialize_canonical(), fresh_text.serialize_canonical());

        const auto parsed_prev      = ProgramRunRecord::parse(first.serialize_canonical());
        const auto derived_from_parsed =
            pd::RunRecordAccess::create_derived(parsed_prev, d1, IdentityRule::Text);
        EXPECT_EQ(derived_from_parsed.id(), fresh_text.id());
        EXPECT_EQ(derived_from_parsed.serialize_canonical(), fresh_text.serialize_canonical());

        const auto shallow_first = ProgramRunRecord::create(d0, IdentityRule::Shallow);
        const auto shallow_derived =
            pd::RunRecordAccess::create_derived(shallow_first, d1, IdentityRule::Shallow);
        const auto shallow_fresh = ProgramRunRecord::create(d1, IdentityRule::Shallow);
        EXPECT_EQ(shallow_derived.id(), shallow_fresh.id());
        EXPECT_EQ(shallow_derived.serialize_canonical(), shallow_fresh.serialize_canonical());

        // Copying invocation from the previous immutable record hits CachedRunInvocation reuse even though
        // json copy ctor allocates fresh doc_id_ values on the wrapper.
        auto d_reused             = d1;
        d_reused.invocation       = first.invocation();
        const auto derived_reused = pd::RunRecordAccess::create_derived(first, d_reused, IdentityRule::Text);
        EXPECT_TRUE(pd::RunRecordAccess::shares_cached_invocation_for_testing(first, derived_reused));
        EXPECT_EQ(derived_reused.id(), fresh_text.id());
        EXPECT_EQ(derived_reused.serialize_canonical(), fresh_text.serialize_canonical());

        auto d_parsed_reused       = d1;
        d_parsed_reused.invocation = parsed_prev.invocation();
        const auto derived_parsed_reused =
            pd::RunRecordAccess::create_derived(parsed_prev, d_parsed_reused, IdentityRule::Text);
        EXPECT_TRUE(
            pd::RunRecordAccess::shares_cached_invocation_for_testing(parsed_prev, derived_parsed_reused));
        EXPECT_EQ(derived_parsed_reused.id(), fresh_text.id());

        auto d_shallow_reused       = d1;
        d_shallow_reused.invocation = shallow_first.invocation();
        neograph::program::detail::reset_v3_work_counts();
        const auto shallow_reused_derived =
            pd::RunRecordAccess::create_derived(shallow_first, d_shallow_reused, IdentityRule::Shallow);
        EXPECT_TRUE(
            pd::RunRecordAccess::shares_cached_invocation_for_testing(shallow_first, shallow_reused_derived));
        EXPECT_EQ(neograph::program::detail::v3_work_counts().identity_hashes, 1u);
        EXPECT_EQ(shallow_reused_derived.id(), shallow_fresh.id());
        EXPECT_EQ(shallow_reused_derived.serialize_canonical(), shallow_fresh.serialize_canonical());

        // Fallback when caller changes invocation input while keeping owner/run/version.
        auto d_mod_input               = d1;
        d_mod_input.invocation.input   = json{{"modified", true}};
        const auto derived_mod         = pd::RunRecordAccess::create_derived(first, d_mod_input, IdentityRule::Text);
        const auto fresh_mod           = ProgramRunRecord::create(d_mod_input, IdentityRule::Text);
        EXPECT_FALSE(pd::RunRecordAccess::shares_cached_invocation_for_testing(first, derived_mod));
        EXPECT_EQ(derived_mod.id(), fresh_mod.id());
        EXPECT_EQ(derived_mod.serialize_canonical(), fresh_mod.serialize_canonical());

        // Sibling root handle sharing doc_id_ via JsonTree::view:
        // unmutated view reuses CachedRunInvocation, while in-place mutation preserves doc_id_ and
        // must bypass CachedRunInvocation.
        auto d_shared_src                 = d0;
        d_shared_src.invocation.input     = json::parse(R"({"nested":{"v":1},"tag":"a"})");
        const auto prev_shared            = pd::RunRecordAccess::create_measured(d_shared_src);
        json view_root = neograph::detail::JsonTree::view(
            prev_shared.invocation().input,
            neograph::detail::JsonTree::root(prev_shared.invocation().input));
        EXPECT_TRUE(neograph::detail::JsonTree::same_document(prev_shared.invocation().input, view_root));

        auto d_view_unmutated             = d1;
        d_view_unmutated.invocation.input = view_root;
        const auto derived_view_hit =
            pd::RunRecordAccess::create_derived(prev_shared, d_view_unmutated, IdentityRule::Text);
        EXPECT_TRUE(pd::RunRecordAccess::shares_cached_invocation_for_testing(prev_shared, derived_view_hit));

        view_root["tag"] = "mutated";
        EXPECT_TRUE(neograph::detail::JsonTree::same_document(prev_shared.invocation().input, view_root));
        auto d_view_mutated               = d1;
        d_view_mutated.invocation.input   = view_root;
        const auto derived_view_miss =
            pd::RunRecordAccess::create_derived(prev_shared, d_view_mutated, IdentityRule::Text);
        const auto fresh_view_mutated = ProgramRunRecord::create(d_view_mutated, IdentityRule::Text);
        EXPECT_FALSE(
            pd::RunRecordAccess::shares_cached_invocation_for_testing(prev_shared, derived_view_miss));
        EXPECT_EQ(derived_view_miss.id(), fresh_view_mutated.id());
        EXPECT_EQ(derived_view_miss.serialize_canonical(), fresh_view_mutated.serialize_canonical());

        auto bad_owner          = d1;
        bad_owner.owner_scope   = "other-owner";
        EXPECT_THROW((void)pd::RunRecordAccess::create_derived(first, bad_owner), std::invalid_argument);
        auto bad_run            = d1;
        bad_run.run_id          = "other-run";
        EXPECT_THROW((void)pd::RunRecordAccess::create_derived(first, bad_run), std::invalid_argument);
        auto bad_ver            = d1;
        bad_ver.program_version_id = digest('9');
        EXPECT_THROW((void)pd::RunRecordAccess::create_derived(first, bad_ver), std::invalid_argument);
    }

    // ProgramChildRelationHead parity (empty and closed with retries & escaped closed_by)
    // and ProgramChildRelation parity (Text & Shallow).
    {
        const ProgramChildRelationData rel_data{
            rich_inv.owner_scope,
            "run\"parent",
            1,
            ProgramChildRecord{
                "child\"1",
                digest('4'),
                "{\"r\":\"v\\\"\xc3\xa9\"}",
                {json{{"msg", escaped_utf8}}, run_budget(), "trace\"child", "run\"parent", 1},
                ProgramChildState::Completed,
                completed_result("child\"1", 1, json{{"res", escaped_utf8}}),
                0,
            },
            2};
        const auto rel_text    = ProgramChildRelation::create(rel_data, IdentityRule::Text);
        const auto rel_shallow = ProgramChildRelation::create(rel_data, IdentityRule::Shallow);
        auto       shallow_pre = hand_built_shallow_relation_preimage(rel_data);
        EXPECT_EQ(rel_shallow.id(),
                  pd::sha256_identity("NeoGraph Program identity v1", "program-child-relation/v2",
                                      neograph::detail::canonical_json_bytes(shallow_pre)));
        EXPECT_EQ(ProgramChildRelation::parse(rel_text.serialize_canonical()).id(), rel_text.id());
        EXPECT_EQ(ProgramChildRelation::parse(rel_shallow.serialize_canonical()).id(), rel_shallow.id());

        const auto empty_head = ProgramChildRelationHead::empty(rich_inv.owner_scope, "parent-1");
        EXPECT_EQ(empty_head.serialize_canonical(), hand_built_relation_head_canonical(empty_head.data()));

        ProgramChildRelationHeadData hd;
        hd.owner_scope      = rich_inv.owner_scope;
        hd.parent_run_id    = "parent\"1";
        hd.epoch            = 5;
        hd.count            = 3;
        hd.open_count       = 1;
        hd.committed_budget = RunBudget{10, 20, 30, 0, 2, 4, 1, 0, 5};
        hd.closed           = true;
        hd.closed_by        = "closer\"\\\n\xc3\xa9";
        const auto full_head = ProgramChildRelationHead::create(hd);
        EXPECT_EQ(full_head.serialize_canonical(), hand_built_relation_head_canonical(hd));
        EXPECT_EQ(ProgramChildRelationHead::parse(full_head.serialize_canonical()).id(), full_head.id());
    }

    // Exact MAX_JSON_DEPTH boundary in RunInvocation::input embedded in ProgramRunRecord:
    // root = 1, invocation = 2 => MAX_JSON_DEPTH - 3 arrays around null has depth MAX_JSON_DEPTH (256) and passes;
    // MAX_JSON_DEPTH - 2 passes standalone RunInvocation (depth 256) but exceeds MAX_JSON_DEPTH (257) inside ProgramRunRecord.
    {
        auto d_ok             = base_run_data();
        d_ok.invocation.input = nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 3);
        const auto rec_ok     = ProgramRunRecord::create(d_ok, IdentityRule::Text);
        EXPECT_EQ(pd::RunRecordAccess::text_measure(rec_ok).depth, neograph::detail::MAX_JSON_DEPTH);

        auto d_over             = base_run_data();
        d_over.invocation.input = nested_array_around_null(neograph::detail::MAX_JSON_DEPTH - 2);
        EXPECT_NO_THROW((void)d_over.invocation.serialize_canonical());
        try {
            (void)ProgramRunRecord::create(d_over, IdentityRule::Text);
            FAIL() << "expected JsonLimitExceeded(Depth) for ProgramRunRecord nested invocation input";
        } catch (const neograph::detail::JsonLimitExceeded& err) {
            EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Depth);
        }
    }

    // Invalid UTF-8 & MAX_JSON_BYTES refusal on RunInvocation / ProgramRunRecord.
    {
        auto bad_utf8              = base_run_data();
        bad_utf8.invocation.input  = json("\xff");
        EXPECT_THROW((void)ProgramRunRecord::create(bad_utf8, IdentityRule::Text), std::invalid_argument);

        auto big_bytes             = base_run_data();
        big_bytes.invocation.input = json(std::string(neograph::detail::MAX_JSON_BYTES, 'x'));
        try {
            (void)ProgramRunRecord::create(big_bytes, IdentityRule::Text);
            FAIL() << "expected JsonLimitExceeded(Bytes) for ProgramRunRecord";
        } catch (const neograph::detail::JsonLimitExceeded& err) {
            EXPECT_EQ(err.limit(), neograph::detail::JsonLimit::Bytes);
        }
    }
}

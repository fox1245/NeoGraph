#include <neograph/program/invocation.h>
#include <neograph/provider_outcome_codec.h>

#include "canonical_json.h"
#include "record_v3_typed.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace {
using neograph::json;
using namespace neograph::program;

RunInvocation invocation() {
    RunInvocation value;
    value.owner_scope = "tenant:alpha";
    value.agent_id = "agent:planner";
    value.program_version_id = "sha256:" + std::string(64, 'a');
    value.run_id = "run-1";
    value.budget.max_core_steps = 20;
    value.input = json{{"z", 2}, {"a", json{{"prompt", "hello"}}}};
    value.message_sequence = 1;
    value.idempotency_key = "message-1";
    value.correlation_id = "corr-1";
    return value;
}

ProgramResultData sample_result_data() {
    ProgramResultData data;
    data.status             = ProgramTerminalStatus::Completed;
    data.run_id             = "run-1";
    data.program_version_id = "sha256:" + std::string(64, 'a');
    data.bundle_id          = "sha256:" + std::string(64, 'b');
    data.operation_id       = "root";
    data.attempt            = 1;
    data.output             = json{{"ok", true}};
    return data;
}
}  // namespace

TEST(RunInvocationTest, CanonicalRoundTripAndObjectOrder) {
    auto first = invocation();
    first.validate();
    auto second = first;
    second.input = json{{"a", json{{"prompt", "hello"}}}, {"z", 2}};

    EXPECT_EQ(first.canonical_identity(), second.canonical_identity());
    const auto stored = first.serialize_canonical();
    const auto parsed = RunInvocation::parse(stored);
    EXPECT_EQ(parsed.protocol_revision, first.protocol_revision);
    EXPECT_EQ(parsed.owner_scope, first.owner_scope);
    EXPECT_EQ(parsed.agent_id, first.agent_id);
    EXPECT_EQ(parsed.program_version_id, first.program_version_id);
    EXPECT_EQ(parsed.run_id, first.run_id);
    EXPECT_EQ(parsed.parent_run_id, first.parent_run_id);
    EXPECT_EQ(parsed.budget, first.budget);
    EXPECT_EQ(parsed.canonical_payload(), first.canonical_payload());
    EXPECT_EQ(parsed.message_sequence, first.message_sequence);
    EXPECT_EQ(parsed.idempotency_key, first.idempotency_key);
    EXPECT_EQ(parsed.correlation_id, first.correlation_id);
    EXPECT_EQ(parsed.artifact, first.artifact);
    EXPECT_EQ(parsed, first);
    EXPECT_EQ(parsed.serialize_canonical(), stored);
    json encoded;
    to_json(encoded, first);
    RunInvocation decoded;
    from_json(encoded, decoded);
    EXPECT_EQ(decoded, first);
}

TEST(RunInvocationTest, RequiredOwnerAndSequenceFieldsAreFailClosed) {
    auto missing_owner = invocation();
    missing_owner.owner_scope.clear();
    EXPECT_THROW(missing_owner.validate(), std::invalid_argument);

    auto zero_sequence = invocation();
    zero_sequence.message_sequence = 0;
    EXPECT_THROW(zero_sequence.validate(), std::invalid_argument);
}

TEST(RunInvocationTest, IdempotencyIsStrictAndOwnerScoped) {
    const auto first = invocation();
    EXPECT_EQ(compare_invocations(first, first), InvocationIdempotencyResult::Duplicate);

    auto changed_input = first;
    changed_input.input["z"] = 3;
    EXPECT_EQ(compare_invocations(first, changed_input), InvocationIdempotencyResult::Conflict);

    auto changed_owner = first;
    changed_owner.owner_scope = "tenant:other";
    EXPECT_EQ(compare_invocation_idempotency(first, changed_owner),
              InvocationIdempotencyResult::Conflict);

    auto changed_sequence = first;
    changed_sequence.message_sequence = 2;
    EXPECT_EQ(compare_invocations(first, changed_sequence), InvocationIdempotencyResult::Conflict);

    auto different_key = first;
    different_key.idempotency_key = "message-2";
    EXPECT_EQ(compare_invocations(first, different_key), InvocationIdempotencyResult::Distinct);
}

TEST(InvocationTerminalTest, UnknownStatusAndDiagnosticNeverBecomeSuccess) {
    InvocationDiagnostic diagnostic;
    diagnostic.code = "REMOTE_STATE";
    diagnostic.message = "Peer returned an extension status";
    diagnostic.severity_value = "vendor_warning";
    diagnostic.witness = json{{"raw", true}};

    const auto terminal = InvocationTerminal::create(
        "vendor_terminal_state", json{{"partial", true}}, {diagnostic});
    EXPECT_EQ(terminal.status, InvocationTerminalStatus::Unknown);
    EXPECT_TRUE(terminal.failed());
    EXPECT_FALSE(terminal.succeeded());

    const auto parsed = InvocationTerminal::parse(terminal.serialize_canonical());
    ASSERT_EQ(parsed.diagnostics.size(), 1U);
    EXPECT_EQ(parsed.status, InvocationTerminalStatus::Unknown);
    EXPECT_EQ(parsed.status_value, "vendor_terminal_state");
    EXPECT_EQ(parsed.diagnostics.front().severity, InvocationDiagnosticSeverity::Unknown);
    EXPECT_EQ(parsed.diagnostics.front().severity_value, "vendor_warning");
}

TEST(InvocationTerminalTest, CompletedIsTheOnlySuccessfulTerminal) {
    const auto terminal = InvocationTerminal::create("completed");
    EXPECT_TRUE(terminal.succeeded());
    EXPECT_FALSE(terminal.failed());
    EXPECT_FALSE(InvocationTerminal::create("unknown").succeeded());
}

// RunInvocation content_digest hashes canonical stored JSON without id under
// program-run-invocation-content/v1, including format and
// storage_schema_version, and recomputes from live struct state on each call.
TEST(ProgramInvocationTest, ContentDigestTracksMutatedInvocationAndIncludesEnvelope) {
    const auto first      = invocation();
    auto       without_id = detail::parse_json_strict(first.serialize_canonical());
    without_id.erase("id");

    const auto expected = detail::sha256_identity(
        "NeoGraph Program identity v1", "program-run-invocation-content/v1",
        detail::canonical_json_bytes(without_id));
    EXPECT_EQ(detail::RunInvocationAccess::content_digest(first), expected);
    EXPECT_NE(expected, first.id());

    auto without_format = without_id;
    without_format.erase("format");
    EXPECT_NE(detail::sha256_identity(
                  "NeoGraph Program identity v1", "program-run-invocation-content/v1",
                  detail::canonical_json_bytes(without_format)),
              expected);

    auto without_version = without_id;
    without_version.erase("storage_schema_version");
    EXPECT_NE(detail::sha256_identity(
                  "NeoGraph Program identity v1", "program-run-invocation-content/v1",
                  detail::canonical_json_bytes(without_version)),
              expected);

    EXPECT_NE(detail::sha256_identity(
                  "NeoGraph Program identity v1", "program-run-invocation/v1",
                  detail::canonical_json_bytes(without_id)),
              expected);

    auto reordered  = first;
    reordered.input = json{{"a", json{{"prompt", "hello"}}}, {"z", 2}};
    EXPECT_EQ(detail::RunInvocationAccess::content_digest(reordered), expected);

    auto       mutable_inv = invocation();
    const auto d0          = detail::RunInvocationAccess::content_digest(mutable_inv);
    auto       copied      = mutable_inv;
    EXPECT_EQ(detail::RunInvocationAccess::content_digest(copied), d0);

    copied.idempotency_key      = "message-2";
    mutable_inv.idempotency_key = "message-3";
    EXPECT_EQ(copied.id(), mutable_inv.id());

    const auto d_copied  = detail::RunInvocationAccess::content_digest(copied);
    const auto d_mutated = detail::RunInvocationAccess::content_digest(mutable_inv);
    EXPECT_NE(d_copied, d0);
    EXPECT_NE(d_mutated, d0);
    EXPECT_NE(d_copied, d_mutated);
}

// Every non-id member of RunInvocation participates in content_digest, and
// invalid fields fail closed with std::invalid_argument.
TEST(ProgramInvocationTest, ContentDigestBindsEveryFieldAndFailsClosedOnInvalidState) {
    const auto base        = invocation();
    const auto base_digest = detail::RunInvocationAccess::content_digest(base);

    auto changed_owner = base;
    changed_owner.owner_scope = "tenant:beta";
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_owner), base_digest);

    auto changed_agent = base;
    changed_agent.agent_id = "agent:worker";
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_agent), base_digest);

    auto changed_version = base;
    changed_version.program_version_id = "sha256:" + std::string(64, 'b');
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_version), base_digest);

    auto changed_run = base;
    changed_run.run_id = "run-2";
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_run), base_digest);

    auto with_parent = base;
    with_parent.parent_run_id = "parent-1";
    EXPECT_NE(detail::RunInvocationAccess::content_digest(with_parent), base_digest);

    auto changed_budget = base;
    changed_budget.budget.max_core_steps = 21;
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_budget), base_digest);

    auto with_node_retries = base;
    with_node_retries.budget.max_node_retries = 3;
    EXPECT_NE(detail::RunInvocationAccess::content_digest(with_node_retries), base_digest);

    auto changed_input = base;
    changed_input.input = json{{"z", 99}, {"a", json{{"prompt", "hello"}}}};
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_input), base_digest);

    auto changed_sequence = base;
    changed_sequence.message_sequence = 2;
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_sequence), base_digest);

    auto changed_corr = base;
    changed_corr.correlation_id = "corr-2";
    EXPECT_NE(detail::RunInvocationAccess::content_digest(changed_corr), base_digest);

    auto with_artifact = base;
    with_artifact.artifact =
        InvocationArtifactReference{"art-1", "mem://art-1", "application/json", 42};
    EXPECT_NE(detail::RunInvocationAccess::content_digest(with_artifact), base_digest);

    auto with_activation = base;
    with_activation.selected_activation = ProgramActivation::create(ProgramActivationData{
        base.owner_scope, base.program_version_id, 1, "sha256:" + std::string(64, 'c')});
    EXPECT_NE(detail::RunInvocationAccess::content_digest(with_activation), base_digest);

    auto bad_revision              = base;
    bad_revision.protocol_revision = 99;
    EXPECT_THROW((void)detail::RunInvocationAccess::content_digest(bad_revision),
                 std::invalid_argument);

    auto missing_owner = base;
    missing_owner.owner_scope.clear();
    EXPECT_THROW((void)detail::RunInvocationAccess::content_digest(missing_owner),
                 std::invalid_argument);

    auto zero_sequence            = base;
    zero_sequence.message_sequence = 0;
    EXPECT_THROW((void)detail::RunInvocationAccess::content_digest(zero_sequence),
                 std::invalid_argument);

    auto missing_key = base;
    missing_key.idempotency_key.clear();
    EXPECT_THROW((void)detail::RunInvocationAccess::content_digest(missing_key),
                 std::invalid_argument);

    auto child_with_activation          = with_activation;
    child_with_activation.parent_run_id = "parent-1";
    EXPECT_THROW((void)detail::RunInvocationAccess::content_digest(child_with_activation),
                 std::invalid_argument);
}

// A durable ProgramResult is persistable, its content_digest equals its
// verified id, and an unvalidated empty sentinel is rejected.
TEST(ProgramInvocationTest, PersistableResultContentDigestEqualsVerifiedId) {
    const auto result = ProgramResult::create(sample_result_data());
    const auto parsed = ProgramResult::parse(result.serialize_canonical());

    EXPECT_TRUE(detail::ProgramResultAccess::is_persistable(result));
    EXPECT_EQ(detail::ProgramResultAccess::content_digest(result), result.id());

    EXPECT_TRUE(detail::ProgramResultAccess::is_persistable(parsed));
    EXPECT_EQ(detail::ProgramResultAccess::content_digest(parsed), result.id());

    EXPECT_THROW((void)detail::ProgramResultAccess::content_digest(ProgramResult{}),
                 std::invalid_argument);
}

// A ProgramResult whose native provider failure evidence lacks durable archive
// custody reports is_persistable == false and throws std::runtime_error from
// content_digest.
TEST(ProgramInvocationTest, UnpersistableResultIsReportedAndRefusedByContentDigest) {
    auto data   = sample_result_data();
    data.status = ProgramTerminalStatus::Failed;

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

    const auto unpersistable = detail::ProgramResultAccess::create_for_runtime(
        std::move(data), "tenant:alpha", nullptr);
    EXPECT_FALSE(unpersistable.id().empty());
    EXPECT_FALSE(detail::ProgramResultAccess::is_persistable(unpersistable));
    EXPECT_THROW((void)unpersistable.serialize_canonical(), std::runtime_error);
    EXPECT_THROW((void)detail::ProgramResultAccess::content_digest(unpersistable),
                 std::runtime_error);
}

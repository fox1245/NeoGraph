#include <neograph/a2a/collaboration.h>

#ifdef NEOGRAPH_A2A_PROGRAM
#include <neograph/a2a/client.h>
#include <neograph/a2a/program_adapter.h>
#include <neograph/a2a/server.h>
#include <neograph/graph/node.h>
#include <neograph/program/program.h>
#include <neograph/program/store.h>
#endif

#include <gtest/gtest.h>

#define CPPHTTPLIB_OPENSSL_SUPPORT
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
namespace {

using namespace neograph::a2a;
using neograph::json;

CollaborationLink make_link() {
    CollaborationLinkSpec spec;
    spec.link_id = "link-1";
    spec.sender_owner_scope = "owner-a";
    spec.receiver_owner_scope = "owner-b";
    spec.sender_agent_id = "coordinator-a";
    spec.receiver_agent_id = "executor-b";
    spec.task_scope = "bounded-coding-task";
    spec.capability_allowlist = {"code-read", "code-write"};
    spec.effect_allowlist = {"artifact-publish"};
    spec.artifact_allowlist = {"artifact-1"};
    spec.cancellation_rights = {"sender", "receiver"};
    spec.message_kind_allowlist = {
        "request", "progress", "artifact", "correction", "retry", "completed",
        "failed", "canceled", "rejected", "auth-required", "terminal",
        "vendor-terminal-unknown"};
    spec.expires_at_unix_ms = 4102444800000ULL;
    spec.max_retries = 2;
    spec.acknowledgement_timeout_ms = 1000;
    return CollaborationLink::create(std::move(spec));
}

CollaborationEnvelope make_envelope(const CollaborationLink& link,
                                     std::uint64_t sequence = 1,
                                     std::string kind = "progress",
                                     std::string idempotency_key = "idem-1") {
    return CollaborationEnvelope::create(link,
                                          "run-a",
                                          "run-b",
                                          "task-1",
                                          "context-1",
                                          "message-" + std::to_string(sequence),
                                          "correlation-1",
                                          sequence,
                                          std::move(kind),
                                          std::move(idempotency_key),
                                          json{{"percent", sequence}},
                                          {CollaborationArtifactReference{"artifact-1",
                                                                          "artifact://one",
                                                                          "application/json",
                                                                          42}});
}

#ifdef NEOGRAPH_A2A_PROGRAM
std::string digest(char value) {
    return "sha256:" + std::string(64, value);
}

neograph::program::ProgramVersion make_program_version() {
    using namespace neograph::program;
    RegistrySnapshotBuilder registry_builder;
    registry_builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "a2a-reducer", "1.0.0", digest('1')},
                           EffectMode::Brokered, "attestation:a2a", {}, {}},
        [](const json&, const json& incoming) { return json(incoming); });
    auto registry = std::move(registry_builder).build();

    AdmissionProfileBuilder admission_builder;
    admission_builder.id("a2a-profile")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    auto admission = std::move(admission_builder).build();

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("a2a-policy")
        .semantic_version("1.0.0")
        .owner_scope("owner-b")
        .admission_profile(admission)
        .budget_ceiling(BudgetLimits{1000, 1000, 1000, 1, 1, 20, 1, 1, 1});
    auto policy = std::move(policy_builder).build();
    return ProgramVersion(ProgramVersionData{
        digest('2'), admission, policy, {}, "owner-b",
        CoreMaterializationReceipt{"a2a-tests", registry.fingerprint(),
                                   {CorePlanIdentity{"main", digest('3')}}, {}}});
}
/// Makes the adapter test node throw an exception carrying a fake secret.
std::atomic<bool> g_adapter_node_fails{false};
/// Makes the adapter test node pause its Program run for input.
std::atomic<bool> g_adapter_node_interrupts{false};

class AdapterCompletedNode final : public neograph::graph::GraphNode {
public:
    AdapterCompletedNode(std::string name, std::shared_ptr<std::atomic<unsigned>> starts)
        : name_(std::move(name)), starts_(std::move(starts)) {}

    asio::awaitable<neograph::graph::NodeOutput>
    run(neograph::graph::NodeInput) override {
        starts_->fetch_add(1, std::memory_order_relaxed);
        if (g_adapter_node_fails.load(std::memory_order_acquire)) {
            throw std::runtime_error("adapter node failed: db password=hunter2 at /srv/secret");
        }
        if (g_adapter_node_interrupts.load(std::memory_order_acquire)) {
            throw neograph::graph::NodeInterrupt("needs a reviewer");
        }
        neograph::graph::NodeOutput output;
        output.writes.push_back(neograph::graph::ChannelWrite{"value", "completed"});
        co_return output;
    }

    std::string get_name() const override { return name_; }

private:
    std::string                            name_;
    std::shared_ptr<std::atomic<unsigned>> starts_;
};

struct ProgramAdapterFixture {
    std::shared_ptr<std::atomic<unsigned>> starts;
    neograph::program::RegistrySnapshot registry;
    neograph::program::AdmissionProfile profile;
    neograph::program::PolicySnapshot policy;
    std::shared_ptr<neograph::program::InMemoryProgramStore> store;
    std::shared_ptr<neograph::program::EngineGenerationCache> engines;
    std::shared_ptr<neograph::program::ProgramCatalog> catalog;
    std::shared_ptr<neograph::graph::InMemoryCheckpointStore> checkpoints;
    std::shared_ptr<neograph::program::InMemoryProgramTransitionStore> transitions;
    std::shared_ptr<neograph::program::ProgramRuntime> runtime;
    std::optional<neograph::program::ProgramVersion> version;

    ProgramAdapterFixture()
        : starts(std::make_shared<std::atomic<unsigned>>(0)),
          registry(make_registry(starts)),
          profile(make_profile(registry)),
          policy(make_policy(profile)),
          store(std::make_shared<neograph::program::InMemoryProgramStore>()),
          engines(std::make_shared<neograph::program::EngineGenerationCache>()),
          catalog(std::make_shared<neograph::program::ProgramCatalog>(
              neograph::program::CatalogConfig{store, registry, engines,
                                                "a2a-adapter-test/v1"})),
          checkpoints(std::make_shared<neograph::graph::InMemoryCheckpointStore>()),
          transitions(std::make_shared<neograph::program::InMemoryProgramTransitionStore>()) {
        neograph::program::ProgramCompiler compiler(registry, {"a2a-adapter-test/v1"});
        const auto source = neograph::program::ProgramSource::from_cpp_builder(
            "test:a2a-adapter", 1, source_document());
        version.emplace(catalog->admit(
            compiler.compile(source),
            neograph::program::ProgramAdmission{"owner-b", profile, policy, {}}));
        restart_after_mailbox_publication();
    }
    const neograph::program::ProgramVersion& admitted_version() const { return *version; }

    void restart_after_mailbox_publication() {
        runtime.reset();
        engines = std::make_shared<neograph::program::EngineGenerationCache>();
        catalog = std::make_shared<neograph::program::ProgramCatalog>(
            neograph::program::CatalogConfig{store, registry, engines, "a2a-adapter-test/v1"});
        runtime = std::make_shared<neograph::program::ProgramRuntime>(
            neograph::program::RuntimeConfig{catalog, checkpoints, {}, transitions, 1});
    }

private:
    static neograph::program::RegistrySnapshot
    make_registry(const std::shared_ptr<std::atomic<unsigned>>& starts) {
        using namespace neograph::program;
        RegistrySnapshotBuilder builder;
        builder.add_node(
            ExecutableManifest{{ExecutableKind::Node, "a2a-adapter-node", "1.0.0", digest('4')},
                               EffectMode::Brokered, "attestation:a2a", {}, {}, {}},
            [starts](const std::string& name, const json&, const neograph::graph::NodeContext&) {
                return std::make_unique<AdapterCompletedNode>(name, starts);
            },
            json{{"type", "object"}}, json::object());
        builder.add_reducer(
            ExecutableManifest{{ExecutableKind::Reducer, "a2a-adapter-overwrite", "1.0.0", digest('5')},
                               EffectMode::Brokered, "attestation:a2a", {}, {}, {}},
            [](const json&, const json& incoming) { return json(incoming); });
        return std::move(builder).build();
    }

    static neograph::program::AdmissionProfile
    make_profile(const neograph::program::RegistrySnapshot& registry) {
        using namespace neograph::program;
        AdmissionProfileBuilder builder;
        builder.id("a2a-adapter-profile")
            .semantic_version("1.0.0")
            .registry(registry)
            .mode(AdmissionMode::MultiTenant)
            .max_program_schema_version(1)
            .allow_source_kind(SourceKind::CppBuilder)
            .allow_effect_mode(EffectMode::Brokered);
        for (const auto& identity : registry.identities()) builder.allow_executable(identity);
        return std::move(builder).build();
    }

    static neograph::program::PolicySnapshot
    make_policy(const neograph::program::AdmissionProfile& profile) {
        using namespace neograph::program;
        PolicySnapshotBuilder builder;
        builder.id("a2a-adapter-policy")
            .semantic_version("1.0.0")
            .owner_scope("owner-b")
            .admission_profile(profile)
            .budget_ceiling(BudgetLimits{1000, 1000, 1000, 1, 1, 20, 1, 1, 1});
        return std::move(builder).build();
    }

    static json source_document() {
        return json{
            {"program_schema_version", 1},
            {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
            {"root",
             json{{"op", "call_core"},
                  {"name", "main"},
                  {"definition",
                   json{{"schema_version", 1},
                        {"name", "main"},
                        {"channels",
                         json{{"value",
                               json{{"reducer", "a2a-adapter-overwrite"}, {"initial", ""}}}}},
                        {"nodes", json{{"work", json{{"type", "a2a-adapter-node"}}}}},
                        {"edges",
                         json::array({json{{"from", "__start__"}, {"to", "work"}},
                                      json{{"from", "work"}, {"to", "__end__"}}})},
                        {"conditional_edges", json::array()}}}}},
            {"declared_budget_requirements",
             json::array(
                 {json{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 1000}},
                  json{{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 1000}},
                  json{{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 1000}},
                  json{{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", 1}},
                  json{{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1}},
                  json{{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 20}},
                  json{{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
                  json{{"resource", "max_child_depth"}, {"minimum", 0}, {"maximum", 0}},
                  json{{"resource", "max_total_children"}, {"minimum", 0}, {"maximum", 0}}})}};
    }
};

CollaborationEnvelope make_program_envelope(
    const CollaborationLink& link, const neograph::program::ProgramVersion& version) {
    return CollaborationEnvelope::bind_program(
        CollaborationEnvelope::create(link, "run-a", "run-b", "run-b", "context-1",
                                      "message-1", "correlation-1", 1, "request",
                                      "idem-program-recovery", json{{"prompt", "persisted"}}),
        version);
}

neograph::program::RunInvocation
persisted_invocation(const CollaborationEnvelope& envelope,
                     const neograph::program::ProgramVersion& version) {
    neograph::program::RunInvocation invocation;
    invocation.owner_scope = envelope.receiver_owner_scope;
    invocation.agent_id = envelope.receiver_agent_id;
    invocation.program_version_id = version.id();
    invocation.run_id = envelope.receiver_program_run_id;
    invocation.budget = neograph::program::RunBudget{1000, 1000, 1000, 1, 1, 20, 0, 0, 0};
    invocation.input = envelope.payload;
    invocation.message_sequence = envelope.sequence;
    invocation.idempotency_key = envelope.idempotency_key;
    invocation.correlation_id = envelope.correlation_id;
    if (envelope.artifacts.size() == 1) {
        const auto& artifact = envelope.artifacts.front();
        invocation.artifact = neograph::program::InvocationArtifactReference{
            artifact.artifact_identity, artifact.uri, artifact.media_type, artifact.size_bytes};
    }
    return invocation;
}
#endif

TEST(A2ACollaboration, ConsentFreezesOwnerAndCapabilityBoundary) {
    const auto proposed = make_link();
    EXPECT_EQ(proposed.state(), CollaborationLinkState::Proposed);
    EXPECT_THROW(CollaborationEnvelope::create(proposed, "a", "b", "t", "c", "m", "x", 1,
                                               "progress", "i"), std::invalid_argument);

    const auto accepted = proposed.accept("executor-b", "consent-secret");
    EXPECT_EQ(accepted.state(), CollaborationLinkState::Accepted);
    EXPECT_TRUE(accepted.permits_capability("code-read"));
    EXPECT_TRUE(accepted.permits_effect("artifact-publish"));
    EXPECT_TRUE(accepted.permits_artifact("artifact-1"));
    EXPECT_FALSE(accepted.permits_capability("host-shell"));
    EXPECT_TRUE(accepted.permits_message_kind("progress"));
    EXPECT_FALSE(accepted.permits_message_kind("host-shell"));
    EXPECT_EQ(CollaborationLink::parse(accepted.serialize_canonical()).content_hash(),
              accepted.content_hash());
    EXPECT_THROW(proposed.accept("wrong-agent", "consent-secret"), std::invalid_argument);
    EXPECT_THROW(proposed.accept("executor-b", ""), std::invalid_argument);
}

TEST(A2ACollaboration, LinkFailsClosedOnUndeclaredMessageKinds) {
    const auto proposed = make_link();
    auto spec = proposed.spec();
    spec.message_kind_allowlist = {"progress"};
    const auto accepted = CollaborationLink::create(std::move(spec)).accept(
        "executor-b", "consent-secret");

    EXPECT_THROW(make_envelope(accepted, 1, "correction"), std::invalid_argument);

    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");
    auto forged = make_envelope(accepted);
    forged.kind = "correction";
    EXPECT_EQ(receiver.submit(std::move(forged)), CollaborationSubmitResult::Rejected);

    auto stored = json::parse(accepted.serialize_canonical());
    stored["spec"]["message_kind_allowlist"] = "not-an-array";
    EXPECT_THROW(CollaborationLink::parse(stored.dump()), std::invalid_argument);
}

TEST(A2ACollaboration, EnvelopeRoundTripsThroughA2AMessage) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_envelope(accepted);
    const auto decoded = collaboration_from_message(collaboration_to_message(envelope));
    EXPECT_EQ(decoded.serialize_canonical(), envelope.serialize_canonical());
    EXPECT_EQ(decoded.content_hash(), envelope.content_hash());

    auto unknown = make_envelope(accepted, 1, "vendor-terminal-unknown", "idem-unknown");
    EXPECT_FALSE(unknown.is_terminal());
    EXPECT_EQ(CollaborationEnvelope::parse(unknown.serialize_canonical()).kind,
              "vendor-terminal-unknown");
    EXPECT_THROW(CollaborationEnvelope::create(
                     accepted, "run-a", "run-b", "task-1", "context-1", "message-2", "correlation-1",
                     2, "progress", "idem-2", json{{"ok", true}},
                     {CollaborationArtifactReference{"unlisted", "artifact://x", "text/plain", 1}}),
                 std::invalid_argument);
}

TEST(A2ACollaboration, MailboxIsOwnerScopedAndIdempotent) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");
    const auto first = make_envelope(accepted);
    EXPECT_EQ(receiver.submit(first), CollaborationSubmitResult::Accepted);
    EXPECT_EQ(receiver.submit(first), CollaborationSubmitResult::Duplicate);

    auto conflict = first;
    conflict.kind = "correction";
    EXPECT_EQ(receiver.submit(conflict), CollaborationSubmitResult::Conflict);

    auto second = make_envelope(accepted, 2, "artifact", "idem-2");
    EXPECT_EQ(receiver.submit(second), CollaborationSubmitResult::Accepted);
    EXPECT_TRUE(receiver.acknowledge("idem-1"));
    ASSERT_TRUE(receiver.get("idem-1").has_value());
    EXPECT_EQ(receiver.get("idem-1")->state, CollaborationRecordState::Acknowledged);
    EXPECT_TRUE(receiver.cancel("link-1", "correlation-1", "coordinator-a"));
    EXPECT_EQ(receiver.get("idem-2")->state, CollaborationRecordState::Canceled);

    CollaborationMailbox wrong_owner("owner-a", "coordinator-a");
    EXPECT_EQ(wrong_owner.submit(first), CollaborationSubmitResult::Rejected);
    EXPECT_FALSE(wrong_owner.get("idem-1").has_value());
}

TEST(A2ACollaboration, MailboxJournalReopensWithoutLosingCorrelation) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");
    EXPECT_EQ(receiver.submit(make_envelope(accepted)), CollaborationSubmitResult::Accepted);
    EXPECT_EQ(receiver.submit(make_envelope(accepted, 2, "retry", "idem-2")),
              CollaborationSubmitResult::Accepted);
    auto reopened = CollaborationMailbox::parse(receiver.serialize_canonical());
    ASSERT_EQ(reopened.snapshot().size(), 2U);
    EXPECT_EQ(reopened.snapshot()[0].envelope.sequence, 1U);
    EXPECT_EQ(reopened.snapshot()[1].envelope.sequence, 2U);
    EXPECT_EQ(reopened.submit(make_envelope(accepted, 2, "retry", "idem-2")),
              CollaborationSubmitResult::Duplicate);
    EXPECT_EQ(reopened.submit(make_envelope(accepted, 3, "correction", "idem-3")),
              CollaborationSubmitResult::Accepted);
}

TEST(A2ACollaboration, MailboxJournalRejectsIdentityTamperingOnReopen) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");
    EXPECT_EQ(receiver.submit(make_envelope(accepted)), CollaborationSubmitResult::Accepted);
    EXPECT_EQ(receiver.submit(make_envelope(accepted, 2, "retry", "idem-2")),
              CollaborationSubmitResult::Accepted);

    const auto stored = json::parse(receiver.serialize_canonical());

    auto duplicate_link = stored;
    duplicate_link["links"].push_back(duplicate_link["links"][0]);
    EXPECT_THROW(CollaborationMailbox::parse(duplicate_link.dump()), std::invalid_argument);

    auto duplicate_record = stored;
    duplicate_record["records"].push_back(duplicate_record["records"][0]);
    EXPECT_THROW(CollaborationMailbox::parse(duplicate_record.dump()), std::invalid_argument);

    auto unknown_link = stored;
    unknown_link["records"][0]["envelope"]["link_id"] = "link-missing";
    EXPECT_THROW(CollaborationMailbox::parse(unknown_link.dump()), std::invalid_argument);

    auto foreign_sender = stored;
    foreign_sender["records"][0]["envelope"]["sender_owner_scope"] = "owner-forged";
    EXPECT_THROW(CollaborationMailbox::parse(foreign_sender.dump()), std::invalid_argument);

    auto duplicate_sequence = stored;
    auto duplicate = duplicate_sequence["records"][0];
    duplicate["envelope"]["idempotency_key"] = "idem-forged";
    duplicate["envelope"]["message_id"] = "message-forged";
    duplicate_sequence["records"].push_back(std::move(duplicate));
    EXPECT_THROW(CollaborationMailbox::parse(duplicate_sequence.dump()), std::invalid_argument);

    auto sequence_gap = stored;
    auto records = json::array();
    records.push_back(sequence_gap["records"][1]);
    sequence_gap["records"] = std::move(records);
    EXPECT_THROW(CollaborationMailbox::parse(sequence_gap.dump()), std::invalid_argument);
}

#ifdef NEOGRAPH_A2A_PROGRAM
TEST(A2ACollaboration, MailboxRetainsTypedProgramRequestAcrossReconnect) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    auto version = make_program_version();
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");

    auto envelope = CollaborationEnvelope::bind_program(make_envelope(accepted), version);
    const auto invocation = persisted_invocation(envelope, version);

    EXPECT_EQ(receiver.submit_program(envelope, version, invocation),
              CollaborationSubmitResult::Accepted);
    EXPECT_TRUE(receiver.permits_artifact("link-1", "artifact-1"));
    EXPECT_FALSE(receiver.permits_artifact("link-1", "unlisted"));
    const auto serialized = json::parse(receiver.serialize_canonical());
    EXPECT_EQ(serialized["storage_schema_version"], CollaborationMailbox::STORAGE_SCHEMA_VERSION);
    EXPECT_EQ(serialized["records"][0]["program_request"]["invocation"]["format"],
              "neograph-program-run-invocation");
    auto obsolete_mailbox = serialized;
    obsolete_mailbox["storage_schema_version"] = 1;
    EXPECT_THROW(CollaborationMailbox::parse(obsolete_mailbox.dump()), std::invalid_argument);
    auto reopened = CollaborationMailbox::parse(serialized.dump());
    const auto request = reopened.get_program_request("idem-1");
    ASSERT_TRUE(request.has_value());
    ASSERT_TRUE(request->version);
    ASSERT_TRUE(request->invocation);
    EXPECT_EQ(request->version->id(), version.id());
    EXPECT_EQ(request->invocation->run_id, "run-b");
    EXPECT_EQ(request->invocation->input, invocation.input);
    EXPECT_EQ(reopened.submit(envelope, version, invocation),
              CollaborationSubmitResult::Duplicate);
}

TEST(A2ACollaboration, MailboxRejectsRunInvocationDetachedFromEnvelope) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    auto version = make_program_version();
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");

    const auto envelope = CollaborationEnvelope::bind_program(make_envelope(accepted), version);
    auto correlation_mismatch = persisted_invocation(envelope, version);
    correlation_mismatch.correlation_id = "forged-correlation";
    EXPECT_EQ(receiver.submit_program(envelope, version, std::move(correlation_mismatch)),
              CollaborationSubmitResult::Rejected);

    auto input_mismatch = persisted_invocation(envelope, version);
    input_mismatch.input = json{{"percent", 99}};
    EXPECT_EQ(receiver.submit_program(envelope, version, std::move(input_mismatch)),
              CollaborationSubmitResult::Rejected);
}

TEST(A2ACollaboration, DuplicateMailboxRequestRecoversCrashBeforeRuntimeStart) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");
    ASSERT_EQ(mailbox->submit_program(
                  envelope, fixture.admitted_version(),
                  persisted_invocation(envelope, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);

    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(mailbox->serialize_canonical()));
    fixture.restart_after_mailbox_publication();
    ProgramAgentAdapter adapter(fixture.runtime, fixture.admitted_version(), "owner-b", reopened);

    const auto recovered = adapter.start(collaboration_to_message(envelope), "run-b", "context-1");
    EXPECT_EQ(recovered.run_id(), "run-b");
    EXPECT_EQ(recovered.snapshot().invocation().input,
              persisted_invocation(envelope, fixture.admitted_version()).input);
    EXPECT_EQ(recovered.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);

    const auto retry = adapter.start(collaboration_to_message(envelope), "run-b", "context-1");
    EXPECT_EQ(retry.run_id(), "run-b");
    EXPECT_EQ(retry.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
}

TEST(A2ACollaboration, DuplicateMailboxRequestReconnectsPublishedRunWithoutRedispatch) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");
    ProgramAgentAdapter original(fixture.runtime, fixture.admitted_version(), "owner-b", mailbox);

    const auto initial = original.start(collaboration_to_message(envelope), "run-b", "context-1");
    ASSERT_EQ(initial.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    ASSERT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);

    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(mailbox->serialize_canonical()));
    fixture.restart_after_mailbox_publication();
    ProgramAgentAdapter adapter(fixture.runtime, fixture.admitted_version(), "owner-b", reopened);

    const auto retry = adapter.start(collaboration_to_message(envelope), "run-b", "context-1");
    EXPECT_EQ(retry.run_id(), "run-b");
    EXPECT_EQ(retry.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
}

TEST(A2ACollaboration, RecoveredTypedMailboxRequestStartsExactlyOnce) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());

    CollaborationMailbox original("owner-b", "executor-b");
    original.accept_link(accepted, "consent-secret");
    ASSERT_EQ(original.submit_program(
                  envelope, fixture.admitted_version(),
                  persisted_invocation(envelope, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);

    const auto persisted_mailbox = original.serialize_canonical();
    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(persisted_mailbox));
    fixture.restart_after_mailbox_publication();

    ProgramAgentAdapter adapter(fixture.runtime, fixture.admitted_version(), "owner-b", reopened);
    const auto recovered = adapter.recover_pending();
    ASSERT_EQ(recovered.size(), 1U);
    EXPECT_EQ(recovered.front().run_id(), "run-b");
    EXPECT_EQ(recovered.front().program_version_id(), fixture.admitted_version().id());
    EXPECT_EQ(recovered.front().wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);

    const auto retry = adapter.start(collaboration_to_message(envelope), "run-b", "context-1");
    EXPECT_EQ(retry.run_id(), "run-b");
    EXPECT_EQ(retry.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
}

TEST(A2ACollaboration, RevokedLinkCannotRecoverAcceptedProgramRequest) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");
    ASSERT_EQ(mailbox->submit_program(
                  envelope, fixture.admitted_version(),
                  persisted_invocation(envelope, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);
    const auto pre_revoke = json::parse(mailbox->serialize_canonical());

    mailbox->revoke_link("link-1", "executor-b");
    const auto canceled = mailbox->get("idem-program-recovery");
    ASSERT_TRUE(canceled.has_value());
    EXPECT_EQ(canceled->state, CollaborationRecordState::Canceled);
    EXPECT_FALSE(mailbox->get_program_request("idem-program-recovery").has_value());
    EXPECT_EQ(mailbox->submit_program(
                  envelope, fixture.admitted_version(),
                  persisted_invocation(envelope, fixture.admitted_version())),
              CollaborationSubmitResult::Rejected);

    // An older journal may have persisted the accepted record before the
    // revoke became durable. Recovery must still consult the current revoked
    // link rather than trusting that stale record state.
    auto stale = json::parse(mailbox->serialize_canonical());
    stale["records"] = pre_revoke["records"];
    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(stale.dump()));
    ASSERT_EQ(reopened->snapshot().front().state, CollaborationRecordState::Accepted);
    EXPECT_FALSE(reopened->get_program_request("idem-program-recovery").has_value());
    fixture.restart_after_mailbox_publication();
    ProgramAgentAdapter adapter(fixture.runtime, fixture.admitted_version(), "owner-b", reopened);
    EXPECT_TRUE(adapter.recover_pending().empty());
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);
}

TEST(A2ACollaboration, RecoveryRejectsDuplicateRunBeforeAnyDispatch) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto first = make_program_envelope(accepted, fixture.admitted_version());
    const auto duplicate = CollaborationEnvelope::bind_program(
        CollaborationEnvelope::create(accepted, "run-a", "run-b", "run-b", "context-2",
                                      "message-2", "correlation-2", 1, "request",
                                      "idem-program-duplicate", json{{"prompt", "duplicate"}}),
        fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");
    ASSERT_EQ(mailbox->submit_program(
                  first, fixture.admitted_version(),
                  persisted_invocation(first, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);
    ASSERT_EQ(mailbox->submit_program(
                  duplicate, fixture.admitted_version(),
                  persisted_invocation(duplicate, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);

    ProgramAgentAdapter adapter(fixture.runtime, fixture.admitted_version(), "owner-b", mailbox);
    EXPECT_THROW(adapter.recover_pending(), ProgramA2ARequestError);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);
}

TEST(A2ACollaboration, RecoveredMailboxReconnectsPublishedRunWithoutRedispatch) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");

    ProgramAgentAdapter original(fixture.runtime, fixture.admitted_version(), "owner-b", mailbox);
    const auto first = original.start(collaboration_to_message(envelope), "run-b", "context-1");
    ASSERT_EQ(first.wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    ASSERT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);

    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(mailbox->serialize_canonical()));
    fixture.restart_after_mailbox_publication();
    ProgramAgentAdapter recovered_adapter(
        fixture.runtime, fixture.admitted_version(), "owner-b", reopened);
    const auto recovered = recovered_adapter.recover_pending();

    ASSERT_EQ(recovered.size(), 1U);
    EXPECT_EQ(recovered.front().run_id(), "run-b");
    EXPECT_EQ(recovered.front().wait().status(), neograph::program::ProgramTerminalStatus::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
}

TEST(A2ACollaboration, ServerRestoresMailboxRequestBeforeAcceptingTasks) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());

    CollaborationMailbox original("owner-b", "executor-b");
    original.accept_link(accepted, "consent-secret");
    ASSERT_EQ(original.submit_program(
                  envelope, fixture.admitted_version(),
                  persisted_invocation(envelope, fixture.admitted_version())),
              CollaborationSubmitResult::Accepted);
    auto reopened = std::make_shared<CollaborationMailbox>(
        CollaborationMailbox::parse(original.serialize_canonical()));
    fixture.restart_after_mailbox_publication();

    AgentCard card;
    card.name = "recovery-test";
    card.description = "Program mailbox recovery test";
    card.url = "http://127.0.0.1:0/";
    card.version = "1.0.0";
    card.protocol_version = "0.3.0";
    card.preferred_transport = "JSONRPC";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(
        fixture.runtime, fixture.admitted_version(), "owner-b", card, reopened,
        [](std::string_view authorization) -> std::optional<CollaborationPeerIdentity> {
            if (authorization == "Bearer coordinator-a") {
                return CollaborationPeerIdentity{"owner-a", "coordinator-a"};
            }
            return std::nullopt;
        });
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));

    A2AClient client("http://127.0.0.1:" + std::to_string(server.port()));
    client.set_authorization_header("Bearer coordinator-a");
    Task task;
    for (int attempt = 0; attempt < 100; ++attempt) {
        task = client.get_task("run-b");
        if (task.status.state == TaskState::Completed) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    server.stop();

    EXPECT_EQ(task.status.state, TaskState::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
    const auto record = reopened->get("idem-program-recovery");
    ASSERT_TRUE(record.has_value());
    EXPECT_EQ(record->state, CollaborationRecordState::Acknowledged);
}

TEST(A2ACollaboration, MailboxJournalRejectsLostTypedProgramRequestOnReopen) {
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    auto version = make_program_version();
    CollaborationMailbox receiver("owner-b", "executor-b");
    receiver.accept_link(accepted, "consent-secret");

    auto envelope = CollaborationEnvelope::bind_program(make_envelope(accepted), version);
    const auto invocation = persisted_invocation(envelope, version);
    EXPECT_EQ(receiver.submit_program(envelope, version, invocation),
              CollaborationSubmitResult::Accepted);

    auto stored = json::parse(receiver.serialize_canonical());
    stored["records"][0]["program_request"] = nullptr;
    EXPECT_THROW(CollaborationMailbox::parse(stored.dump()), std::invalid_argument);
}
TEST(A2ACollaboration, AuthenticatedPeerGatesProgramRequestAndTaskAccess) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    const auto envelope = make_program_envelope(accepted, fixture.admitted_version());
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");

    auto adapter = std::make_shared<ProgramAgentAdapter>(
        fixture.runtime, fixture.admitted_version(), "owner-b", mailbox);
    AgentCard card;
    card.name = "authenticated-collaboration";
    card.description = "Authenticated Program collaboration test";
    card.url = "http://127.0.0.1:0/";
    card.version = "1.0.0";
    card.protocol_version = "0.3.0";
    card.preferred_transport = "JSONRPC";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(
        adapter, card, [](std::string_view authorization)
                           -> std::optional<CollaborationPeerIdentity> {
            if (authorization == "Bearer coordinator-a") {
                return CollaborationPeerIdentity{"owner-a", "coordinator-a"};
            }
            if (authorization == "Bearer executor-b") {
                return CollaborationPeerIdentity{"owner-b", "executor-b"};
            }
            return std::nullopt;
        });
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));

    A2AClient client("http://127.0.0.1:" + std::to_string(server.port()));
    MessageSendParams request;
    request.message = collaboration_to_message(envelope);

    // The card declares the scheme the authenticator accepts (A2A-12).
    const auto card_json = client.fetch_agent_card().raw;
    EXPECT_EQ(card_json["securitySchemes"]["bearer"]["type"], "http");
    // The collaboration envelope is a declared extension (A2A-26).
    const auto extensions = card_json["capabilities"]["extensions"];
    ASSERT_TRUE(extensions.is_array()) << card_json.dump();
    ASSERT_EQ(extensions.size(), 1u) << card_json.dump();
    EXPECT_EQ(extensions[0]["uri"], std::string(COLLABORATION_EXTENSION_URI));
    EXPECT_EQ(extensions[0]["required"], false);

    // Spec 7.4: missing credentials are the binding's auth error (HTTP 401
    // with a challenge), not an AUTH_REQUIRED task.
    EXPECT_THROW({
        try {
            (void)client.send_message_sync(request);
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("HTTP 401"), std::string::npos) << e.what();
            throw;
        }
    }, std::runtime_error);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);

    client.set_authorization_header("Bearer executor-b");

    // An authenticated peer that may not use the link is forbidden.
    EXPECT_THROW({
        try {
            (void)client.send_message_sync(request);
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("HTTP 403"), std::string::npos) << e.what();
            throw;
        }
    }, std::runtime_error);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);

    client.set_authorization_header("Bearer coordinator-a");
    const auto completed = client.send_message_sync(request);
    EXPECT_EQ(completed.status.state, TaskState::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
    const auto streamed = client.send_message_stream(
        request, [](const StreamEvent&) { return true; });
    EXPECT_EQ(streamed.status.state, TaskState::Completed);

    client.set_authorization_header({});
    EXPECT_THROW(client.get_task("run-b"), std::runtime_error);
    EXPECT_THROW(client.cancel_task("run-b"), std::runtime_error);

    client.set_authorization_header("Bearer executor-b");
    EXPECT_EQ(client.get_task("run-b").status.state, TaskState::Completed);
    client.set_authorization_header("Bearer coordinator-a");
    // Spec 3.1.5: a completed task is not cancelable; its state stays.
    try {
        (void)client.cancel_task("run-b");
        ADD_FAILURE() << "a completed task was canceled";
    } catch (const A2ARpcError& e) {
        EXPECT_EQ(e.code(), -32002);
    }
    EXPECT_EQ(client.get_task("run-b").status.state, TaskState::Completed);
    server.stop();
}

TEST(A2ACollaboration, FailedProgramRunNeverSendsExceptionText) {
    // A Program failure message can carry a Core node's what(); an A2A peer
    // gets the stable code and a generic text (A2A-15).
    ProgramAdapterFixture fixture;
    auto adapter = std::make_shared<ProgramAgentAdapter>(
        fixture.runtime, fixture.admitted_version(), "owner-b");
    AgentCard card;
    card.name = "failing-program";
    card.description = "Program failure projection test";
    card.version = "1.0.0";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(adapter, card);
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));
    g_adapter_node_fails.store(true, std::memory_order_release);
    httplib::Client peer("127.0.0.1", server.port());
    const json request = {{"jsonrpc", "2.0"}, {"id", 1}, {"method", "SendMessage"},
        {"params", {{"message", {{"messageId", "m-fail"}, {"role", "ROLE_USER"},
                                 {"parts", json::array({json{{"text", "fail"}}})}}}}}};
    auto response = peer.Post("/", httplib::Headers{{"A2A-Version", "1.0"}},
                              request.dump(), "application/json");
    g_adapter_node_fails.store(false, std::memory_order_release);
    server.stop();
    ASSERT_TRUE(response);
    EXPECT_EQ(response->body.find("hunter2"), std::string::npos) << response->body;
    EXPECT_EQ(response->body.find("/srv/secret"), std::string::npos) << response->body;
    const auto task = json::parse(response->body)["result"]["task"];
    EXPECT_EQ(task["status"]["state"], "TASK_STATE_FAILED") << response->body;
    EXPECT_TRUE(task["metadata"]["neograph/failure"]["code"].is_string()) << response->body;
}

TEST(A2ACollaboration, AProgramInputRequestIsNotAnsweredByAnA2AMessageYet) {
    // A Program run that pauses for input is INPUT_REQUIRED. Answering it over
    // A2A is D3 phase 2; until then a follow-up is UnsupportedOperation and
    // the task keeps waiting (it used to read as a busy task).
    ProgramAdapterFixture fixture;
    auto adapter = std::make_shared<ProgramAgentAdapter>(
        fixture.runtime, fixture.admitted_version(), "owner-b");
    AgentCard card;
    card.name = "waiting-program";
    card.description = "Program input request test";
    card.version = "1.0.0";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(adapter, card);
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));
    httplib::Client peer("127.0.0.1", server.port());
    const auto call = [&](const json& request) {
        auto response = peer.Post("/", httplib::Headers{{"A2A-Version", "1.0"}},
                                  request.dump(), "application/json");
        EXPECT_TRUE(response);
        return response ? json::parse(response->body) : json::object();
    };
    g_adapter_node_interrupts.store(true, std::memory_order_release);
    const auto first = call({{"jsonrpc", "2.0"}, {"id", 1}, {"method", "SendMessage"},
        {"params", {{"message", {{"messageId", "m-wait"}, {"role", "ROLE_USER"},
                                 {"parts", json::array({json{{"text", "start"}}})}}}}}});
    g_adapter_node_interrupts.store(false, std::memory_order_release);
    const auto task = first["result"]["task"];
    ASSERT_EQ(task["status"]["state"], "TASK_STATE_INPUT_REQUIRED") << first.dump();
    const auto task_id = task["id"].get<std::string>();

    const auto answer = call({{"jsonrpc", "2.0"}, {"id", 2}, {"method", "SendMessage"},
        {"params", {{"message", {{"messageId", "m-answer"}, {"role", "ROLE_USER"},
                                 {"taskId", task_id},
                                 {"parts", json::array({json{{"text", "approved"}}})}}}}}});
    ASSERT_TRUE(answer.contains("error")) << answer.dump();
    EXPECT_EQ(answer["error"]["code"], -32004) << answer.dump();

    const auto fetched = call({{"jsonrpc", "2.0"}, {"id", 3}, {"method", "GetTask"},
                               {"params", {{"id", task_id}}}});
    EXPECT_EQ(fetched["result"]["status"]["state"], "TASK_STATE_INPUT_REQUIRED") << fetched.dump();
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
    server.stop();
}

TEST(A2ACollaboration, StrictAuthenticationAlsoGatesOrdinaryProgramTasks) {
    ProgramAdapterFixture fixture;
    auto host_calls = std::make_shared<std::atomic<std::uint32_t>>(0);
    auto adapter = std::make_shared<ProgramAgentAdapter>(
        fixture.runtime, fixture.admitted_version(), "owner-b", nullptr,
        ProgramAgentAdapter::InvocationBuilder{}, ProgramAgentAdapter::ArtifactBuilder{},
        [host_calls](const Message& inbound, std::string_view task_id,
                     std::string_view context_id,
                     const std::optional<CollaborationPeerIdentity>& peer)
            -> std::optional<Task> {
            if (inbound.parts.size() != 1 || inbound.parts.front().kind != "text" ||
                inbound.parts.front().text != "host-control") {
                return std::nullopt;
            }
            if (!peer || peer->agent_id != "supervisor") {
                throw std::invalid_argument("host handler lost authenticated peer");
            }
            ++(*host_calls);
            Task task;
            task.id = std::string(task_id);
            task.context_id = std::string(context_id);
            task.status.state = TaskState::Completed;
            task.metadata = {{"host_handled", true}};
            return task;
        });
    AgentCard card;
    card.name = "strict-authentication";
    card.description = "Strict authenticated Program task test";
    card.url = "http://127.0.0.1:0/";
    card.version = "1.0.0";
    card.protocol_version = "0.3.0";
    card.preferred_transport = "JSONRPC";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(
        adapter, card,
        [](std::string_view authorization)
            -> std::optional<CollaborationPeerIdentity> {
            if (authorization == "Bearer supervisor") {
                return CollaborationPeerIdentity{"owner-b", "supervisor"};
            }
            return std::nullopt;
        },
        true);
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));
    A2AClient client("http://127.0.0.1:" + std::to_string(server.port()));

    // Strict authentication is a global security requirement in the card.
    const auto card_json = client.fetch_agent_card().raw;
    EXPECT_EQ(card_json["security"][0]["bearer"], json::array());
    // No mailbox, no collaboration envelopes: no extension is claimed.
    EXPECT_FALSE(card_json["capabilities"].contains("extensions")) << card_json.dump();

    auto expect_unauthenticated = [&](const std::function<void()>& call) {
        try {
            call();
            ADD_FAILURE() << "an unauthenticated request was served";
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("HTTP 401"), std::string::npos) << e.what();
        }
    };
    expect_unauthenticated([&] { (void)client.send_message_sync("ordinary"); });
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);
    client.set_authorization_header("Bearer wrong");
    expect_unauthenticated([&] { (void)client.send_message_sync("ordinary"); });
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);

    client.set_authorization_header("Bearer supervisor");
    const auto host_handled = client.send_message_sync("host-control");
    EXPECT_EQ(host_handled.status.state, TaskState::Completed);
    EXPECT_EQ(host_handled.metadata.at("host_handled"), true);
    EXPECT_EQ(host_calls->load(), 1U);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 0U);
    const auto completed = client.send_message_sync("ordinary");
    EXPECT_EQ(completed.status.state, TaskState::Completed);
    EXPECT_EQ(fixture.starts->load(std::memory_order_relaxed), 1U);
    client.set_authorization_header({});
    EXPECT_THROW(client.get_task(completed.id), std::runtime_error);
    EXPECT_THROW(client.cancel_task(completed.id), std::runtime_error);
    client.set_authorization_header("Bearer supervisor");
    EXPECT_EQ(client.get_task(completed.id).status.state, TaskState::Completed);
    server.stop();
}

TEST(A2ACollaboration, ListTasksProgramAdapterSnapshotsUnderConcurrentUpdates) {
    ProgramAdapterFixture fixture;
    const auto accepted = make_link().accept("executor-b", "consent-secret");
    auto mailbox = std::make_shared<CollaborationMailbox>("owner-b", "executor-b");
    mailbox->accept_link(accepted, "consent-secret");

    auto adapter = std::make_shared<ProgramAgentAdapter>(
        fixture.runtime, fixture.admitted_version(), "owner-b", mailbox);
    AgentCard card;
    card.name = "concurrent-list-tasks";
    card.description = "Concurrent Program ListTasks snapshot consistency test";
    card.url = "http://127.0.0.1:0/";
    card.version = "1.0.0";
    card.protocol_version = "1.0.0";
    card.preferred_transport = "JSONRPC";
    card.default_input_modes = {"text/plain"};
    card.default_output_modes = {"text/plain"};
    A2AServer server(
        adapter, card,
        [](std::string_view authorization) -> std::optional<CollaborationPeerIdentity> {
            if (authorization == "Bearer coordinator-a") {
                return CollaborationPeerIdentity{"owner-a", "coordinator-a"};
            }
            if (authorization == "Bearer outsider-c") {
                return CollaborationPeerIdentity{"owner-c", "outsider-c"};
            }
            return std::nullopt;
        },
        true);
    ASSERT_TRUE(server.start_async("127.0.0.1", 0));

    const int port = server.port();
    const auto call_rpc = [port](const std::string& token, const std::string& method,
                                 const json& params, int id) -> json {
        httplib::Client peer("127.0.0.1", port);
        httplib::Headers headers{{"A2A-Version", "1.0"}, {"Authorization", "Bearer " + token}};
        const json req{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
        auto res = peer.Post("/", headers, req.dump(), "application/json");
        EXPECT_TRUE(res);
        return res ? json::parse(res->body) : json::object();
    };

    // Seed one collaboration-scoped task (hidden from outsider-c, visible to coordinator-a).
    const auto collab_env = CollaborationEnvelope::bind_program(
        CollaborationEnvelope::create(accepted, "run-a", "collab-task-1", "collab-task-1",
                                      "ctx-collab", "msg-c1", "corr-c1", 1, "request",
                                      "idem-list-collab-1", json{{"prompt", "collab"}}),
        fixture.admitted_version());
    A2AClient collab_client("http://127.0.0.1:" + std::to_string(port));
    collab_client.set_authorization_header("Bearer coordinator-a");
    MessageSendParams collab_req;
    collab_req.message = collaboration_to_message(collab_env);
    ASSERT_EQ(collab_client.send_message_sync(collab_req).status.state, TaskState::Completed);

    constexpr int kTaskCount = 24;
    std::atomic<bool> writers_done{false};
    std::atomic<int>  rpc_id{100};

    std::thread writer([&] {
        struct DoneGuard {
            std::atomic<bool>& flag;
            ~DoneGuard() { flag.store(true, std::memory_order_release); }
        } done_guard{writers_done};
        for (int i = 0; i < kTaskCount; ++i) {
            const json sent = call_rpc(
                "coordinator-a", "SendMessage",
                {{"message", {{"messageId", "m-conc-" + std::to_string(i)},
                              {"contextId", (i % 2 == 0) ? "ctx-even" : "ctx-odd"},
                              {"role", "ROLE_USER"},
                              {"parts", json::array({json{{"text", "run"}}})}}},
                 {"configuration", {{"returnImmediately", true}}}},
                rpc_id.fetch_add(1, std::memory_order_relaxed));
            ASSERT_TRUE(sent.contains("result")) << sent.dump();
        }
    });

    auto key_of = [](const json& t) {
        return std::make_pair(t["status"].value("timestamp", std::string{}),
                              t["id"].get<std::string>());
    };

    std::thread reader([&] {
        int iter = 0;
        while (!writers_done.load(std::memory_order_acquire) || iter < 12) {
            ++iter;
            for (const char* state : {"TASK_STATE_WORKING", "TASK_STATE_COMPLETED"}) {
                std::string page_token;
                for (int page_idx = 0; page_idx < 4; ++page_idx) {
                    json params{{"status", state}, {"pageSize", 1}};
                    if (!page_token.empty()) params["pageToken"] = page_token;
                    const json resp = call_rpc("coordinator-a", "ListTasks", params,
                                               rpc_id.fetch_add(1, std::memory_order_relaxed));
                    ASSERT_TRUE(resp.contains("result")) << resp.dump();
                    const auto& res = resp["result"];
                    const auto& tasks = res["tasks"];
                    const auto total_size = res["totalSize"].get<std::size_t>();
                    const std::string next_tok = res["nextPageToken"].get<std::string>();
                    EXPECT_GE(total_size, tasks.size()) << res.dump();
                    EXPECT_LE(tasks.size(), 1u) << res.dump();
                    if (page_token.empty()) {
                        EXPECT_EQ(total_size > 1u, !next_tok.empty()) << res.dump();
                        EXPECT_EQ(total_size == 0u, tasks.empty()) << res.dump();
                    }
                    if (!next_tok.empty()) {
                        EXPECT_EQ(tasks.size(), 1u) << res.dump();
                        EXPECT_GT(total_size, tasks.size()) << res.dump();
                    }
                    for (const auto& t : tasks) {
                        EXPECT_EQ(t["status"]["state"], state) << res.dump();
                    }
                    if (next_tok.empty()) break;
                    page_token = next_tok;
                }
            }
            const json outsider = call_rpc("outsider-c", "ListTasks", {{"pageSize", 50}},
                                           rpc_id.fetch_add(1, std::memory_order_relaxed));
            ASSERT_TRUE(outsider.contains("result")) << outsider.dump();
            const auto& outsider_res = outsider["result"];
            EXPECT_GE(outsider_res["totalSize"].get<std::size_t>(), outsider_res["tasks"].size())
                << outsider.dump();
            for (const auto& t : outsider_res["tasks"]) {
                EXPECT_NE(t["id"], "collab-task-1") << outsider.dump();
            }
        }
    });

    writer.join();
    reader.join();

    // Wait for all submitted tasks to reach terminal completion and verify full paged traversal.
    for (int attempt = 0; attempt < 6000; ++attempt) {
        const json done_check = call_rpc("coordinator-a", "ListTasks",
                                         {{"status", "TASK_STATE_COMPLETED"}, {"pageSize", 50}}, 1);
        ASSERT_TRUE(done_check.contains("result")) << done_check.dump();
        if (done_check["result"]["totalSize"].get<int>() == kTaskCount + 1) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }

    const json full = call_rpc("coordinator-a", "ListTasks",
                               {{"status", "TASK_STATE_COMPLETED"}, {"pageSize", 50}}, 2);
    ASSERT_EQ(full["result"]["totalSize"], kTaskCount + 1) << full.dump();
    ASSERT_EQ(full["result"]["tasks"].size(), static_cast<std::size_t>(kTaskCount + 1));

    const json outsider_full = call_rpc(
        "outsider-c", "ListTasks", {{"status", "TASK_STATE_COMPLETED"}, {"pageSize", 50}}, 3);
    ASSERT_TRUE(outsider_full.contains("result")) << outsider_full.dump();
    EXPECT_EQ(outsider_full["result"]["totalSize"], kTaskCount) << outsider_full.dump();
    EXPECT_EQ(outsider_full["result"]["tasks"].size(), static_cast<std::size_t>(kTaskCount))
        << outsider_full.dump();
    for (const auto& t : outsider_full["result"]["tasks"]) {
        EXPECT_NE(t["id"], "collab-task-1") << outsider_full.dump();
    }

    std::vector<std::string> expected_ids;
    for (std::size_t i = 0; i < full["result"]["tasks"].size(); ++i) {
        expected_ids.push_back(full["result"]["tasks"][i]["id"].get<std::string>());
        if (i > 0) {
            EXPECT_GT(key_of(full["result"]["tasks"][i - 1]),
                      key_of(full["result"]["tasks"][i]));
        }
    }

    std::vector<std::string> paged_ids;
    std::string token;
    for (int p = 0; p < kTaskCount + 2; ++p) {
        json params{{"status", "TASK_STATE_COMPLETED"}, {"pageSize", 3}};
        if (!token.empty()) params["pageToken"] = token;
        const json page = call_rpc("coordinator-a", "ListTasks", params, 10 + p);
        ASSERT_TRUE(page.contains("result")) << page.dump();
        for (const auto& t : page["result"]["tasks"]) {
            paged_ids.push_back(t["id"].get<std::string>());
        }
        token = page["result"]["nextPageToken"].get<std::string>();
        if (token.empty()) break;
    }
    EXPECT_TRUE(token.empty());
    EXPECT_EQ(paged_ids, expected_ids);

    server.stop();
}

#endif

}  // namespace

#include <neograph/program/program.h>

#include "canonical_json.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "fixtures/store_handle.h"

using neograph::program::test_support::ModuleStoreHandle;

namespace {

using neograph::json;
using namespace neograph::program;

std::string digest(char value) { return "sha256:" + std::string(64, value); }

RegistrySnapshot make_registry() {
    RegistrySnapshotBuilder builder;
    builder.add_reducer(
        ExecutableManifest{{ExecutableKind::Reducer, "module-reducer", "1.0.0", digest('1')},
                           EffectMode::Brokered,
                           "attestation:module",
                           {},
                           {}},
        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

AdmissionProfile make_admission(const RegistrySnapshot& registry,
                                ExecutionGuarantee      minimum_guarantee =
                                    ExecutionGuarantee::Strict) {
    AdmissionProfileBuilder builder;
    builder.id("module-admission")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .minimum_execution_guarantee(minimum_guarantee)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    return std::move(builder).build();
}

PolicySnapshot make_policy(const AdmissionProfile& admission, std::string owner,
                           ExecutionGuarantee minimum_guarantee =
                               ExecutionGuarantee::Strict) {
    PolicySnapshotBuilder builder;
    builder.id("module-policy")
        .semantic_version("1.0.0")
        .owner_scope(std::move(owner))
        .admission_profile(admission)
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1})
        .minimum_execution_guarantee(minimum_guarantee);
    return std::move(builder).build();
}
ProgramBundle make_bundle(std::string    module_root,
                          std::string    registry_fingerprint,
                          ContractRecord input,
                          ContractRecord output,
                          std::string    child_binding = "child",
                          std::uint64_t  parallel_map_items = 0,
                          std::uint64_t  declared_total_children = 2,
                          std::uint32_t  parallel_map_in_flight = 1,
                          std::uint32_t  declared_max_concurrency = 1,
                          std::uint64_t  declared_resource_max = 10,
                          std::uint32_t  declared_dynamic_compiles = 1,
                          ExecutionGuarantee guarantee = ExecutionGuarantee::Strict,
                          std::optional<BudgetLimits> declared_budget = std::nullopt) {
    const json definition = json{
        {"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
        {"nodes", json{{"main", json{{"type", "module-node"}}}}}};
    ProgramBundleData data;
    data.source_kind                   = SourceKind::CppBuilder;
    data.source_hash                   = digest('2');
    data.canonical_program_hash        = digest('3');
    data.compiler_build_id             = "compiler:module";
    data.program_schema_version        = 1;
    data.registry_snapshot_fingerprint = std::move(registry_fingerprint);
    data.module_dependency_merkle_root = std::move(module_root);
    data.input_contract                = std::move(input);
    data.output_contract               = std::move(output);
    if (parallel_map_items == 0) {
        data.orchestration_plan = OrchestrationPlanRecord{
            1,
            json{{"root", "root"},
                 {"operations",
                  json::array({json{{"id", "root"},
                                    {"op", "await"},
                                    {"source_pointer", "/root"},
                                    {"body", "spawn"}},
                               json{{"id", "spawn"},
                                    {"op", "spawn"},
                                    {"source_pointer", "/root/body"},
                                    {"child_binding", std::move(child_binding)}}})}}};
    } else {
        auto items = json::array();
        for (std::uint64_t index = 0; index < parallel_map_items; ++index)
            items.push_back(index);
        data.orchestration_plan = OrchestrationPlanRecord{
            1,
            json{{"root", "root"},
                 {"operations",
                  json::array({json{{"id", "root"},
                                    {"op", "parallel_map"},
                                    {"source_pointer", "/root"},
                                    {"item_source", json{{"literal", std::move(items)}}},
                                    {"child_binding", std::move(child_binding)},
                                    {"max_items", parallel_map_items},
                                    {"max_in_flight", parallel_map_in_flight},
                                    {"input_binding",
                                     json{{"from", json{{"field", "/item"}}},
                                          {"to", json{{"field", "/item"}}}}},
                                    {"output_binding",
                                     json{{"from", json{{"field", "/result"}}}}},
                                    {"max_output_bytes", std::uint64_t{1}},
                                    {"failure_policy", "fail_fast"}}})}}};
    }
    data.sealed_core_definitions       = {
        SealedCoreDefinition{"main", sealed_core_definition_hash(definition), definition}};
    data.core_plan_identities = {CorePlanIdentity{"main", digest('c')}};
    data.executable_registry_identities = {
        ExecutableIdentity{ExecutableKind::Node, "module-node", "1.0.0", digest('5')}};
    data.capability_effect_closure = CapabilityEffectClosure{{"read"}, {"tool"}};
    data.execution_guarantee = guarantee;
    const auto budget = declared_budget.value_or(
        BudgetLimits{declared_resource_max, declared_resource_max, declared_resource_max,
                     declared_max_concurrency, declared_resource_max, declared_resource_max,
                     declared_dynamic_compiles, 1, declared_total_children});
    data.declared_budget_requirements = {
        BudgetRequirement{"wall_time_ms", 1, budget.wall_time_ms},
        BudgetRequirement{"model_tokens", 1, budget.model_tokens},
        BudgetRequirement{"monetary_microunits", 1, budget.monetary_microunits},
        BudgetRequirement{"max_concurrency", 1, budget.max_concurrency},
        BudgetRequirement{"max_program_operations", 1, budget.max_program_operations},
        BudgetRequirement{"max_core_steps", 1, budget.max_core_steps},
        BudgetRequirement{"max_dynamic_compiles", 1, budget.max_dynamic_compiles},
        BudgetRequirement{"max_child_depth", 1, budget.max_child_depth},
        BudgetRequirement{"max_total_children", 1, budget.max_total_children},
    };
    return ProgramBundle(std::move(data));
}

ProgramBundle make_composition_bundle(std::string         registry_fingerprint,
                                      ContractRecord      input,
                                      ContractRecord      output,
                                      const BudgetLimits& allocation) {
    const json definition = json{{"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                                 {"nodes", json{{"main", json{{"type", "module-node"}}}}}};
    ProgramBundleData data;
    data.source_kind                   = SourceKind::CppBuilder;
    data.source_hash                   = digest('8');
    data.canonical_program_hash        = digest('9');
    data.compiler_build_id             = "compiler:module-overflow";
    data.program_schema_version        = PROGRAM_SCHEMA_VERSION_V2;
    data.registry_snapshot_fingerprint = std::move(registry_fingerprint);
    data.module_dependency_merkle_root = ModuleResolution{}.dependency_merkle_root();
    data.input_contract                = std::move(input);
    data.output_contract               = std::move(output);
    data.orchestration_plan = OrchestrationPlanRecord{
        1,
        json{{"root", "root"},
             {"operations",
              json::array({
                  json{{"id", "root"},
                       {"op", "sequence"},
                       {"source_pointer", "/root"},
                       {"children", json::array({"spawn-a", "spawn-b"})}},
                  json{{"id", "spawn-a"},
                       {"op", "spawn"},
                       {"source_pointer", "/root/children/0"},
                       {"child_binding", "child-a"}},
                  json{{"id", "spawn-b"},
                       {"op", "spawn"},
                       {"source_pointer", "/root/children/1"},
                       {"child_binding", "child-b"}},
              })}}};
    data.sealed_core_definitions = {
        SealedCoreDefinition{"main", sealed_core_definition_hash(definition), definition}};
    data.core_plan_identities           = {CorePlanIdentity{"main", digest('c')}};
    data.executable_registry_identities = {
        ExecutableIdentity{ExecutableKind::Node, "module-node", "1.0.0", digest('5')}};
    data.capability_effect_closure    = CapabilityEffectClosure{{"read"}, {"tool"}};
    data.execution_guarantee          = ExecutionGuarantee::Strict;
    data.declared_budget_requirements = {
        BudgetRequirement{"wall_time_ms", 1, allocation.wall_time_ms},
        BudgetRequirement{"model_tokens", 1, allocation.model_tokens},
        BudgetRequirement{"monetary_microunits", 1, allocation.monetary_microunits},
        BudgetRequirement{"max_concurrency", 1, allocation.max_concurrency},
        BudgetRequirement{"max_program_operations", 1, allocation.max_program_operations},
        BudgetRequirement{"max_core_steps", 1, allocation.max_core_steps},
        BudgetRequirement{"max_dynamic_compiles", 1, allocation.max_dynamic_compiles},
        BudgetRequirement{"max_child_depth", 1, allocation.max_child_depth},
        BudgetRequirement{"max_total_children", 1, allocation.max_total_children},
    };
    return ProgramBundle(std::move(data));
}

struct LinkFixture {
    ProgramModule    parent;
    ModuleResolution resolution;
    ProgramBundle    bundle;
    ProgramBundle    child_bundle;
    ProgramVersion   version;
};

LinkFixture make_fixture(std::string child_owner = "tenant:module",
                         std::string child_binding = "child",
                         std::uint64_t parallel_map_items = 0,
                         std::uint32_t parallel_map_in_flight = 1,
                         std::uint64_t declared_total_children = 2,
                         std::uint32_t declared_max_concurrency = 1,
                         std::uint64_t declared_resource_max = 10,
                         std::uint64_t declared_dynamic_compiles = 1,
                         ExecutionGuarantee child_guarantee = ExecutionGuarantee::Strict,
                         ExecutionGuarantee accepted_guarantee = ExecutionGuarantee::Strict) {
    const auto module_root = ModuleResolution{}.dependency_merkle_root();
    const ContractRecord contract{1, json{{"type", "object"}}};
    const auto registry  = make_registry();
    auto bundle = make_bundle(module_root, registry.fingerprint(), contract, contract,
                              std::move(child_binding), parallel_map_items,
                              declared_total_children, parallel_map_in_flight,
                              declared_max_concurrency, declared_resource_max,
                              declared_dynamic_compiles, child_guarantee);
    auto child_bundle = make_bundle(module_root, registry.fingerprint(), contract, contract,
                                    "child", 0, 1, 1, 1, 10, 1, child_guarantee);
    const auto admission = make_admission(registry, child_guarantee);
    const auto policy    = make_policy(admission, child_owner, child_guarantee);
    ProgramVersion version(
        ProgramVersionData{child_bundle.id(),
                           admission,
                           policy,
                           {},
                           child_owner,
                           CoreMaterializationReceipt{"compiler:module", registry.fingerprint(),
                                                      {CorePlanIdentity{"main", digest('c')}}},
                           child_guarantee});

    ProgramModuleData parent_data;
    parent_data.owner_scope       = "tenant:module";
    parent_data.coordinate        = ModuleCoordinate{"test", "parent", "1.0.0", ""};
    parent_data.attestation_id    = "attestation:module";
    parent_data.allowed_capabilities = {"read"};
    parent_data.declared_effects     = {"tool"};
    parent_data.children.push_back(ChildProgramDescriptor{
        "child", version.id(), {ModulePort{"input", contract}}, {ModulePort{"output", contract}},
        {"read"}, {"tool"}, BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1},
        accepted_guarantee});
    auto parent = ProgramModule::create(std::move(parent_data));

    ModuleResolution resolution;
    resolution.root = parent.coordinate();
    resolution.modules.push_back(parent);
    return LinkFixture{std::move(parent), std::move(resolution), std::move(bundle),
                       std::move(child_bundle), std::move(version)};
}

LinkFixture make_fixture(std::string          child_owner,
                         std::string          child_binding,
                         ExecutionGuarantee   child_guarantee,
                         ExecutionGuarantee   accepted_guarantee) {
    return make_fixture(std::move(child_owner), std::move(child_binding), 0, 1, 2, 1, 10, 1,
                        child_guarantee, accepted_guarantee);
}

struct OverflowCompositionFixture {
    ProgramBundle      parent_bundle;
    ProgramComposition composition;
};

OverflowCompositionFixture make_overflow_composition(BudgetLimits first_budget,
                                                     BudgetLimits second_budget,
                                                     BudgetLimits parent_allocation) {
    const auto           module_root = ModuleResolution{}.dependency_merkle_root();
    const ContractRecord contract{1, json{{"type", "object"}}};
    const auto           registry  = make_registry();
    const auto           admission = make_admission(registry);
    auto first_bundle = make_bundle(
        module_root, registry.fingerprint(), contract, contract, "unused-a", 0,
        first_budget.max_total_children, 1, first_budget.max_concurrency, 10,
        first_budget.max_dynamic_compiles, ExecutionGuarantee::Strict, first_budget);
    auto second_bundle = make_bundle(
        module_root, registry.fingerprint(), contract, contract, "unused-b", 0,
        second_budget.max_total_children, 1, second_budget.max_concurrency, 10,
        second_budget.max_dynamic_compiles, ExecutionGuarantee::Strict, second_budget);

    const auto make_child_policy = [&](std::string id, const BudgetLimits& ceiling) {
        PolicySnapshotBuilder builder;
        builder.id(std::move(id))
            .semantic_version("1.0.0")
            .owner_scope("tenant:module")
            .admission_profile(admission)
            .allow_capability("read")
            .allow_effect("tool")
            .budget_ceiling(ceiling);
        return std::move(builder).build();
    };
    const auto     first_policy  = make_child_policy("overflow-policy-a", first_budget);
    const auto     second_policy = make_child_policy("overflow-policy-b", second_budget);
    ProgramVersion first_version(ProgramVersionData{
        first_bundle.id(),
        admission,
        first_policy,
        {},
        "tenant:module",
        CoreMaterializationReceipt{
            "compiler:module", registry.fingerprint(), {CorePlanIdentity{"main", digest('c')}}},
        ExecutionGuarantee::Strict});
    ProgramVersion second_version(ProgramVersionData{
        second_bundle.id(),
        admission,
        second_policy,
        {},
        "tenant:module",
        CoreMaterializationReceipt{
            "compiler:module", registry.fingerprint(), {CorePlanIdentity{"main", digest('c')}}},
        ExecutionGuarantee::Strict});

    auto parent_bundle =
        make_composition_bundle(registry.fingerprint(), contract, contract, parent_allocation);
    ProgramModuleData parent_data;
    parent_data.owner_scope          = "tenant:module";
    parent_data.coordinate           = ModuleCoordinate{"test", "overflow-parent", "1.0.0", ""};
    parent_data.attestation_id       = "attestation:module";
    parent_data.allowed_capabilities = {"read"};
    parent_data.declared_effects     = {"tool"};
    parent_data.children             = {
        ChildProgramDescriptor{"child-a",
                               first_version.id(),
                                           {ModulePort{"input", contract}},
                                           {ModulePort{"output", contract}},
                                           {"read"},
                                           {"tool"},
                               first_budget,
                               ExecutionGuarantee::Strict},
        ChildProgramDescriptor{"child-b",
                               second_version.id(),
                                           {ModulePort{"input", contract}},
                                           {ModulePort{"output", contract}},
                                           {"read"},
                                           {"tool"},
                               second_budget,
                               ExecutionGuarantee::Strict},
    };
    auto             parent = ProgramModule::create(std::move(parent_data));
    ModuleResolution resolution;
    resolution.root = parent.coordinate();
    resolution.modules.push_back(parent);
    ProgramComposition composition{
        std::move(parent),
        std::move(resolution),
        {ChildProgramBinding{"child-a", std::move(first_bundle), std::move(first_version)},
         ChildProgramBinding{"child-b", std::move(second_bundle), std::move(second_version)}}};
    return OverflowCompositionFixture{std::move(parent_bundle), std::move(composition)};
}

TEST(ProgramModuleTest, LinksExactChildAndRoundTripsImmutableReceipt) {
    auto fixture = make_fixture();
    const auto receipt = link_module_child(fixture.resolution, fixture.parent, "child",
                                           fixture.child_bundle, fixture.version);

    EXPECT_EQ(receipt.owner_scope(), "tenant:module");
    EXPECT_EQ(receipt.parent_module_id(), fixture.parent.id());
    EXPECT_EQ(receipt.child_program_version_id(), fixture.version.id());
    EXPECT_EQ(receipt.child_bundle_id(), fixture.child_bundle.id());
    EXPECT_EQ(receipt.granted_capabilities(), std::vector<std::string>({"read"}));
    EXPECT_EQ(receipt.granted_effects(), std::vector<std::string>({"tool"}));
    EXPECT_EQ(receipt.budget(), (BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1}));

    const auto parsed = ModuleLinkReceipt::parse(receipt.serialize_canonical());
    EXPECT_EQ(parsed.id(), receipt.id());
    EXPECT_EQ(parsed.serialize_canonical(), receipt.serialize_canonical());
}

TEST(ProgramModuleTest, RequiresExplicitChildGuaranteeAcceptanceAndPersistsIt) {
    auto rejected =
        make_fixture("tenant:module", "child", ExecutionGuarantee::Recorded,
                     ExecutionGuarantee::Strict);
    EXPECT_THROW(link_module_child(rejected.resolution, rejected.parent, "child", rejected.bundle,
                                   rejected.version),
                 std::invalid_argument);

    auto accepted =
        make_fixture("tenant:module", "child", ExecutionGuarantee::Recorded,
                     ExecutionGuarantee::Recorded);
    ASSERT_EQ(accepted.child_bundle.id(), accepted.version.bundle_id());
    const auto receipt = link_module_child(accepted.resolution, accepted.parent, "child",
                                           accepted.child_bundle, accepted.version);
    EXPECT_EQ(receipt.minimum_execution_guarantee(), ExecutionGuarantee::Recorded);
    EXPECT_EQ(ModuleLinkReceipt::parse(receipt.serialize_canonical()).minimum_execution_guarantee(),
              ExecutionGuarantee::Recorded);
}

TEST(ProgramModuleTest, RejectsChildOwnerOutsideParentScope) {
    auto fixture = make_fixture("tenant:other");
    EXPECT_THROW(link_module_child(fixture.resolution, fixture.parent, "child",
                                   fixture.child_bundle,
                                   fixture.version), std::invalid_argument);
}

TEST(ProgramModuleTest, ResolverRejectsCrossScopeAndUnapprovedCapabilities) {
    auto fixture = make_fixture();
    ModuleStoreHandle store   = std::make_shared<InMemoryModuleStore>();
    store->publish(fixture.parent);

    PolicySnapshotBuilder owner_policy_builder;
    owner_policy_builder.id("resolver-owner-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:other")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(fixture.parent.id())
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto owner_policy = std::move(owner_policy_builder).build();

    EXPECT_THROW(ModuleResolver(store).resolve(fixture.parent.coordinate(), owner_policy),
                 std::invalid_argument);

    PolicySnapshotBuilder capability_policy_builder;
    capability_policy_builder.id("resolver-capability-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(fixture.parent.id())
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto capability_policy = std::move(capability_policy_builder).build();

    EXPECT_THROW(ModuleResolver(store).resolve(fixture.parent.coordinate(), capability_policy),
                 std::invalid_argument);

    PolicySnapshotBuilder effect_policy_builder;
    effect_policy_builder.id("resolver-effect-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(fixture.parent.id())
        .allow_capability("read")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto effect_policy = std::move(effect_policy_builder).build();
    EXPECT_THROW(ModuleResolver(store).resolve(fixture.parent.coordinate(), effect_policy),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, ResolverReturnsCompletePinnedDependencyClosure) {
    ProgramModuleData dependency_data;
    dependency_data.owner_scope    = "tenant:module";
    dependency_data.coordinate     = ModuleCoordinate{"test", "dependency", "1.0.0", ""};
    dependency_data.attestation_id = "attestation:module";
    dependency_data.allowed_capabilities = {"read"};
    dependency_data.declared_effects     = {"tool"};
    const auto dependency = ProgramModule::create(std::move(dependency_data));

    ProgramModuleData root_data;
    root_data.owner_scope    = "tenant:module";
    root_data.coordinate     = ModuleCoordinate{"test", "root", "1.0.0", ""};
    root_data.attestation_id = "attestation:module";
    root_data.dependencies   = {dependency.coordinate()};
    root_data.allowed_capabilities = {"read"};
    root_data.declared_effects     = {"tool"};
    const auto root = ProgramModule::create(std::move(root_data));

    ModuleStoreHandle store = std::make_shared<InMemoryModuleStore>();
    store->publish(dependency);
    store->publish(root);

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("resolver-closure-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(root.id())
        .allow_module_digest(dependency.id())
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto policy = std::move(policy_builder).build();

    const auto resolution = ModuleResolver(store).resolve(root.coordinate(), policy);
    EXPECT_EQ(resolution.modules.size(), 2U);
    EXPECT_EQ(resolution.receipts.size(), 2U);
    EXPECT_NO_THROW(validate_module_resolution(resolution));
    EXPECT_EQ(resolution.root, root.coordinate());
}

TEST(ProgramModuleTest, VerifiedResolverIsAnExactImmutableReceiptAllowlist) {
    ProgramModuleData module_data;
    module_data.owner_scope    = "tenant:module";
    module_data.coordinate     = ModuleCoordinate{"sealed", "allowlisted", "1.0.0", ""};
    module_data.attestation_id = "attestation:module";
    const auto module          = ProgramModule::create(std::move(module_data));

    ModuleResolution resolution;
    resolution.root = module.coordinate();
    resolution.modules.push_back(module);
    resolution.receipts.push_back({module.coordinate().qualified_name(), module.id()});

    VerifiedModuleResolver resolver(resolution);
    const auto coordinate = resolver.resolve(module.coordinate().qualified_name());
    ASSERT_TRUE(coordinate.has_value());
    EXPECT_EQ(*coordinate, module.coordinate());
    EXPECT_FALSE(resolver.resolve("sealed:allowlisted@2.0.0").has_value());
    EXPECT_FALSE(resolver.resolve("file:///etc/passwd").has_value());

    resolution.receipts.clear();
    resolution.modules.clear();
    EXPECT_TRUE(resolver.resolve(module.coordinate().qualified_name()).has_value());
    EXPECT_EQ(resolver.resolution().receipts.size(), 1U);
}

TEST(ProgramModuleTest, ResolutionRejectsUnpinnedDependency) {
    ProgramModuleData root_data;
    root_data.owner_scope    = "tenant:module";
    root_data.coordinate     = ModuleCoordinate{"test", "unresolved", "1.0.0", ""};
    root_data.attestation_id = "attestation:module";
    root_data.dependencies = {
        ModuleCoordinate{"test", "missing", "1.0.0", digest('d')}};
    const auto root = ProgramModule::create(std::move(root_data));

    ModuleResolution resolution;
    resolution.root = root.coordinate();
    resolution.modules.push_back(root);
    EXPECT_THROW(validate_module_resolution(resolution), std::invalid_argument);
}

TEST(ProgramModuleTest, OwnerQualifiedLookupHidesForeignModuleIdentity) {
    auto fixture = make_fixture();
    ModuleStoreHandle store   = std::make_shared<InMemoryModuleStore>();
    store->publish(fixture.parent);

    EXPECT_TRUE(store->get("tenant:module", fixture.parent.id()).has_value());
    EXPECT_FALSE(store->get("tenant:other", fixture.parent.id()).has_value());
}

TEST(ProgramModuleTest, ResolverRejectsQuarantinedModuleEvenWithPinnedIdentity) {
    auto fixture = make_fixture();
    ModuleStoreHandle store   = std::make_shared<InMemoryModuleStore>();
    store->publish(fixture.parent);
    store->set_lifecycle(fixture.parent.id(), ModuleLifecycle::Quarantined);

    PolicySnapshotBuilder builder;
    builder.id("resolver-lifecycle-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(fixture.parent.id())
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto policy = std::move(builder).build();

    EXPECT_THROW(ModuleResolver(store).resolve(fixture.parent.coordinate(), policy),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, RejectsDescriptorVersionSubstitution) {
    auto fixture = make_fixture();
    auto forged = fixture.version;
    ProgramModuleData parent_data;
    parent_data.owner_scope          = fixture.parent.owner_scope();
    parent_data.coordinate           = fixture.parent.coordinate();
    parent_data.attestation_id       = fixture.parent.attestation_id();
    parent_data.allowed_capabilities = fixture.parent.allowed_capabilities();
    parent_data.declared_effects     = fixture.parent.declared_effects();
    parent_data.children             = fixture.parent.children();
    parent_data.children.front().program_version_id = digest('4');
    parent_data.coordinate.content_identity.clear();
    const auto substituted_parent = ProgramModule::create(std::move(parent_data));
    auto resolution               = fixture.resolution;
    resolution.root               = substituted_parent.coordinate();
    resolution.modules.front()    = substituted_parent;

    EXPECT_THROW(link_module_child(resolution, substituted_parent, "child", fixture.child_bundle,
                                   forged),
                 std::invalid_argument);
}

// link_module_child recognizes the parent in the resolution by its id and lifecycle, without encoding
// both modules. That is sound only if no change to a structural field keeps the id, and a lifecycle
// that differs is refused.
TEST(ProgramModuleTest, LinkRecognizesTheResolvedParentByIdAndLifecycle) {
    auto       fixture = make_fixture();
    const auto data_of = [](const ProgramModule& module) {
        ProgramModuleData data;
        data.owner_scope             = module.owner_scope();
        data.coordinate              = module.coordinate();
        data.coordinate.content_identity.clear();
        data.attestation_id          = module.attestation_id();
        data.lifecycle               = module.lifecycle();
        data.dependencies            = module.dependencies();
        data.pure_javascript_source  = module.pure_javascript_source();
        data.children                = module.children();
        data.allowed_capabilities    = module.allowed_capabilities();
        data.declared_effects        = module.declared_effects();
        return data;
    };
    const auto link_with = [&](const ProgramModule& resolved) {
        auto resolution            = fixture.resolution;
        resolution.modules.front() = resolved;
        return link_module_child(resolution, fixture.parent, "child", fixture.child_bundle,
                                 fixture.version);
    };
    const auto expected = link_module_child(fixture.resolution, fixture.parent, "child",
                                            fixture.child_bundle, fixture.version);

    // The same module rebuilt from its stored bytes has the same id and bytes, and links.
    const auto reparsed = ProgramModule::parse(fixture.parent.serialize_canonical());
    EXPECT_EQ(reparsed.id(), fixture.parent.id());
    EXPECT_EQ(reparsed.serialize_canonical(), fixture.parent.serialize_canonical());
    EXPECT_EQ(link_with(reparsed).id(), expected.id());

    // Each structural field changed alone gives another id, so that copy cannot stand for the parent.
    std::vector<ProgramModuleData> variants(9, data_of(fixture.parent));
    variants[0].owner_scope = "tenant:other";
    variants[1].coordinate.semantic_version = "1.0.1";
    variants[2].attestation_id = "attestation:other";
    variants[3].dependencies.push_back(ModuleCoordinate{"test", "dependency", "1.0.0", digest('5')});
    variants[4].pure_javascript_source = "export function main() { return 1; }";
    variants[5].children.front().name = "renamed";
    variants[6].children.front().budget.max_core_steps += 1;
    variants[7].allowed_capabilities.push_back("write");
    variants[8].declared_effects.push_back("net");
    for (std::size_t i = 0; i < variants.size(); ++i) {
        const auto variant = ProgramModule::create(variants[i]);
        EXPECT_NE(variant.id(), fixture.parent.id()) << "variant " << i;
        EXPECT_THROW((void)link_with(variant), std::invalid_argument) << "variant " << i;
    }

    // Lifecycle is outside the id: a deprecated copy has the parent's id and other bytes, and the
    // link refuses it, whether it is the resolution's copy or the supplied parent.
    auto deprecated_data      = data_of(fixture.parent);
    deprecated_data.lifecycle = ModuleLifecycle::Deprecated;
    const auto deprecated     = ProgramModule::create(std::move(deprecated_data));
    EXPECT_EQ(deprecated.id(), fixture.parent.id());
    EXPECT_NE(deprecated.serialize_canonical(), fixture.parent.serialize_canonical());
    EXPECT_THROW((void)link_with(deprecated), std::invalid_argument);
    EXPECT_THROW((void)link_module_child(fixture.resolution, deprecated, "child",
                                         fixture.child_bundle, fixture.version),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, RejectsChildPolicyAuthorityWiderThanParent) {
    auto fixture = make_fixture();
    PolicySnapshotBuilder policy_builder;
    policy_builder.id("broader-child-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_capability("read")
        .allow_capability("write")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    const auto broad_policy = std::move(policy_builder).build();
    const ProgramVersion broad_version(
        ProgramVersionData{fixture.child_bundle.id(), fixture.version.admission_profile(), broad_policy, {},
                           "tenant:module",
                           CoreMaterializationReceipt{"compiler:module",
                                                      fixture.version.admission_profile().registry_fingerprint(),
                                                      {CorePlanIdentity{"main", digest('c')}}}});

    ProgramModuleData parent_data;
    parent_data.owner_scope          = fixture.parent.owner_scope();
    parent_data.coordinate           = fixture.parent.coordinate();
    parent_data.attestation_id       = fixture.parent.attestation_id();
    parent_data.allowed_capabilities = fixture.parent.allowed_capabilities();
    parent_data.declared_effects     = fixture.parent.declared_effects();
    parent_data.children             = fixture.parent.children();
    parent_data.children.front().program_version_id = broad_version.id();
    parent_data.coordinate.content_identity.clear();
    const auto parent = ProgramModule::create(std::move(parent_data));
    ModuleResolution resolution;
    resolution.root = parent.coordinate();
    resolution.modules.push_back(parent);

    EXPECT_THROW(link_module_child(resolution, parent, "child", fixture.child_bundle, broad_version),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, WholeCompositionValidatesBeforeChildDispatch) {
    auto fixture = make_fixture();
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_NO_THROW(validate_program_composition(fixture.bundle, composition));
}

TEST(ProgramModuleTest, WholeCompositionAccountsForOneParallelMapReservation) {
    auto fixture = make_fixture("tenant:module", "child", 1);
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_NO_THROW(validate_program_composition(fixture.bundle, composition));
}
TEST(ProgramModuleTest, WholeCompositionChargesParallelMapInFlightNotItemCount) {
    auto fixture = make_fixture("tenant:module", "child", 3, 2, 6, 2, 30, 3);
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_NO_THROW(validate_program_composition(fixture.bundle, composition));
}

TEST(ProgramModuleTest, WholeCompositionRejectsParallelMapReservationsBeyondParentAllocation) {
    auto fixture = make_fixture("tenant:module", "child", 3);
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_THROW(validate_program_composition(fixture.bundle, composition), std::invalid_argument);
}
TEST(ProgramModuleTest, WholeCompositionRejectsUint64ChildBudgetAggregationOverflow) {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    auto fixture = make_overflow_composition(BudgetLimits{maximum, 10, 10, 1, 10, 10, 1, 1, 1},
                                             BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1},
                                             BudgetLimits{maximum, 20, 20, 2, 20, 20, 2, 1, 2});

    try {
        validate_program_composition(fixture.parent_bundle, fixture.composition);
        FAIL() << "expected uint64 child-budget aggregation overflow";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "Child budget aggregation overflows wall_time_ms");
    }
}

TEST(ProgramModuleTest, WholeCompositionRejectsUint32ChildBudgetAggregationOverflow) {
    const auto maximum = std::numeric_limits<std::uint32_t>::max();
    auto fixture = make_overflow_composition(BudgetLimits{10, 10, 10, maximum, 10, 10, 1, 1, 1},
                                             BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1},
                                             BudgetLimits{20, 20, 20, maximum, 20, 20, 2, 1, 2});

    try {
        validate_program_composition(fixture.parent_bundle, fixture.composition);
        FAIL() << "expected uint32 child-budget aggregation overflow";
    } catch (const std::invalid_argument& error) {
        EXPECT_STREQ(error.what(), "Child budget aggregation overflows max_concurrency");
    }
}

TEST(ProgramModuleTest, WholeCompositionAggregatesChildDepthByMaximum) {
    auto fixture = make_overflow_composition(
        BudgetLimits{10, 10, 10, 1, 10, 10, 1, MAX_SUPPORTED_CHILD_DEPTH, 1},
        BudgetLimits{10, 10, 10, 1, 10, 10, 1, MAX_SUPPORTED_CHILD_DEPTH, 1},
        BudgetLimits{20, 20, 20, 2, 20, 20, 2, MAX_SUPPORTED_CHILD_DEPTH, 2});

    EXPECT_NO_THROW(validate_program_composition(fixture.parent_bundle, fixture.composition));
}

TEST(ProgramModuleTest, WholeCompositionEnforcesConfiguredChildDepthCeiling) {
    auto depth_9_default = make_overflow_composition(
        BudgetLimits{10, 10, 10, 1, 10, 10, 1, 8, 1},
        BudgetLimits{10, 10, 10, 1, 10, 10, 1, 8, 1},
        BudgetLimits{20, 20, 20, 2, 20, 20, 2, 9, 2});
    EXPECT_THROW(
        validate_program_composition(depth_9_default.parent_bundle, depth_9_default.composition),
        std::invalid_argument);

    const auto           module_root = ModuleResolution{}.dependency_merkle_root();
    const ContractRecord contract{1, json{{"type", "object"}}};
    const auto           registry = make_registry();
    AdmissionProfileBuilder admission_builder;
    admission_builder.id("module-deep-admission")
        .semantic_version("1.0.0")
        .registry(registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .minimum_execution_guarantee(ExecutionGuarantee::Strict)
        .max_supported_child_depth(12)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered);
    const auto deep_admission = std::move(admission_builder).build();

    const auto child_budget  = BudgetLimits{10, 10, 10, 1, 10, 10, 1, 12, 12};
    const auto parent_budget = BudgetLimits{20, 20, 20, 2, 20, 20, 2, 12, 13};
    const auto child_bundle  = make_bundle(
        module_root, registry.fingerprint(), contract, contract, "child", 0,
        child_budget.max_total_children, 1, child_budget.max_concurrency, 10,
        child_budget.max_dynamic_compiles, ExecutionGuarantee::Strict, child_budget);
    const auto parent_bundle = make_bundle(
        module_root, registry.fingerprint(), contract, contract, "child", 0,
        parent_budget.max_total_children, 1, parent_budget.max_concurrency, 20,
        parent_budget.max_dynamic_compiles, ExecutionGuarantee::Strict, parent_budget);

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("module-deep-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(deep_admission)
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(parent_budget)
        .minimum_execution_guarantee(ExecutionGuarantee::Strict);
    const auto deep_policy = std::move(policy_builder).build();

    const ProgramVersion child_version(ProgramVersionData{
        child_bundle.id(),
        deep_admission,
        deep_policy,
        {},
        "tenant:module",
        CoreMaterializationReceipt{
            "compiler:module", registry.fingerprint(), {CorePlanIdentity{"main", digest('c')}}},
        ExecutionGuarantee::Strict});

    ProgramModuleData parent_data;
    parent_data.owner_scope          = "tenant:module";
    parent_data.coordinate           = ModuleCoordinate{"test", "parent-deep", "1.0.0", ""};
    parent_data.attestation_id       = "attestation:module";
    parent_data.allowed_capabilities = {"read"};
    parent_data.declared_effects     = {"tool"};
    parent_data.children             = {ChildProgramDescriptor{
        "child",
        child_version.id(),
        {ModulePort{"input", contract}},
        {ModulePort{"output", contract}},
        {"read"},
        {"tool"},
        child_budget,
        ExecutionGuarantee::Strict}};
    const auto parent_module = ProgramModule::create(std::move(parent_data));

    ModuleResolution resolution;
    resolution.root    = parent_module.coordinate();
    resolution.modules = {parent_module};

    const auto receipt =
        link_module_child(resolution, parent_module, "child", child_bundle, child_version);
    EXPECT_EQ(receipt.budget().max_child_depth, 12u);

    const ProgramComposition valid_composition{
        parent_module,
        resolution,
        {ChildProgramBinding{"child", child_bundle, child_version}}};
    EXPECT_NO_THROW(validate_program_composition(parent_bundle, valid_composition));
    EXPECT_NO_THROW(validate_program_composition(parent_bundle, valid_composition, 12));
    EXPECT_THROW(validate_program_composition(parent_bundle, valid_composition, 8),
                 std::invalid_argument);

    const auto over_parent_budget = BudgetLimits{20, 20, 20, 2, 20, 20, 2, 13, 13};
    const auto over_parent_bundle = make_bundle(
        module_root, registry.fingerprint(), contract, contract, "child", 0,
        over_parent_budget.max_total_children, 1, over_parent_budget.max_concurrency, 20,
        over_parent_budget.max_dynamic_compiles, ExecutionGuarantee::Strict, over_parent_budget);
    EXPECT_THROW(validate_program_composition(over_parent_bundle, valid_composition),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, WholeCompositionRejectsUndeclaredSpawnBinding) {
    auto fixture = make_fixture("tenant:module", "missing-child");
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_THROW(validate_program_composition(fixture.bundle, composition), std::invalid_argument);
}

TEST(ProgramModuleTest, WholeCompositionDeniesChildIdentityCollision) {
    auto fixture = make_fixture();
    const ProgramComposition composition{
        fixture.parent,
        fixture.resolution,
        {ChildProgramBinding{"child", fixture.child_bundle, fixture.version},
         ChildProgramBinding{"child", fixture.child_bundle, fixture.version}}};

    EXPECT_THROW(validate_program_composition(fixture.bundle, composition), std::invalid_argument);
}

TEST(ProgramModuleTest, ResolverRejectsDeprecatedPinnedModule) {
    auto fixture = make_fixture();
    ModuleStoreHandle store   = std::make_shared<InMemoryModuleStore>();
    store->publish(fixture.parent);
    store->set_lifecycle(fixture.parent.id(), ModuleLifecycle::Deprecated);

    PolicySnapshotBuilder builder;
    builder.id("resolver-deprecation-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(make_admission(make_registry()))
        .allow_module_digest(fixture.parent.id())
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    EXPECT_THROW(ModuleResolver(store).resolve(fixture.parent.coordinate(),
                                                std::move(builder).build()),
                 std::invalid_argument);
}

TEST(ProgramModuleTest, CompositionAndReceiptScale128ChildrenWithZeroExtraHash) {
    constexpr std::size_t kChildren = 128;
    const auto            module_root = ModuleResolution{}.dependency_merkle_root();
    const ContractRecord  contract{1, json{{"type", "object"}}};
    const auto            registry  = make_registry();
    const auto            admission = make_admission(registry);
    const BudgetLimits    child_budget{10, 10, 10, 1, 10, 10, 1, 1, 1};
    const BudgetLimits    parent_allocation{2000, 2000, 2000, 256, 2000, 2000, 256, 2, 256};

    const auto child_policy = [&] {
        PolicySnapshotBuilder builder;
        builder.id("scale-child-policy")
            .semantic_version("1.0.0")
            .owner_scope("tenant:module")
            .admission_profile(admission)
            .allow_capability("read")
            .allow_effect("tool")
            .budget_ceiling(child_budget);
        return std::move(builder).build();
    }();

    std::vector<ProgramBundle>  child_bundles;
    std::vector<ProgramVersion> child_versions;
    child_bundles.reserve(kChildren);
    child_versions.reserve(kChildren);

    ProgramModuleData parent_data;
    parent_data.owner_scope          = "tenant:module";
    parent_data.coordinate           = ModuleCoordinate{"test", "scale-parent", "1.0.0", ""};
    parent_data.attestation_id       = "attestation:module";
    parent_data.allowed_capabilities = {"read"};
    parent_data.declared_effects     = {"tool"};

    auto children_ids = json::array();
    std::vector<json> spawn_ops;
    spawn_ops.reserve(kChildren);
    for (std::size_t i = 0; i < kChildren; ++i) {
        const std::string name = "child-" + std::to_string(i);
        auto              cb   = make_bundle(module_root, registry.fingerprint(), contract, contract,
                                             "leaf-" + std::to_string(i), 0, 1, 1, 1, 10, 1,
                                             ExecutionGuarantee::Strict, child_budget);
        ProgramVersion cv(ProgramVersionData{
            cb.id(),
            admission,
            child_policy,
            {},
            "tenant:module",
            CoreMaterializationReceipt{
                "compiler:module", registry.fingerprint(), {CorePlanIdentity{"main", digest('c')}}},
            ExecutionGuarantee::Strict});
        parent_data.children.push_back(ChildProgramDescriptor{
            name, cv.id(), {ModulePort{"input", contract}}, {ModulePort{"output", contract}},
            {"read"}, {"tool"}, child_budget, ExecutionGuarantee::Strict});
        const std::string spawn_id = "spawn-" + std::to_string(i);
        children_ids.push_back(spawn_id);
        spawn_ops.push_back(json{{"id", spawn_id},
                                 {"op", "spawn"},
                                 {"source_pointer", "/root/children/" + std::to_string(i)},
                                 {"child_binding", name}});
        child_bundles.push_back(std::move(cb));
        child_versions.push_back(std::move(cv));
    }
    auto operations = json::array({json{{"id", "root"},
                                        {"op", "sequence"},
                                        {"source_pointer", "/root"},
                                        {"children", std::move(children_ids)}}});
    for (auto& op : spawn_ops) operations.push_back(std::move(op));

    const auto parent = ProgramModule::create(std::move(parent_data));
    ModuleResolution resolution;
    resolution.root = parent.coordinate();
    resolution.modules.push_back(parent);

    ProgramBundleData parent_bundle_data;
    {
        const json definition = json{{"schema_version", SealedCoreDefinition::STORAGE_SCHEMA_VERSION},
                                     {"nodes", json{{"main", json{{"type", "module-node"}}}}}};
        parent_bundle_data.source_kind                   = SourceKind::CppBuilder;
        parent_bundle_data.source_hash                   = digest('8');
        parent_bundle_data.canonical_program_hash        = digest('9');
        parent_bundle_data.compiler_build_id             = "compiler:module-scale";
        parent_bundle_data.program_schema_version        = PROGRAM_SCHEMA_VERSION_V2;
        parent_bundle_data.registry_snapshot_fingerprint = registry.fingerprint();
        parent_bundle_data.module_dependency_merkle_root = module_root;
        parent_bundle_data.input_contract                = contract;
        parent_bundle_data.output_contract               = contract;
        parent_bundle_data.orchestration_plan =
            OrchestrationPlanRecord{1, json{{"root", "root"}, {"operations", std::move(operations)}}};
        parent_bundle_data.sealed_core_definitions = {
            SealedCoreDefinition{"main", sealed_core_definition_hash(definition), definition}};
        parent_bundle_data.core_plan_identities = {CorePlanIdentity{"main", digest('c')}};
        parent_bundle_data.executable_registry_identities = {
            ExecutableIdentity{ExecutableKind::Node, "module-node", "1.0.0", digest('5')}};
        parent_bundle_data.capability_effect_closure = CapabilityEffectClosure{{"read"}, {"tool"}};
        parent_bundle_data.execution_guarantee       = ExecutionGuarantee::Strict;
        parent_bundle_data.declared_budget_requirements = {
            BudgetRequirement{"wall_time_ms", 1, parent_allocation.wall_time_ms},
            BudgetRequirement{"model_tokens", 1, parent_allocation.model_tokens},
            BudgetRequirement{"monetary_microunits", 1, parent_allocation.monetary_microunits},
            BudgetRequirement{"max_concurrency", 1, parent_allocation.max_concurrency},
            BudgetRequirement{"max_program_operations", 1, parent_allocation.max_program_operations},
            BudgetRequirement{"max_core_steps", 1, parent_allocation.max_core_steps},
            BudgetRequirement{"max_dynamic_compiles", 1, parent_allocation.max_dynamic_compiles},
            BudgetRequirement{"max_child_depth", 1, parent_allocation.max_child_depth},
            BudgetRequirement{"max_total_children", 1, parent_allocation.max_total_children},
        };
    }
    const ProgramBundle parent_bundle(std::move(parent_bundle_data));

    ProgramComposition composition{parent, resolution, {}};
    composition.children.reserve(kChildren);
    for (std::size_t i = 0; i < kChildren; ++i) {
        composition.children.push_back(ChildProgramBinding{
            "child-" + std::to_string(i), child_bundles[i], child_versions[i]});
    }

    EXPECT_NO_THROW(validate_program_composition(parent_bundle, composition));

    for (const std::size_t idx : {std::size_t{0}, std::size_t{64}, kChildren - 1}) {
        const auto receipt = link_module_child(resolution, parent, "child-" + std::to_string(idx),
                                               child_bundles[idx], child_versions[idx]);
        const auto encoded = receipt.serialize_canonical();
        const auto reparsed = ModuleLinkReceipt::parse(encoded);
        EXPECT_EQ(reparsed.id(), receipt.id());
        EXPECT_EQ(reparsed.serialize_canonical(), encoded);

#if defined(NEOGRAPH_PROGRAM_TESTING)
        const auto before = detail::v3_work_counts();
#endif
        std::size_t len = 0;
        for (int pass = 0; pass < 50; ++pass) len += receipt.serialize_canonical().size();
        EXPECT_GT(len, 0U);
#if defined(NEOGRAPH_PROGRAM_TESTING)
        const auto after = detail::v3_work_counts();
        EXPECT_EQ(after.canonicalisations, before.canonicalisations);
        EXPECT_EQ(after.identity_hashes, before.identity_hashes);
#endif
    }

    auto store = std::make_shared<InMemoryModuleStore>();
    std::vector<ProgramModule> deps;
    std::vector<ModuleCoordinate> dep_coords;
    for (std::size_t i = 0; i < 15; ++i) {
        ProgramModuleData d;
        d.owner_scope          = "tenant:module";
        d.coordinate           = ModuleCoordinate{"test", "dep-" + std::to_string(i), "1.0.0", ""};
        d.attestation_id       = "attestation:module";
        d.allowed_capabilities = {"read"};
        d.declared_effects     = {"tool"};
        auto dep               = ProgramModule::create(std::move(d));
        store->publish_sync(dep);
        dep_coords.push_back(dep.coordinate());
        deps.push_back(std::move(dep));
    }
    ProgramModuleData root_d;
    root_d.owner_scope          = "tenant:module";
    root_d.coordinate           = ModuleCoordinate{"test", "dag-root", "1.0.0", ""};
    root_d.attestation_id       = "attestation:module";
    root_d.dependencies         = dep_coords;
    root_d.allowed_capabilities = {"read"};
    root_d.declared_effects     = {"tool"};
    const auto dag_root         = ProgramModule::create(std::move(root_d));
    store->publish_sync(dag_root);

    PolicySnapshotBuilder dag_policy_builder;
    dag_policy_builder.id("dag-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:module")
        .admission_profile(admission)
        .allow_module_digest(dag_root.id())
        .allow_capability("read")
        .allow_effect("tool")
        .budget_ceiling(BudgetLimits{10, 10, 10, 1, 10, 10, 1, 1, 1});
    for (const auto& dep : deps) dag_policy_builder.allow_module_digest(dep.id());
    const auto dag_policy = std::move(dag_policy_builder).build();

    const auto dag_res = ModuleResolver(store).resolve(dag_root.coordinate(), dag_policy);
    EXPECT_EQ(dag_res.modules.size(), 16U);
    const VerifiedModuleResolver verified(dag_res);
    EXPECT_TRUE(verified.resolve(dag_root.coordinate().qualified_name()).has_value());
    for (const auto& dep : deps) {
        const auto got = verified.resolve(dep.coordinate().qualified_name());
        ASSERT_TRUE(got.has_value());
        EXPECT_EQ(got->content_identity, dep.id());
    }
    EXPECT_FALSE(verified.resolve("test:missing@1.0.0").has_value());
}

TEST(ProgramModuleTest, ModuleLinkReceiptDirectCanonicalMatchesExplicitJsonWithEscaping) {
    ModuleLinkReceiptData data;
    data.owner_scope                       = R"(tenant:"quoted"\café)";
    data.parent_module_id                  = digest('a');
    data.dependency_merkle_root            = digest('b');
    data.child_name                        = R"(child\"name"\α)";
    data.child_program_version_id          = digest('c');
    data.child_bundle_id                   = digest('d');
    data.child_input_contract_fingerprint  = digest('e');
    data.child_output_contract_fingerprint = digest('f');
    data.granted_capabilities              = {R"(cap:"quoted")", R"(cap\slash\café)"};
    data.granted_effects                   = {R"(eff:"quoted"\β)"};
    data.budget                            = BudgetLimits{100, 200, 300, 4, 500, 600, 7, 2, 16};
    data.minimum_execution_guarantee       = ExecutionGuarantee::Recorded;

    const auto receipt  = ModuleLinkReceipt::create(data);
    const auto reparsed = ModuleLinkReceipt::parse(receipt.serialize_canonical());
    EXPECT_EQ(reparsed.id(), receipt.id());
    EXPECT_EQ(reparsed.serialize_canonical(), receipt.serialize_canonical());

    // Granted capability/effect lists are sorted by ModuleLinkReceipt::create().
    auto sorted_caps = data.granted_capabilities;
    auto sorted_effs = data.granted_effects;
    std::sort(sorted_caps.begin(), sorted_caps.end());
    std::sort(sorted_effs.begin(), sorted_effs.end());

    json budget_json{
        {"wall_time_ms", data.budget.wall_time_ms},
        {"model_tokens", data.budget.model_tokens},
        {"monetary_microunits", data.budget.monetary_microunits},
        {"max_concurrency", data.budget.max_concurrency},
        {"max_program_operations", data.budget.max_program_operations},
        {"max_core_steps", data.budget.max_core_steps},
        {"max_dynamic_compiles", data.budget.max_dynamic_compiles},
        {"max_child_depth", data.budget.max_child_depth},
        {"max_total_children", data.budget.max_total_children},
    };
    auto build_explicit_body = [&](std::string_view id_value) {
        return json{
            {"format", "neograph-program-module-link"},
            {"storage_schema_version", ModuleLinkReceipt::STORAGE_SCHEMA_VERSION},
            {"id", std::string(id_value)},
            {"owner_scope", data.owner_scope},
            {"parent_module_id", data.parent_module_id},
            {"dependency_merkle_root", data.dependency_merkle_root},
            {"child_name", data.child_name},
            {"child_program_version_id", data.child_program_version_id},
            {"child_bundle_id", data.child_bundle_id},
            {"child_input_contract_fingerprint", data.child_input_contract_fingerprint},
            {"child_output_contract_fingerprint", data.child_output_contract_fingerprint},
            {"granted_capabilities", sorted_caps},
            {"granted_effects", sorted_effs},
            {"budget", budget_json},
            {"minimum_execution_guarantee", std::string(to_string(data.minimum_execution_guarantee))},
        };
    };

    const auto expected_id = detail::sha256_identity(
        "program-module-link/v1", detail::canonical_json_bytes(build_explicit_body("")));
    const auto expected_canonical = detail::canonical_json_bytes(build_explicit_body(expected_id));
    EXPECT_EQ(receipt.id(), expected_id);
    EXPECT_EQ(receipt.serialize_canonical(), expected_canonical);

    ModuleLinkReceiptData bad_control = data;
    bad_control.child_name            = "bad\nline";
    EXPECT_THROW(ModuleLinkReceipt::create(bad_control), std::invalid_argument);
}

}  // namespace

#include <neograph/async/run_sync.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/program/program.h>
#include <neograph/provider.h>
#include "fixtures/typed_provider.h"
#include <neograph/tool.h>
#include <neograph/program/store.h>
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
#include <neograph/program/sqlite_store.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
#include <neograph/program/postgres_store.h>
#endif
#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
#include <filesystem>
#endif
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <cstdlib>
#include "bundle_access.h"
#include "catalog_access.h"
#include "canonical_json.h"
#include "registry_access.h"
#include "fixtures/program_store_backends.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#if NEOGRAPH_BUILD_THREADS
#include <barrier>
#endif
#include <cstdint>
#if NEOGRAPH_BUILD_THREADS
#include <future>
#endif
#include <optional>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "fixtures/store_handle.h"

using neograph::program::test_support::OwnedProgramStore;
using neograph::program::test_support::ProgramStoreHandle;

namespace {

using neograph::json;
using namespace neograph::graph;
using namespace neograph::program;

std::string digest(char value) {
    return "sha256:" + std::string(64, value);
}

std::atomic<unsigned> factory_calls{0};
std::atomic<unsigned> node_calls{0};
std::atomic<unsigned> provider_calls{0};
std::atomic<unsigned> tool_calls{0};
std::atomic<unsigned> requirement_resolver_calls{0};
std::atomic<unsigned> binder_calls{0};

ExecutableManifest manifest(ExecutableKind kind, std::string name, char implementation) {
    return ExecutableManifest{{kind, std::move(name), "1.0.0", digest(implementation)},
                              EffectMode::Brokered,
                              "attestation:catalog",
                              {},
                              {},
                              {}};
}

class CatalogNode final : public GraphNode {
public:
    explicit CatalogNode(std::string name) : name_(std::move(name)) {}

    asio::awaitable<NodeOutput> run(NodeInput) override {
        ++node_calls;
        co_return NodeOutput{};
    }

    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

class CatalogProvider final : public neograph::test::LocalProvider {
public:
    explicit CatalogProvider(std::string name = "catalog-provider")
        : LocalProvider([](auto, const auto&, const auto&)
                            -> asio::awaitable<sp::runtime::Result> {
              ++provider_calls;
              co_return neograph::test::success("");
          }, std::move(name)) {}
};

class CatalogTool final : public neograph::Tool {
public:
    explicit CatalogTool(std::string name = "catalog-tool") : name_(std::move(name)) {}

    neograph::ChatTool get_definition() const override {
        return {name_, "catalog test tool", json{{"type", "object"}}};
    }
    std::string execute(const json&) override {
        ++tool_calls;
        return "ok";
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

class CatalogToolCallingProvider final : public neograph::test::LocalProvider {
public:
    explicit CatalogToolCallingProvider(
        std::shared_ptr<std::string> requested = std::make_shared<std::string>("catalog-tool"))
        : LocalProvider([requested](neograph::ProviderRequest request,
                                    const neograph::PreparedProviderRequest&,
                                    const auto&) -> asio::awaitable<sp::runtime::Result> {
              ++provider_calls;
              const auto& tools = std::get<sp::chat::Request>(request.payload).tools;
              EXPECT_EQ(tools.size(), 1U);
              EXPECT_EQ(tools.at(0).name, "catalog-tool");
              co_return neograph::test::success(std::vector<sp::Message>{
                  {"tool-request", sp::Role::Assistant, {sp::ToolCall{
                      "call-1", *requested, sp::ToolCallKind::ClientExecuted,
                      neograph::test::document("{}")}}}});
          }, "catalog-provider"), requested_(std::move(requested)) {}
    void request_tool(std::string name) { *requested_ = std::move(name); }
private:
    std::shared_ptr<std::string> requested_;
};

RegistrySnapshot registry(bool                     failing_factory = false,
                          std::vector<std::string> capabilities    = {},
                          std::vector<std::string> effects         = {},
                          ExecutionGuarantee       node_guarantee  = ExecutionGuarantee::Strict) {
    RegistrySnapshotBuilder builder;
    auto                    node = manifest(ExecutableKind::Node, "catalog-node", '1');
    node.required_capabilities   = std::move(capabilities);
    node.declared_effects        = std::move(effects);
    node.execution_guarantee     = node_guarantee;
    builder.add_node(
        std::move(node),
        [failing_factory](const std::string& name, const json&, const NodeContext&) {
            ++factory_calls;
            if (failing_factory) throw std::runtime_error("factory rejected construction");
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object());
    builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

RegistrySnapshot bound_registry() {
    RegistrySnapshotBuilder builder;
    const auto              provider = manifest(ExecutableKind::Provider, "catalog-provider", '3');
    const auto              tool     = manifest(ExecutableKind::Tool, "catalog-tool", '4');
    builder.add_provider(provider, ProviderMetadata{json::object(), json::object()});
    builder.add_tool(tool, ToolMetadata{json::object(), json::object()});
    builder.add_node(
        manifest(ExecutableKind::Node, "bound-catalog-node", '5'),
        [](const std::string& name, const json&, const NodeContext& context) {
            ++factory_calls;
            if (context.provider || context.provider_name != "catalog-provider" ||
                !context.tools.empty() ||
                context.tool_definitions.size() != 1 ||
                context.tool_definitions.front().name != "catalog-tool") {
                throw std::runtime_error("brokered factory received incorrect capabilities");
            }
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"},
             {"properties",
              json{{"type", json{{"type", "string"}}},
                   {"provider", json{{"type", "string"}}},
                   {"tool_ids", json{{"type", "array"}, {"items", json{{"type", "string"}}}}}}},
             {"additionalProperties", false}},
        json::object(),
        [provider = provider.identity, tool = tool.identity](const json& config) {
            ++requirement_resolver_calls;
            std::vector<ExecutableIdentity> result;
            if (config.value("provider", std::string{}) == provider.name)
                result.push_back(provider);
            if (config.contains("tool_ids") && config["tool_ids"].is_array()) {
                for (const auto& configured : config["tool_ids"]) {
                    if (configured.is_string() && configured.get<std::string>() == tool.name) {
                        result.push_back(tool);
                        break;
                    }
                }
            }
            return result;
        });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

CatalogCapabilityBinding make_binding(const std::vector<ExecutableIdentity>& requested,
                                      char                                   route) {
    CatalogCapabilityBinding                     binding;
    std::vector<std::unique_ptr<neograph::Tool>> tools;
    for (const auto& identity : requested) {
        binding.receipts.push_back({identity, digest(route)});
        if (identity.kind == ExecutableKind::Provider) {
            binding.node_context.provider = std::make_shared<CatalogProvider>();
        } else if (identity.kind == ExecutableKind::Tool) {
            tools.push_back(std::make_unique<CatalogTool>());
        }
    }
    binding.tools = neograph::ToolSet(std::move(tools));
    return binding;
}

json requirements(std::uint64_t max_concurrency = 1) {
    return json::array({
        json{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 1000}},
        json{{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 100}},
        json{{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 100}},
        json{{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", max_concurrency}},
        json{{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1}},
        json{{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 20}},
        json{{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
        json{{"resource", "max_child_depth"}, {"minimum", 0}, {"maximum", 0}},
        json{{"resource", "max_total_children"}, {"minimum", 0}, {"maximum", 0}},
    });
}

json document() {
    json definition{
        {"schema_version", 1},
        {"name", "main"},
        {"channels", json{{"value", json{{"reducer", "catalog-overwrite"}, {"initial", 0}}}}},
        {"nodes", json{{"work", json{{"type", "catalog-node"}}}}},
        {"edges", json::array({json{{"from", "__start__"}, {"to", "work"}},
                               json{{"from", "work"}, {"to", "__end__"}}})},
        {"conditional_edges", json::array()}};
    return json{
        {"program_schema_version", 1},
        {"input_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
        {"output_contract", json{{"schema_version", 1}, {"schema", json::object()}}},
        {"root",
         json{{"op", "call_core"}, {"name", "main"}, {"definition", std::move(definition)}}},
        {"declared_budget_requirements", requirements()}};
}

json bound_document(std::uint64_t max_concurrency = 1) {
    auto result = document();
    result["root"]["definition"]["nodes"]["work"] =
        json{{"type", "bound-catalog-node"},
             {"provider", "catalog-provider"},
             {"tool_ids", json::array({"catalog-tool"})}};
    result["declared_budget_requirements"] = requirements(max_concurrency);
    result["input_contract"]["schema"] =
        json{{"type", "object"},
             {"required", json::array({"task"})},
             {"properties", json{{"task", json{{"type", "string"}}}}},
             {"additionalProperties", false}};
    result["output_contract"]["schema"] =
        json{{"type", "object"},
             {"required", json::array({"answer"})},
             {"properties", json{{"answer", json{{"type", "string"}}}}},
             {"additionalProperties", false}};
    return result;
}

AdmissionProfile profile(const RegistrySnapshot& snapshot,
                         bool                    allow_source = true,
                         bool                    allow_node   = true,
                         bool                    allow_mode   = true,
                         std::uint32_t           max_schema_version = 1,
                         ExecutionGuarantee      minimum_guarantee = ExecutionGuarantee::Strict) {
    AdmissionProfileBuilder builder;
    builder.id("catalog-profile")
        .semantic_version("1.0.0")
        .registry(snapshot)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(max_schema_version)
        .minimum_execution_guarantee(minimum_guarantee);
    if (allow_source) builder.allow_source_kind(SourceKind::CppBuilder);
    if (allow_mode) builder.allow_effect_mode(EffectMode::Brokered);
    for (const auto& identity : snapshot.identities()) {
        if (allow_node || identity.kind != ExecutableKind::Node) {
            builder.allow_executable(identity);
        }
    }
    return std::move(builder).build();
}

PolicySnapshot policy(const AdmissionProfile& admission,
                      BudgetLimits            ceiling = {1000, 100, 100, 1, 1, 20, 1, 1, 1},
                      bool                    allow_capability  = false,
                      bool                    allow_effect      = false,
                      ExecutionGuarantee      minimum_guarantee = ExecutionGuarantee::Strict) {
    PolicySnapshotBuilder builder;
    builder.id("catalog-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(admission)
        .budget_ceiling(ceiling)
        .minimum_execution_guarantee(minimum_guarantee);
    if (allow_capability) builder.allow_capability("catalog-capability");
    if (allow_effect) builder.allow_effect("catalog-effect");
    return std::move(builder).build();
}

ProgramBundle compile(const RegistrySnapshot& snapshot) {
    ProgramCompiler compiler(snapshot, {"catalog-test/v1"});
    return compiler.compile(ProgramSource::from_cpp_builder("test:catalog", 1, document()));
}

ProgramBundle compile_bound(const RegistrySnapshot& snapshot, std::uint64_t max_concurrency = 1) {
    ProgramCompiler compiler(snapshot, {"catalog-test/v1"});
    return compiler.compile(
        ProgramSource::from_cpp_builder("test:catalog-bound", 1, bound_document(max_concurrency)));
}

ProgramBundleData copy_data(const ProgramBundle& bundle) {
    ProgramBundleData data;
    data.source_kind                    = bundle.source_kind();
    data.source_hash                    = bundle.source_hash();
    data.canonical_program_hash         = bundle.canonical_program_hash();
    data.compiler_build_id              = bundle.compiler_build_id();
    data.control_source                 = bundle.control_source();
    data.program_schema_version         = bundle.program_schema_version();
    data.registry_snapshot_fingerprint  = bundle.registry_snapshot_fingerprint();
    data.module_dependency_merkle_root  = bundle.module_dependency_merkle_root();
    data.input_contract                 = bundle.input_contract();
    data.output_contract                = bundle.output_contract();
    data.orchestration_plan             = bundle.orchestration_plan();
    data.sealed_core_definitions        = bundle.sealed_core_definitions();
    data.core_plan_identities           = bundle.core_plan_identities();
    data.capability_effect_closure      = bundle.capability_effect_closure();
    data.execution_guarantee            = bundle.execution_guarantee();
    data.executable_registry_identities = bundle.executable_registry_identities();
    data.declared_budget_requirements   = bundle.declared_budget_requirements();
    data.source_map                     = bundle.source_map();
    data.diagnostics                    = bundle.diagnostics();
    return data;
}

bool has_code(const ProgramAdmissionError& error, const std::string& code) {
    return std::any_of(error.diagnostics().begin(), error.diagnostics().end(),
                       [&](const neograph::program::Diagnostic& diagnostic) {
                           return diagnostic.code == code;
                       });
}

struct CatalogFixture {
    RegistrySnapshot                       snapshot;
    AdmissionProfile                       admission;
    PolicySnapshot                         authorization;
    ProgramStoreHandle  store   = std::make_shared<InMemoryProgramStore>();
    std::shared_ptr<EngineGenerationCache> engines = std::make_shared<EngineGenerationCache>();
    ProgramCatalog                         catalog;

    explicit CatalogFixture(RegistrySnapshot        value,
                            CatalogCapabilityBinder binder  = {},
                            std::size_t             workers = 1,
                            BudgetLimits            ceiling = {1000, 100, 100, 1, 1, 20, 1, 1, 1})
        : snapshot(std::move(value)),
          admission(profile(snapshot)),
          authorization(policy(admission, ceiling)),
          catalog(CatalogConfig{store, snapshot, engines, "catalog-test/v1", std::move(binder),
                                workers}) {}

    ProgramAdmission request() const {
        return ProgramAdmission{"tenant:catalog", admission, authorization, {}};
    }
};

}  // namespace

TEST(ProgramCatalogTest, AdmitsRecomputedBundleAndPublishesAtomicallyWithoutRunning) {
    factory_calls.store(0);
    node_calls.store(0);
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);

    const auto version = fixture.catalog.admit(bundle, fixture.request());

    EXPECT_EQ(factory_calls.load(), 1U);
    EXPECT_EQ(node_calls.load(), 0U);
    ASSERT_TRUE(fixture.store->get_bundle(bundle.id()).has_value());
    ASSERT_TRUE(fixture.store->get_version(version.id()).has_value());
    ASSERT_TRUE(fixture.catalog.find_version(version.id()).has_value());
    EXPECT_EQ(version.bundle_id(), bundle.id());
    EXPECT_EQ(version.core_materialization_receipt().plans, bundle.core_plan_identities());
}

TEST(ProgramCatalogTest, V3BundleThroughV2AdmissionReportsSchemaBoundary) {
    factory_calls.store(0);
    auto snapshot = registry();
    auto v3_document = document();
    v3_document["program_schema_version"] = PROGRAM_SCHEMA_VERSION_V3;
    ProgramCompiler compiler(snapshot, {"catalog-test/v3"});
    const auto bundle = compiler.compile(ProgramSource::from_cpp_builder(
        "test:catalog-v3", PROGRAM_SCHEMA_VERSION_V3, std::move(v3_document)));

    const auto admission = profile(snapshot, true, true, true, PROGRAM_SCHEMA_VERSION_V2);
    const auto authorization = policy(admission);
    ProgramCatalog catalog(CatalogConfig{
        std::make_shared<InMemoryProgramStore>(), snapshot,
        std::make_shared<EngineGenerationCache>(), "catalog-test/v3"});

    try {
        (void)catalog.admit(
            bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});
        FAIL() << "v3 bundle crossed a v2-only admission profile";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, "P_ADMIT_BINDING"));
        EXPECT_NE(std::find_if(error.diagnostics().begin(), error.diagnostics().end(),
                               [](const auto& diagnostic) {
                                   return diagnostic.code == "P_ADMIT_BINDING" &&
                                          diagnostic.primary.json_pointer ==
                                              "/program_schema_version";
                               }),
                  error.diagnostics().end());
    }
    EXPECT_EQ(factory_calls.load(), 0U);
}

TEST(ProgramCatalogTest, OwnerQualifiedStoreAndCatalogLookupsHideForeignPublicIds) {
    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());

    EXPECT_TRUE(fixture.store->get_version("tenant:catalog", version.id()).has_value());
    EXPECT_FALSE(fixture.store->get_version("tenant:other", version.id()).has_value());
    EXPECT_TRUE(fixture.store->get_bundle("tenant:catalog", bundle.id()).has_value());
    EXPECT_FALSE(fixture.store->get_bundle("tenant:other", bundle.id()).has_value());
    EXPECT_TRUE(fixture.catalog.find_version("tenant:catalog", version.id()).has_value());
    EXPECT_FALSE(fixture.catalog.find_version("tenant:other", version.id()).has_value());
}

TEST(ProgramCatalogTest, TrustedNativeRequiresMatchingAuthenticatedHostIdentity) {
    RegistrySnapshotBuilder registry_builder;
    auto                    native = manifest(ExecutableKind::Node, "catalog-node", '1');
    native.effect_mode             = EffectMode::TrustedNative;
    native.attestation_id          = "host:trusted";
    registry_builder.add_node(
        std::move(native),
        [](const std::string& name, const json&, const NodeContext&) {
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object());
    registry_builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                                 [](const json&, const json& incoming) { return json(incoming); });
    auto                    snapshot = std::move(registry_builder).build();
    AdmissionProfileBuilder profile_builder;
    profile_builder.id("trusted-catalog-profile")
        .semantic_version("1.0.0")
        .registry(snapshot)
        .mode(AdmissionMode::TrustedEmbedding)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::CppBuilder)
        .allow_effect_mode(EffectMode::Brokered)
        .allow_effect_mode(EffectMode::TrustedNative);
    for (const auto& identity : snapshot.identities())
        profile_builder.allow_executable(identity);
    const auto            trusted_profile = std::move(profile_builder).build();
    PolicySnapshotBuilder policy_builder;
    policy_builder.id("trusted-catalog-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(trusted_profile)
        .allow_capability(std::string(TRUSTED_NATIVE_CAPABILITY))
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    const auto trusted_policy = std::move(policy_builder).build();
    const auto bundle         = compile(snapshot);

    const auto try_admit = [&](std::string host_identity, std::string_view expected_code) {
        ProgramCatalog catalog(CatalogConfig{std::make_shared<InMemoryProgramStore>(),
                                             snapshot,
                                             std::make_shared<EngineGenerationCache>(),
                                             "catalog-test/v1",
                                             {},
                                             1,
                                             {},
                                             std::move(host_identity)});
        return [&] {
            try {
                (void)catalog.admit(
                    bundle,
                    ProgramAdmission{"tenant:catalog", trusted_profile, trusted_policy, {}});
                return false;
            } catch (const ProgramAdmissionError& error) {
                return has_code(error, std::string(expected_code));
            }
        }();
    };
    EXPECT_TRUE(try_admit({}, "P_ADMIT_HOST_IDENTITY"));
    EXPECT_TRUE(try_admit("host:other", "P_ADMIT_HOST_IDENTITY"));

    ProgramCatalog catalog(CatalogConfig{std::make_shared<InMemoryProgramStore>(),
                                         snapshot,
                                         std::make_shared<EngineGenerationCache>(),
                                         "catalog-test/v1",
                                         {},
                                         1,
                                         {},
                                         "host:trusted"});
    EXPECT_NO_THROW((void)catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", trusted_profile, trusted_policy, {}}));
}

TEST(ProgramCatalogTest, RejectsEveryCallerAssertedSemanticTamperBeforeFactory) {
    using Mutation = std::function<void(ProgramBundleData&)>;
    const std::vector<Mutation> mutations{
        [](ProgramBundleData& data) { data.canonical_program_hash = digest('a'); },
        [](ProgramBundleData& data) { data.compiler_build_id = "different-compiler"; },
        [](ProgramBundleData& data) { data.registry_snapshot_fingerprint = digest('b'); },
        [](ProgramBundleData& data) { data.orchestration_plan.plan["root"] = "other"; },
        [](ProgramBundleData& data) {
            data.sealed_core_definitions.front().definition["name"] = "other";
            data.sealed_core_definitions.front().definition_hash =
                sealed_core_definition_hash(data.sealed_core_definitions.front().definition);
        },
        [](ProgramBundleData& data) {
            data.core_plan_identities.front().compiled_plan_identity = digest('c');
        },
        [](ProgramBundleData& data) {
            data.executable_registry_identities.front().implementation_digest = digest('d');
        },
        [](ProgramBundleData& data) {
            data.capability_effect_closure.capabilities.push_back("invented-capability");
        },
        [](ProgramBundleData& data) {
            for (auto& budget : data.declared_budget_requirements) {
                if (budget.resource == "max_core_steps") budget.maximum = 19;
            }
        },
        [](ProgramBundleData& data) { data.execution_guarantee = ExecutionGuarantee::Recorded; },
    };

    for (const auto& mutate : mutations) {
        factory_calls.store(0);
        CatalogFixture fixture(registry());
        auto           data = copy_data(compile(fixture.snapshot));
        mutate(data);
        bool rejected = false;
        try {
            ProgramBundle tampered(std::move(data));
            (void)fixture.catalog.admit(tampered, fixture.request());
        } catch (const std::exception&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_EQ(factory_calls.load(), 0U);
    }
}

TEST(ProgramCatalogTest, ProfileAndPolicyDenialsOccurBeforeFactory) {
    const auto run_denial = [](bool allow_source, bool allow_node, bool allow_mode,
                               BudgetLimits ceiling) {
        factory_calls.store(0);
        auto       snapshot = registry();
        ProgramStoreHandle       store    = std::make_shared<InMemoryProgramStore>();
        const auto bundle   = compile(snapshot);
        bool       rejected = false;
        try {
            auto           denied_profile = profile(snapshot, allow_source, allow_node, allow_mode);
            auto           denied_policy  = policy(denied_profile, ceiling);
            ProgramCatalog catalog(CatalogConfig{
                store, snapshot, std::make_shared<EngineGenerationCache>(), "catalog-test/v1"});
            (void)catalog.admit(
                bundle, ProgramAdmission{"tenant:catalog", denied_profile, denied_policy, {}});
        } catch (const std::exception&) {
            rejected = true;
        }
        EXPECT_TRUE(rejected);
        EXPECT_EQ(factory_calls.load(), 0U);
        EXPECT_FALSE(store->get_bundle(bundle.id()).has_value());
    };

    run_denial(false, true, true, {1000, 100, 100, 1, 1, 20, 1, 1, 1});
    run_denial(true, false, true, {1000, 100, 100, 1, 1, 20, 1, 1, 1});
    run_denial(true, true, false, {1000, 100, 100, 1, 1, 20, 1, 1, 1});
    run_denial(true, true, true, {1000, 100, 100, 1, 1, 19, 1, 1, 1});
}

TEST(ProgramCatalogTest, BrokeredClosureAdmitsWhenPolicyAllows) {
    factory_calls.store(0);
    auto snapshot        = registry(false, {"catalog-capability"}, {"catalog-effect"});
    auto allowed_profile = profile(snapshot);
    auto allowed_policy  = policy(allowed_profile, {1000, 100, 100, 1, 1, 20, 1, 1, 1}, true, true);
    ProgramStoreHandle store           = std::make_shared<InMemoryProgramStore>();
    ProgramCatalog catalog(CatalogConfig{store, snapshot, std::make_shared<EngineGenerationCache>(),
                                         "catalog-test/v1"});
    const auto     bundle = compile(snapshot);

    const auto version = catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", allowed_profile, allowed_policy, {}});

    EXPECT_EQ(factory_calls.load(), 1U);
    EXPECT_TRUE(store->get_version(version.id()).has_value());
}

TEST(ProgramCatalogTest, DerivesAndEnforcesExecutableExecutionGuarantees) {
    factory_calls.store(0);
    const auto snapshot = registry(false, {}, {}, ExecutionGuarantee::Recorded);
    const auto bundle   = compile(snapshot);
    EXPECT_EQ(bundle.execution_guarantee(), ExecutionGuarantee::Recorded);

    CatalogFixture strict_fixture(snapshot);
    try {
        (void)strict_fixture.catalog.admit(bundle, strict_fixture.request());
        FAIL() << "strict profile admitted a recorded executable closure";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, "P_ADMIT_GUARANTEE"));
    }
    EXPECT_EQ(factory_calls.load(), 0U);

    const auto recorded_profile =
        profile(snapshot, true, true, true, PROGRAM_SCHEMA_VERSION_V1,
                ExecutionGuarantee::Recorded);
    const auto recorded_policy  = policy(recorded_profile, {1000, 100, 100, 1, 1, 20, 1, 1, 1},
                                         false, false, ExecutionGuarantee::Recorded);
    ProgramStoreHandle       store            = std::make_shared<InMemoryProgramStore>();
    ProgramCatalog catalog(CatalogConfig{store, snapshot, std::make_shared<EngineGenerationCache>(),
                                         "catalog-test/v1"});

    const auto version = catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", recorded_profile, recorded_policy, {}});
    EXPECT_EQ(version.execution_guarantee(), ExecutionGuarantee::Recorded);
    EXPECT_EQ(ProgramVersion::parse(version.serialize_canonical()).execution_guarantee(),
              ExecutionGuarantee::Recorded);

    auto forged                = copy_data(bundle);
    forged.execution_guarantee = ExecutionGuarantee::Strict;
    EXPECT_THROW((void)catalog.admit(
                     ProgramBundle(std::move(forged)),
                     ProgramAdmission{"tenant:catalog", recorded_profile, recorded_policy, {}}),
                 ProgramAdmissionError);
}

#if defined(NEOGRAPH_PROGRAM_TESTS_HAVE_QUICKJS)
TEST(ProgramCatalogTest, JavaScriptControlLowersGuaranteeBelowStrictCoreClosure) {
    const auto      snapshot = registry();
    const auto      source   = ProgramSource::from_javascript("catalog-control.js",
                                                              R"JS(
            export function define() {
                const graph = ng.graph("main");
                graph.channel("value", {reducer: "catalog-overwrite", initial: 0});
                graph.node("work", {type: "catalog-node"});
                graph.entry("work");
                graph.exit("work");
                return graph;
            }

            export function* main(input) {
                return yield ng.callCore("main", input);
            }
        )JS");
    ProgramCompiler compiler(snapshot, {"catalog-test/javascript-control/v1"});
    const auto      bundle = compiler.compile(source);
    EXPECT_EQ(bundle.execution_guarantee(), ExecutionGuarantee::Unmanaged);

    AdmissionProfileBuilder profile_builder;
    profile_builder.id("catalog-javascript-profile")
        .semantic_version("1.0.0")
        .registry(snapshot)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(LATEST_PROGRAM_SCHEMA_VERSION)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    for (const auto& identity : snapshot.identities())
        profile_builder.allow_executable(identity);
    const auto admission_profile = std::move(profile_builder).build();

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-javascript-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(admission_profile)
        .budget_ceiling({60000, 10000, 1000000, 4, 32, 100, 4, 4, 32})
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
    const auto authorization = std::move(policy_builder).build();

    ProgramStoreHandle           store = std::make_shared<InMemoryProgramStore>();
    ProgramCatalog catalog(CatalogConfig{store, snapshot, std::make_shared<EngineGenerationCache>(),
                                         "catalog-test/javascript-control/v1"});
    const auto     version = catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", admission_profile, authorization, {}});
    EXPECT_EQ(version.execution_guarantee(), ExecutionGuarantee::Unmanaged);
}
#endif

TEST(ProgramCatalogTest, ConfigDerivedClosureAttenuatesBrokeredExecutables) {
    factory_calls.store(0);
    provider_calls.store(0);
    tool_calls.store(0);
    binder_calls.store(0);
    requirement_resolver_calls.store(0);
    auto           snapshot = bound_registry();
    CatalogFixture fixture(snapshot, [](const std::vector<ExecutableIdentity>& requested) {
        ++binder_calls;
        return make_binding(requested, '8');
    });
    const auto     bundle        = compile_bound(snapshot);
    const auto     compile_calls = requirement_resolver_calls.load();

    const auto version = fixture.catalog.admit(bundle, fixture.request());

    EXPECT_EQ(binder_calls.load(), 1U);
    EXPECT_EQ(factory_calls.load(), 1U);
    EXPECT_GT(requirement_resolver_calls.load(), compile_calls);
    EXPECT_EQ(version.core_materialization_receipt().capability_bindings.size(), 2U);
    EXPECT_EQ(version.core_materialization_receipt().capability_bindings,
              ProgramVersion::parse(version.serialize_canonical())
                  .core_materialization_receipt()
                  .capability_bindings);
    EXPECT_EQ(bundle.input_contract().schema["required"], json::array({"task"}));
    EXPECT_EQ(bundle.output_contract().schema["required"], json::array({"answer"}));

    auto pinned = neograph::program::detail::CatalogRuntimeAccess::pin(fixture.catalog, version);
    RunConfig run;
    run.thread_id = "catalog-owned-binding";
    run.input     = json::object();
    (void)pinned->root->engine->run(run);
    EXPECT_EQ(provider_calls.load(), 0U);
    EXPECT_EQ(tool_calls.load(), 0U);
}

TEST(ProgramCatalogTest, NodeFactoriesReceiveOnlyTheirExactCapabilities) {
    const auto provider = manifest(ExecutableKind::Provider, "catalog-provider", '3');
    const auto tool = manifest(ExecutableKind::Tool, "catalog-tool", '4');
    RegistrySnapshotBuilder builder;
    builder.add_provider(provider, ProviderMetadata{json::object(), json::object()});
    builder.add_tool(tool, ToolMetadata{json::object(), json::object()});
    unsigned unprivileged_factories = 0;
    unsigned declared_factories = 0;
    unsigned trusted_factories = 0;
    builder.add_node(
        manifest(ExecutableKind::Node, "without-capabilities", 'a'),
        [&](const std::string& name, const json&, const NodeContext& context) {
            ++unprivileged_factories;
            EXPECT_FALSE(context.provider);
            EXPECT_TRUE(context.provider_name.empty());
            EXPECT_TRUE(context.tools.empty());
            EXPECT_TRUE(context.tool_definitions.empty());
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object());
    builder.add_node(
        manifest(ExecutableKind::Node, "with-capabilities", 'b'),
        [&](const std::string& name, const json&, const NodeContext& context) {
            ++declared_factories;
            EXPECT_FALSE(context.provider);
            EXPECT_EQ(context.provider_name, "catalog-provider");
            EXPECT_TRUE(context.tools.empty());
            EXPECT_EQ(context.tool_definitions.size(), 1U);
            if (!context.tool_definitions.empty())
                EXPECT_EQ(context.tool_definitions.front().name, "catalog-tool");
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object(),
        [provider_id = provider.identity, tool_id = tool.identity](const json&) {
            return std::vector<ExecutableIdentity>{provider_id, tool_id};
        });
    auto trusted = manifest(ExecutableKind::Node, "trusted-capabilities", 'c');
    trusted.effect_mode = EffectMode::TrustedNative;
    builder.add_node(
        std::move(trusted),
        [&](const std::string& name, const json&, const NodeContext& context) {
            ++trusted_factories;
            EXPECT_TRUE(context.provider);
            EXPECT_EQ(context.tools.size(), 1U);
            if (!context.tools.empty())
                EXPECT_EQ(context.tools.view().front()->get_name(), "catalog-tool");
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object(),
        [provider_id = provider.identity, tool_id = tool.identity](const json&) {
            return std::vector<ExecutableIdentity>{provider_id, tool_id};
        });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                        [](const json&, const json& incoming) { return json(incoming); });
    auto snapshot = std::move(builder).build();
    auto definition = document()["root"]["definition"];
    definition["nodes"] = json{{"a", json{{"type", "without-capabilities"}}},
                                {"b", json{{"type", "with-capabilities"}}},
                                {"c", json{{"type", "trusted-capabilities"}}}};
    definition["edges"] = json::array({
        json{{"from", "__start__"}, {"to", "a"}},
        json{{"from", "a"}, {"to", "b"}},
        json{{"from", "b"}, {"to", "c"}},
        json{{"from", "c"}, {"to", "__end__"}}});
    NodeContext context;
    context.provider = std::make_shared<CatalogProvider>();
    std::vector<std::unique_ptr<neograph::Tool>> owned_tools;
    owned_tools.push_back(std::make_unique<CatalogTool>());
    context.tools = neograph::ToolSet(std::move(owned_tools));
    auto topology = neograph::program::detail::RegistrySnapshotAccess::parse_local(
        snapshot, definition);
    (void)neograph::program::detail::RegistrySnapshotAccess::link_local(
        snapshot, std::move(topology), context);
    EXPECT_EQ(unprivileged_factories, 1U);
    EXPECT_EQ(declared_factories, 1U);
    EXPECT_EQ(trusted_factories, 1U);
}

TEST(ProgramCatalogTest, FixedBrokeredCoreNodesDispatchOnlyThroughRunGate) {
    provider_calls.store(0);
    tool_calls.store(0);
    const auto provider = manifest(ExecutableKind::Provider, "catalog-provider", '3');
    const auto tool = manifest(ExecutableKind::Tool, "catalog-tool", '4');
    RegistrySnapshotBuilder builder;
    builder.add_provider(provider, ProviderMetadata{json::object(), json::object()});
    builder.add_tool(tool, ToolMetadata{json::object(), json::object()});
    builder.add_core_llm_call(
        manifest(ExecutableKind::Node, "llm_call", 'c'),
        [provider_id = provider.identity, tool_id = tool.identity](const json&) {
            return std::vector<ExecutableIdentity>{provider_id, tool_id};
        });
    builder.add_core_tool_dispatch(
        manifest(ExecutableKind::Node, "tool_dispatch", 'd'),
        [tool_id = tool.identity](const json&) {
            return std::vector<ExecutableIdentity>{tool_id};
        });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                        [](const json&, const json& incoming) { return json(incoming); });
    auto snapshot = std::move(builder).build();
    auto definition = document()["root"]["definition"];
    definition["channels"] = json{{"messages", json{{"reducer", "catalog-overwrite"},
                                                      {"initial", json::array()}}}};
    definition["nodes"] = json{{"llm", json{{"type", "llm_call"}}},
                                {"tools", json{{"type", "tool_dispatch"}}}};
    definition["edges"] = json::array({
        json{{"from", "__start__"}, {"to", "llm"}},
        json{{"from", "llm"}, {"to", "tools"}},
        json{{"from", "tools"}, {"to", "__end__"}}});
    NodeContext context;
    auto model = std::make_shared<CatalogToolCallingProvider>();
    context.provider = model;
    context.model = "catalog-model";
    std::vector<std::unique_ptr<neograph::Tool>> owned_tools;
    owned_tools.push_back(std::make_unique<CatalogTool>());
    owned_tools.push_back(std::make_unique<CatalogTool>("out-of-scope"));
    context.tools = neograph::ToolSet(std::move(owned_tools));
    auto topology = neograph::program::detail::RegistrySnapshotAccess::parse_local(
        snapshot, definition);
    auto compiled = neograph::program::detail::RegistrySnapshotAccess::link_local(
        snapshot, std::move(topology), context);
    EngineResources engine_resources;
    engine_resources.registry =
        neograph::program::detail::RegistrySnapshotAccess::runtime_registry(snapshot);
    auto engine = GraphEngine::link(std::move(compiled), EngineConfig{},
                                    std::move(engine_resources));

    auto run = [&](std::string thread_id, bool allow) {
        RunConfig config;
        config.thread_id = std::move(thread_id);
        config.input = {{"messages", json::array({
            {{"role", "user"}, {"content", "Inspect the catalog with the declared tool."}}})}};
        RunResources resources;
        resources.tool_gate = [allow](neograph::ToolCall, neograph::ToolGateContext)
            -> asio::awaitable<neograph::ToolDecision> {
            co_return allow ? neograph::ToolDecision::allow()
                            : neograph::ToolDecision::deny("grant required");
        };
        resources.tool_execution_controller =
            std::make_shared<neograph::ToolExecutionController>();
        return neograph::async::run_sync(engine->run_stream_async(
            std::move(config), {}, {}, std::move(resources)));
    };
    EXPECT_EQ(run("brokered-denied", false).status(), RunStatus::Completed);
    EXPECT_EQ(tool_calls.load(), 0U);
    const auto allowed = run("brokered-allowed", true);
    EXPECT_EQ(allowed.status(), RunStatus::Completed);
#if NEOGRAPH_BUILD_THREADS
    // The synchronous tool runs on the bounded blocking pool.
    const unsigned allowed_calls = 1;
#else
    // A build without threads has no pool for a synchronous tool: the allowed call is refused before the tool runs,
    // and the model reads a failed call whose effect is not uncertain.
    const unsigned allowed_calls = 0;
    std::vector<neograph::ChatMessage> results;
    for (const auto& item : allowed.channel_raw("messages")) {
        neograph::ChatMessage message;
        from_json(item, message);
        if (message.role == "tool") results.push_back(std::move(message));
    }
    ASSERT_EQ(results.size(), 1U);
    EXPECT_EQ(results[0].tool_status, "failed");
    EXPECT_FALSE(results[0].tool_effect_uncertain);
    const auto content = json::parse(results[0].content);
    EXPECT_EQ(content.value("error", ""), std::string(neograph::SynchronousToolUnavailable().what()));
#endif
    EXPECT_EQ(tool_calls.load(), allowed_calls);
    model->request_tool("out-of-scope");
    EXPECT_EQ(run("brokered-out-of-scope", true).status(), RunStatus::Completed);
    EXPECT_EQ(tool_calls.load(), allowed_calls);
    EXPECT_EQ(provider_calls.load(), 3U);
}

TEST(ProgramCatalogTest, PolicyDenialSkipsCapabilityBinder) {
    factory_calls.store(0);
    binder_calls.store(0);
    auto           snapshot       = bound_registry();
    const auto     bundle         = compile_bound(snapshot);
    auto           denied_profile = profile(snapshot, true, false, true);
    auto           denied_policy  = policy(denied_profile);
    ProgramCatalog catalog(CatalogConfig{std::make_shared<InMemoryProgramStore>(), snapshot,
                                         std::make_shared<EngineGenerationCache>(),
                                         "catalog-test/v1",
                                         [](const std::vector<ExecutableIdentity>& requested) {
                                             ++binder_calls;
                                             return make_binding(requested, '9');
                                         }});

    EXPECT_THROW((void)catalog.admit(
                     bundle, ProgramAdmission{"tenant:catalog", denied_profile, denied_policy, {}}),
                 ProgramAdmissionError);
    EXPECT_EQ(binder_calls.load(), 0U);
    EXPECT_EQ(factory_calls.load(), 0U);
}

TEST(ProgramCatalogTest, InvalidBindingReceiptsRejectBeforeFactory) {
    factory_calls.store(0);
    binder_calls.store(0);
    auto           snapshot = bound_registry();
    CatalogFixture fixture(snapshot, [](const std::vector<ExecutableIdentity>& requested) {
        ++binder_calls;
        auto binding = make_binding(requested, 'a');
        binding.receipts.pop_back();
        return binding;
    });
    const auto     bundle = compile_bound(snapshot);

    try {
        (void)fixture.catalog.admit(bundle, fixture.request());
        FAIL() << "incomplete capability binding was admitted";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, "P_BINDING_COVERAGE"));
    }
    EXPECT_EQ(binder_calls.load(), 1U);
    EXPECT_EQ(factory_calls.load(), 0U);
}

TEST(ProgramCatalogTest, ExtraDuplicateAndNonShaReceiptsRejectBeforeFactory) {
    using Mutator = std::function<void(CatalogCapabilityBinding&)>;
    const std::vector<Mutator> mutations{
        [](CatalogCapabilityBinding& binding) {
            binding.receipts.push_back(CapabilityBindingReceipt{
                ExecutableIdentity{ExecutableKind::Tool, "extra-tool", "1.0.0", digest('1')},
                digest('2')});
        },
        [](CatalogCapabilityBinding& binding) {
            binding.receipts.push_back(binding.receipts.front());
        },
        [](CatalogCapabilityBinding& binding) {
            binding.receipts.front().binding_identity = "route:not-sha256";
        },
        [](CatalogCapabilityBinding& binding) {
            binding.receipts.front().executable.implementation_digest = "implementation:not-sha";
        },
        [](CatalogCapabilityBinding& binding) {
            std::vector<std::unique_ptr<neograph::Tool>> tools;
            tools.push_back(std::make_unique<CatalogTool>("wrong-tool"));
            binding.tools = neograph::ToolSet(std::move(tools));
        },
        [](CatalogCapabilityBinding& binding) {
            binding.node_context.provider = std::make_shared<CatalogProvider>("wrong-provider");
        }};

    for (const auto& mutate : mutations) {
        factory_calls.store(0);
        auto           snapshot      = bound_registry();
        auto           admission     = profile(snapshot);
        auto           authorization = policy(admission);
        ProgramCatalog catalog(
            CatalogConfig{std::make_shared<InMemoryProgramStore>(), snapshot,
                          std::make_shared<EngineGenerationCache>(), "catalog-test/v1",
                          [mutate](const std::vector<ExecutableIdentity>& requested) {
                              auto binding = make_binding(requested, 'a');
                              mutate(binding);
                              return binding;
                          }});
        const auto bundle = compile_bound(snapshot);

        EXPECT_THROW((void)catalog.admit(
                         bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}}),
                     ProgramAdmissionError);
        EXPECT_EQ(factory_calls.load(), 0U);
    }
}

TEST(ProgramCatalogTest, BindingReceiptRouteChangesVersionAndEngineGeneration) {
    factory_calls.store(0);
    auto           snapshot      = bound_registry();
    ProgramStoreHandle           store         = std::make_shared<InMemoryProgramStore>();
    auto           engines       = std::make_shared<EngineGenerationCache>();
    auto           admission     = profile(snapshot);
    auto           authorization = policy(admission);
    const auto     bundle        = compile_bound(snapshot);
    ProgramCatalog first(CatalogConfig{store, snapshot, engines, "catalog-test/v1",
                                       [](const std::vector<ExecutableIdentity>& requested) {
                                           return make_binding(requested, 'b');
                                       }});
    ProgramCatalog second(CatalogConfig{store, snapshot, engines, "catalog-test/v1",
                                        [](const std::vector<ExecutableIdentity>& requested) {
                                            return make_binding(requested, 'c');
                                        }});

    const auto first_version =
        first.admit(bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});
    const auto second_version =
        second.admit(bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});

    EXPECT_NE(first_version.id(), second_version.id());
    EXPECT_NE(capability_binding_receipt_root(
                  first_version.core_materialization_receipt().capability_bindings),
              capability_binding_receipt_root(
                  second_version.core_materialization_receipt().capability_bindings));
    const auto first_materialized =
        neograph::program::detail::CatalogRuntimeAccess::pin(first, first_version);
    const auto second_materialized =
        neograph::program::detail::CatalogRuntimeAccess::pin(second, second_version);
    EXPECT_NE(first_materialized->root.get(), second_materialized->root.get());
    EXPECT_EQ(factory_calls.load(), 2U);
}

TEST(ProgramCatalogTest, WorkerCountSeparatesOtherwiseIdenticalEngineGenerations) {
#if !NEOGRAPH_BUILD_THREADS
    GTEST_SKIP() << "a worker count above one needs OS threads, and this build has one thread";
#endif
    factory_calls.store(0);
    auto       snapshot      = bound_registry();
    ProgramStoreHandle       store         = std::make_shared<InMemoryProgramStore>();
    auto       engines       = std::make_shared<EngineGenerationCache>();
    auto       admission     = profile(snapshot);
    auto       authorization = policy(admission, BudgetLimits{1000, 100, 100, 4, 1, 20, 1, 1, 1});
    const auto bundle        = compile_bound(snapshot, 4);
    const auto binder        = [](const std::vector<ExecutableIdentity>& requested) {
        return make_binding(requested, '6');
    };
    ProgramCatalog serial(CatalogConfig{store, snapshot, engines, "catalog-test/v1", binder, 1});
    ProgramCatalog parallel(CatalogConfig{store, snapshot, engines, "catalog-test/v1", binder, 4});

    const auto serial_version =
        serial.admit(bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});
    const auto parallel_version =
        parallel.admit(bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});

    EXPECT_EQ(serial_version.id(), parallel_version.id());
    const auto serial_materialized =
        neograph::program::detail::CatalogRuntimeAccess::pin(serial, serial_version);
    const auto parallel_materialized =
        neograph::program::detail::CatalogRuntimeAccess::pin(parallel, parallel_version);
    EXPECT_NE(serial_materialized->root.get(), parallel_materialized->root.get());
    EXPECT_EQ(factory_calls.load(), 2U);
}

TEST(ProgramCatalogTest, ResolveVersionIsOwnerScopedAndRebindsExactStoredReceipt) {
    auto           snapshot         = bound_registry();
    ProgramStoreHandle           store            = std::make_shared<InMemoryProgramStore>();
    auto           original_engines = std::make_shared<EngineGenerationCache>();
    auto           admission        = profile(snapshot);
    auto           authorization    = policy(admission);
    const auto     bundle           = compile_bound(snapshot);
    ProgramCatalog original(CatalogConfig{store, snapshot, original_engines, "catalog-test/v1",
                                          [](const std::vector<ExecutableIdentity>& requested) {
                                              return make_binding(requested, 'd');
                                          }});
    const auto     stored =
        original.admit(bundle, ProgramAdmission{"tenant:catalog", admission, authorization, {}});

    factory_calls.store(0);
    binder_calls.store(0);
    ProgramCatalog recovered(
        CatalogConfig{store, snapshot, std::make_shared<EngineGenerationCache>(), "catalog-test/v1",
                      [](const std::vector<ExecutableIdentity>& requested) {
                          ++binder_calls;
                          return make_binding(requested, 'd');
                      }});
    EXPECT_FALSE(recovered.resolve_version("tenant:other", stored.id()).has_value());
    EXPECT_EQ(binder_calls.load(), 0U);

    const auto resolved = recovered.resolve_version("tenant:catalog", stored.id());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->serialize_canonical(), stored.serialize_canonical());
    EXPECT_EQ(binder_calls.load(), 1U);
    EXPECT_EQ(factory_calls.load(), 1U);

    std::vector<ExecutableIdentity> requested;
    for (const auto& receipt : stored.core_materialization_receipt().capability_bindings)
        requested.push_back(receipt.executable);
    const auto factories_before = factory_calls.load();
    try {
        (void)recovered.resolve_version_with_binding("tenant:catalog", stored.id(),
                                                     make_binding(requested, 'e'));
        FAIL() << "recorded binding with a different receipt was accepted";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, "P_RESOLVE_BINDING"));
    }
    EXPECT_EQ(factory_calls.load(), factories_before);
}

namespace {

struct SeenContext {
    std::string name;
    bool        provider;
    std::string provider_name;
    std::size_t tools;
    std::vector<std::string> tool_definitions;
};

std::vector<ExecutableIdentity> mixed_requirements() {
    return {manifest(ExecutableKind::Provider, "catalog-provider", '3').identity,
            manifest(ExecutableKind::Tool, "catalog-tool", '4').identity};
}

// Include unused capabilities so recovery must retain the exact sealed requirements,
// not expand them to everything allowed by the registry/profile.
RegistrySnapshot mixed_registry(std::vector<SeenContext>& seen) {
    RegistrySnapshotBuilder builder;
    const auto provider = manifest(ExecutableKind::Provider, "catalog-provider", '3');
    const auto tool     = manifest(ExecutableKind::Tool, "catalog-tool", '4');
    builder.add_provider(provider, ProviderMetadata{json::object(), json::object()});
    builder.add_tool(tool, ToolMetadata{json::object(), json::object()});
    builder.add_provider(manifest(ExecutableKind::Provider, "unused-provider", 'e'),
                         ProviderMetadata{json::object(), json::object()});
    builder.add_tool(manifest(ExecutableKind::Tool, "unused-tool", 'f'),
                     ToolMetadata{json::object(), json::object()});
    const auto record = [&seen](const std::string& name, const NodeContext& context) {
        SeenContext entry{name, static_cast<bool>(context.provider), context.provider_name,
                          context.tools.size(), {}};
        for (const auto& definition : context.tool_definitions)
            entry.tool_definitions.push_back(definition.name);
        seen.push_back(std::move(entry));
    };
    builder.add_node(
        manifest(ExecutableKind::Node, "plain-node", 'a'),
        [record](const std::string& name, const json&, const NodeContext& context) {
            record(name, context);
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object());
    builder.add_node(
        manifest(ExecutableKind::Node, "declared-node", 'b'),
        [record](const std::string& name, const json&, const NodeContext& context) {
            record(name, context);
            return std::make_unique<CatalogNode>(name);
        },
        json{{"type", "object"}}, json::object(),
        [provider = provider.identity, tool = tool.identity](const json& config) {
            std::vector<ExecutableIdentity> result;
            if (config.value("provider", std::string{}) == provider.name)
                result.push_back(provider);
            if (config.value("tool_ids", json::array()) == json::array({tool.name}))
                result.push_back(tool);
            return result;
        });
    builder.add_reducer(manifest(ExecutableKind::Reducer, "catalog-overwrite", '2'),
                        [](const json&, const json& incoming) { return json(incoming); });
    return std::move(builder).build();
}

ProgramBundle compile_mixed(const RegistrySnapshot& snapshot) {
    auto source = document();
    auto definition = source["root"]["definition"];
    definition["nodes"] = json{
        {"plain", json{{"type", "plain-node"}}},
        {"declared", json{{"type", "declared-node"},
                          {"provider", "catalog-provider"},
                          {"tool_ids", json::array({"catalog-tool"})}}}};
    definition["edges"] = json::array({json{{"from", "__start__"}, {"to", "plain"}},
                                       json{{"from", "plain"}, {"to", "declared"}},
                                       json{{"from", "declared"}, {"to", "__end__"}}});
    ProgramCompiler compiler(snapshot, {"catalog-test/v1"});
    return compiler.compile(ProgramSource::from_cpp_builder("test:catalog-mixed", 1, source));
}

void expect_attenuated(const std::vector<SeenContext>& seen, std::size_t first) {
    ASSERT_EQ(seen.size(), first + 2);
    // Materialization order is not part of the contract; each named node must occur once.
    const SeenContext* plain    = nullptr;
    const SeenContext* declared = nullptr;
    for (std::size_t index = first; index < seen.size(); ++index) {
        if (seen[index].name == "plain") {
            ASSERT_EQ(plain, nullptr);
            plain = &seen[index];
        } else {
            ASSERT_EQ(seen[index].name, "declared");
            ASSERT_EQ(declared, nullptr);
            declared = &seen[index];
        }
    }
    ASSERT_NE(plain, nullptr);
    ASSERT_NE(declared, nullptr);
    EXPECT_FALSE(plain->provider);
    EXPECT_TRUE(plain->provider_name.empty());
    EXPECT_EQ(plain->tools, 0U);
    EXPECT_TRUE(plain->tool_definitions.empty());
    EXPECT_FALSE(declared->provider);  // Brokered nodes never hold the raw Provider.
    EXPECT_EQ(declared->provider_name, "catalog-provider");
    EXPECT_EQ(declared->tools, 0U);
    EXPECT_EQ(declared->tool_definitions, std::vector<std::string>{"catalog-tool"});
}

using MixedStoreOpener = std::function<std::shared_ptr<ProgramStore>()>;

void cold_mixed_recovery(const MixedStoreOpener& open_store) {
    std::vector<SeenContext> seen;
    std::vector<std::vector<ExecutableIdentity>> requests;
    std::vector<std::weak_ptr<neograph::Provider>> providers;
    const auto binder = [&](const std::vector<ExecutableIdentity>& requested) {
        requests.push_back(requested);
        auto binding = make_binding(requested, 'd');
        providers.push_back(binding.node_context.provider);
        return binding;
    };
    const auto stored = [&] {
        const auto snapshot = mixed_registry(seen);
        ProgramStoreHandle store = open_store();
        auto engines = std::make_shared<EngineGenerationCache>();
        const auto bundle = compile_mixed(snapshot);
        ProgramVersion version = [&] {
            const auto admission = profile(snapshot);
            ProgramCatalog original(
                CatalogConfig{store, snapshot, engines, "catalog-test/v1", binder});
            return original.admit(
                bundle, ProgramAdmission{"tenant:catalog", admission, policy(admission), {}});
        }();
        EXPECT_EQ(seen.size(), 2U);
        expect_attenuated(seen, 0);
        EXPECT_EQ(requests, (std::vector<std::vector<ExecutableIdentity>>{mixed_requirements()}));
        std::vector<CapabilityBindingReceipt> receipts;
        for (const auto& identity : mixed_requirements())
            receipts.push_back({identity, digest('d')});
        EXPECT_EQ(version.core_materialization_receipt().capability_bindings, receipts);
        const auto persisted = store->get_version("tenant:catalog", version.id());
        EXPECT_TRUE(persisted.has_value());
        if (persisted)
            EXPECT_EQ(persisted->serialize_canonical(), version.serialize_canonical());
        const auto persisted_bundle = store->get_bundle("tenant:catalog", bundle.id());
        EXPECT_TRUE(persisted_bundle.has_value());
        if (persisted_bundle)
            EXPECT_EQ(persisted_bundle->serialize_canonical(), bundle.serialize_canonical());

        // A fresh catalog with the same cache is deliberately not cold recovery.
        {
            ProgramCatalog warm(
                CatalogConfig{store, snapshot, engines, "catalog-test/v1", binder});
            const auto resolved = warm.resolve_version("tenant:catalog", version.id());
            EXPECT_TRUE(resolved.has_value());
            EXPECT_EQ(seen.size(), 2U) << "engine-cache hit must not invoke factories";
            EXPECT_EQ(requests.size(), 2U);
        }
        return version;
    }();
    // Original catalogs, registry, cache and live bindings are gone; SQLite also reopens its store.
    ASSERT_EQ(providers.size(), 2U);
    for (const auto& provider : providers) EXPECT_TRUE(provider.expired());
    const auto snapshot = mixed_registry(seen);
    ProgramStoreHandle store = open_store();
    ProgramCatalog recovered(CatalogConfig{store, snapshot,
        std::make_shared<EngineGenerationCache>(), "catalog-test/v1", binder});
    EXPECT_FALSE(recovered.resolve_version("tenant:other", stored.id()).has_value());
    EXPECT_EQ(requests.size(), 2U);
    const auto resolved = recovered.resolve_version("tenant:catalog", stored.id());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->serialize_canonical(), stored.serialize_canonical());
    EXPECT_EQ(resolved->core_materialization_receipt(), stored.core_materialization_receipt());
    ASSERT_EQ(seen.size(), 4U) << "cold recovery must invoke both factories exactly once again";
    expect_attenuated(seen, 2);
    ASSERT_EQ(requests.size(), 3U);
    for (const auto& request : requests) EXPECT_EQ(request, mixed_requirements());

    // Resolving the already recovered materialization must not call the binder/factories again.
    EXPECT_TRUE(recovered.resolve_version("tenant:catalog", stored.id()).has_value());
    EXPECT_EQ(seen.size(), 4U);
    EXPECT_EQ(requests.size(), 3U);
}

void rejected_mixed_recovery(const MixedStoreOpener& open_store, bool wrong_provider) {
    std::vector<SeenContext> seen;
    std::vector<std::vector<ExecutableIdentity>> requests;
    const auto right = [&](const std::vector<ExecutableIdentity>& requested) {
        requests.push_back(requested);
        return make_binding(requested, 'd');
    };
    const auto stored = [&] {
        const auto snapshot = mixed_registry(seen);
        const auto admission = profile(snapshot);
        ProgramCatalog original(CatalogConfig{open_store(), snapshot,
            std::make_shared<EngineGenerationCache>(), "catalog-test/v1", right});
        return original.admit(compile_mixed(snapshot),
            ProgramAdmission{"tenant:catalog", admission, policy(admission), {}});
    }();
    ASSERT_EQ(seen.size(), 2U);
    expect_attenuated(seen, 0);
    ASSERT_EQ(requests.size(), 1U);
    EXPECT_EQ(requests.front(), mixed_requirements());

    const auto snapshot = mixed_registry(seen);
    ProgramStoreHandle store = open_store();
    auto engines = std::make_shared<EngineGenerationCache>();
    ProgramCatalog recovered(CatalogConfig{store, snapshot, engines, "catalog-test/v1",
        [&](const std::vector<ExecutableIdentity>& requested) {
            requests.push_back(requested);
            auto binding = make_binding(requested, wrong_provider ? 'd' : 'e');
            if (wrong_provider)
                binding.node_context.provider =
                    std::make_shared<CatalogProvider>("unused-provider");
            return binding;
        }});
    try {
        (void)recovered.resolve_version("tenant:catalog", stored.id());
        FAIL() << "cold recovery accepted a different Provider or binding receipt";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, wrong_provider ? "P_BINDING_PROVIDER" : "P_RESOLVE_BINDING"));
    }
    EXPECT_EQ(seen.size(), 2U) << "invalid recovery must fail before any factory invocation";
    ASSERT_EQ(requests.size(), 2U);
    EXPECT_EQ(requests.back(), mixed_requirements());
    EXPECT_FALSE(recovered.find_version(stored.id()).has_value());
    const auto persisted = store->get_version("tenant:catalog", stored.id());
    ASSERT_TRUE(persisted.has_value());
    EXPECT_EQ(persisted->serialize_canonical(), stored.serialize_canonical());

    // Reuse the failed recovery's cache to detect publication/cache poisoning.
    ProgramCatalog retry(CatalogConfig{store, snapshot, engines, "catalog-test/v1", right});
    const auto resolved = retry.resolve_version("tenant:catalog", stored.id());
    ASSERT_TRUE(resolved.has_value());
    EXPECT_EQ(resolved->serialize_canonical(), stored.serialize_canonical());
    ASSERT_EQ(seen.size(), 4U);
    expect_attenuated(seen, 2);
    ASSERT_EQ(requests.size(), 3U);
    EXPECT_EQ(requests.back(), mixed_requirements());
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
class MixedRecoveryDatabase {
public:
    MixedRecoveryDatabase() {
        static std::atomic<unsigned> sequence{0};
        do {
            directory_ = std::filesystem::temp_directory_path() /
                ("neograph-mixed-recovery-" + std::to_string(sequence.fetch_add(1)));
        } while (!std::filesystem::create_directory(directory_));
    }
    ~MixedRecoveryDatabase() {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
        EXPECT_FALSE(error) << error.message();
    }
    std::shared_ptr<ProgramStore> open() const {
        return std::make_shared<SQLiteProgramStore>((directory_ / "catalog.db").string());
    }
private:
    std::filesystem::path directory_;
};
#endif

}  // namespace

TEST(ProgramCatalogTest, ColdRecoveryKeepsPerNodeCapabilityAttenuation) {
    ProgramStoreHandle store = std::make_shared<InMemoryProgramStore>();
    cold_mixed_recovery([&] { return store; });
}

TEST(ProgramCatalogTest, RecoveredBindingWithWrongProviderFailsClosed) {
    ProgramStoreHandle store = std::make_shared<InMemoryProgramStore>();
    rejected_mixed_recovery([&] { return store; }, true);
}

TEST(ProgramCatalogTest, RecoveredBindingWithWrongReceiptFailsClosed) {
    ProgramStoreHandle store = std::make_shared<InMemoryProgramStore>();
    rejected_mixed_recovery([&] { return store; }, false);
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
TEST(ProgramCatalogTest, SQLiteColdRecoveryKeepsPerNodeCapabilityAttenuation) {
    MixedRecoveryDatabase database;
    cold_mixed_recovery([&] { return database.open(); });
}

TEST(ProgramCatalogTest, SQLiteRecoveredBindingWithWrongProviderFailsClosed) {
    MixedRecoveryDatabase database;
    rejected_mixed_recovery([&] { return database.open(); }, true);
}

TEST(ProgramCatalogTest, SQLiteRecoveredBindingWithWrongReceiptFailsClosed) {
    MixedRecoveryDatabase database;
    rejected_mixed_recovery([&] { return database.open(); }, false);
}
#endif

TEST(ProgramCatalogTest, PositiveFiniteConcurrencyAboveOneIsAdmitted) {
#if !NEOGRAPH_BUILD_THREADS
    GTEST_SKIP() << "a worker count above one needs OS threads, and this build has one thread";
#endif
    factory_calls.store(0);
    auto           snapshot = bound_registry();
    CatalogFixture fixture(
        snapshot,
        [](const std::vector<ExecutableIdentity>& requested) {
            return make_binding(requested, 'f');
        },
        4, BudgetLimits{1000, 100, 100, 4, 1, 20, 1, 1, 1});
    const auto bundle = compile_bound(snapshot, 4);

    const auto version = fixture.catalog.admit(bundle, fixture.request());

    EXPECT_FALSE(version.id().empty());
    EXPECT_EQ(factory_calls.load(), 1U);
}

TEST(ProgramCatalogTest, FactoryFailurePublishesNeitherVersionNorBundle) {
    factory_calls.store(0);
    CatalogFixture fixture(registry(true));
    const auto     bundle = compile(fixture.snapshot);

    try {
        (void)fixture.catalog.admit(bundle, fixture.request());
        FAIL() << "factory failure was admitted";
    } catch (const ProgramAdmissionError& error) {
        EXPECT_TRUE(has_code(error, "P_MATERIALIZE_FACTORY"));
    }
    EXPECT_EQ(factory_calls.load(), 1U);
    EXPECT_FALSE(fixture.store->get_bundle(bundle.id()).has_value());
}

TEST(ProgramCatalogTest, EquivalentAdmissionIsIdempotent) {
    factory_calls.store(0);
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);

    const auto first  = fixture.catalog.admit(bundle, fixture.request());
    const auto second = fixture.catalog.admit(ProgramBundle::parse(bundle.serialize_canonical()),
                                              fixture.request());

    EXPECT_EQ(first.id(), second.id());
    EXPECT_EQ(first.serialize_canonical(), second.serialize_canonical());
    EXPECT_EQ(factory_calls.load(), 1U);
}

TEST(ProgramCatalogTest, CallerFabricatedVersionCannotBePinned) {
    CatalogFixture        fixture(registry());
    const auto            bundle   = compile(fixture.snapshot);
    const auto            admitted = fixture.catalog.admit(bundle, fixture.request());
    PolicySnapshotBuilder policy_builder;
    policy_builder.id("fabricated-policy")
        .semantic_version("1.0.0")
        .owner_scope("tenant:fabricated")
        .admission_profile(admitted.admission_profile())
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    auto           fabricated_policy = std::move(policy_builder).build();
    auto           fabricated_data   = ProgramVersionData{admitted.bundle_id(),
                                              admitted.admission_profile(),
                                              fabricated_policy,
                                              admitted.dependency_receipts(),
                                              fabricated_policy.owner_scope(),
                                              admitted.core_materialization_receipt()};
    ProgramVersion fabricated(std::move(fabricated_data));

    EXPECT_THROW(
        (void)neograph::program::detail::CatalogRuntimeAccess::pin(fixture.catalog, fabricated),
        ProgramDiagnosticError);
}

TEST(ProgramCatalogTest, ActivationCompareAndSwapAndRetentionAreOwnerScoped) {
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);
    const auto     first  = fixture.catalog.admit(bundle, fixture.request());

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-policy-next")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    const auto next_policy = std::move(policy_builder).build();
    const auto second      = fixture.catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", fixture.admission, next_policy, {}});

    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", first.id(), 0),
              ProgramActivationResult::Activated);
    const auto activation = fixture.catalog.activation("tenant:catalog");
    ASSERT_TRUE(activation.has_value());
    EXPECT_EQ(activation->generation(), 1U);
    EXPECT_EQ(activation->active_version_id(), first.id());

    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", second.id(), 0),
              ProgramActivationResult::Conflict);
    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", second.id(), 1),
              ProgramActivationResult::Activated);
    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", second.id(), 2),
              ProgramActivationResult::AlreadyPresent);

    const auto report = fixture.catalog.collect_retention("tenant:catalog", {});
    const std::vector<ProgramRetentionReference> expected_references{
        {second.id(), "active_pointer"}};
    EXPECT_EQ(report.references, expected_references);
    EXPECT_FALSE(fixture.store->get_version(first.id()).has_value());
    EXPECT_TRUE(fixture.store->get_version(second.id()).has_value());
    EXPECT_TRUE(fixture.store->get_bundle(bundle.id()).has_value());
}

TEST(ProgramCatalogTest, RollbackIsAnOwnerScopedActivationCasAndChecksPolicyIdentity) {
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);
    const auto     first  = fixture.catalog.admit(bundle, fixture.request());

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-policy-rollback")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    const auto second_policy = std::move(policy_builder).build();
    const auto second        = fixture.catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", fixture.admission, second_policy, {}});

    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", first.id(), 0),
              ProgramActivationResult::Activated);
    EXPECT_EQ(fixture.catalog.activate("tenant:catalog", second.id(), 1),
              ProgramActivationResult::Activated);
    EXPECT_EQ(fixture.catalog.rollback("tenant:catalog", first.id(), 1),
              ProgramActivationResult::Conflict);
    EXPECT_EQ(fixture.catalog.rollback("tenant:catalog", first.id(), 2),
              ProgramActivationResult::Activated);
    ASSERT_TRUE(fixture.catalog.activation("tenant:catalog").has_value());
    EXPECT_EQ(fixture.catalog.activation("tenant:catalog")->active_version_id(), first.id());

    EXPECT_THROW(fixture.store->compare_activate("tenant:catalog", 3, first.id(), digest('z')),
                 std::invalid_argument);
    EXPECT_THROW(fixture.store->compare_activate("tenant:other", 0, first.id(),
                                                 first.policy_snapshot().fingerprint()),
                 std::invalid_argument);
}

TEST(ProgramCatalogTest, RetentionRejectsUnknownAndForeignPinsBeforeMutation) {
    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());
    ASSERT_TRUE(fixture.store->get_version("tenant:catalog", version.id()).has_value());
    EXPECT_FALSE(fixture.store->get_version("tenant:other", version.id()).has_value());
    ASSERT_TRUE(fixture.store->get_bundle("tenant:catalog", bundle.id()).has_value());
    EXPECT_FALSE(fixture.store->get_bundle("tenant:other", bundle.id()).has_value());
    EXPECT_THROW(fixture.catalog.collect_retention("tenant:catalog", {"sha256:missing"}),
                 std::invalid_argument);
    EXPECT_THROW(fixture.catalog.collect_retention("tenant:other", {version.id()}),
                 std::invalid_argument);
    EXPECT_THROW(fixture.store->collect_garbage("tenant:catalog", {"sha256:missing"}),
                 std::invalid_argument);
    EXPECT_TRUE(fixture.store->get_version(version.id()).has_value());
}

TEST(ProgramCatalogTest, RetentionKeepsExplicitPinnedVersion) {
    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());

    const auto report = fixture.catalog.collect_retention("tenant:catalog", {version.id()});
    EXPECT_EQ(report.versions_removed, 0U);
    EXPECT_EQ(report.bundles_removed, 0U);
    ASSERT_TRUE(fixture.store->get_version("tenant:catalog", version.id()).has_value());
    EXPECT_TRUE(fixture.store->get_bundle("tenant:catalog", bundle.id()).has_value());
}

TEST(ProgramCatalogTest, ReAdmissionRestoresTupleAfterCachedVersionIsCollected) {
    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());

    const auto removed = fixture.catalog.collect_retention("tenant:catalog", {});
    EXPECT_EQ(removed.versions_removed, 1U);
    EXPECT_EQ(removed.bundles_removed, 1U);
    EXPECT_FALSE(fixture.store->get_version("tenant:catalog", version.id()).has_value());
    EXPECT_FALSE(fixture.store->get_bundle("tenant:catalog", bundle.id()).has_value());

    const auto readmitted = fixture.catalog.admit(
        ProgramBundle::parse(bundle.serialize_canonical()), fixture.request());
    EXPECT_EQ(readmitted.id(), version.id());
    EXPECT_EQ(readmitted.serialize_canonical(), version.serialize_canonical());
    ASSERT_TRUE(fixture.store->get_version("tenant:catalog", version.id()).has_value());
    ASSERT_TRUE(fixture.store->get_bundle("tenant:catalog", bundle.id()).has_value());
    EXPECT_EQ(fixture.store->get_version("tenant:catalog", version.id())->serialize_canonical(),
              version.serialize_canonical());
}

TEST(ProgramCatalogTest, MigrationPlanRecordsCompatibilityProofAndRoundTrips) {
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);
    const auto     first  = fixture.catalog.admit(bundle, fixture.request());

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-policy-migration")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    const auto target_policy = std::move(policy_builder).build();
    const auto target        = fixture.catalog.admit(
        bundle, ProgramAdmission{"tenant:catalog", fixture.admission, target_policy, {}});

    const auto plan = fixture.catalog.plan_migration("tenant:catalog", first.id(), target.id());
    EXPECT_TRUE(plan.is_compatible());
    EXPECT_TRUE(plan.blockers().empty());
    EXPECT_EQ(MigrationPlan::parse(plan.serialize_canonical()).id(), plan.id());

    const auto explicit_plan =
        MigrationPlan::create(MigrationPlanData{first.id(),
                                                target.id(),
                                                "tenant:catalog",
                                                MigrationCompatibility::CompilerMismatch,
                                                {"compiler_build_id"}});
    EXPECT_FALSE(explicit_plan.is_compatible());
    EXPECT_EQ(explicit_plan.blockers(), std::vector<std::string>{"compiler_build_id"});
}

TEST(ProgramCatalogTest, MigrationPlanDefersNarrowerTargetBudgetToForkInvocation) {
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);

    PolicySnapshotBuilder source_policy_builder;
    source_policy_builder.id("catalog-policy-migration-source")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{2000, 200, 200, 2, 2, 40, 2, 2, 2});
    const auto source = fixture.catalog.admit(
        bundle,
        ProgramAdmission{
            "tenant:catalog", fixture.admission, std::move(source_policy_builder).build(), {}});
    const auto target = fixture.catalog.admit(bundle, fixture.request());

    const auto plan = fixture.catalog.plan_migration("tenant:catalog", source.id(), target.id());
    EXPECT_TRUE(plan.is_compatible());
    EXPECT_TRUE(plan.diagnostics().empty());
    ASSERT_GT(plan.mappings().size(), 7U);
    EXPECT_EQ(plan.mappings()[7].dimension, MigrationDimension::Budget);
    EXPECT_EQ(plan.mappings()[7].rule,
              "runtime_request_must_fit_source_remainder_and_target_admitted_bounds");
}

TEST(ProgramCatalogTest, ComposedAdmissionRequiresVerifiedModuleStore) {
    CatalogFixture    fixture(registry());
    const auto        bundle = compile(fixture.snapshot);
    ProgramModuleData module_data;
    module_data.owner_scope    = "tenant:catalog";
    module_data.coordinate     = ModuleCoordinate{"catalog", "parent", "1.0.0", ""};
    module_data.attestation_id = "attestation:catalog";
    const auto       parent    = ProgramModule::create(std::move(module_data));
    ModuleResolution resolution;
    resolution.root = parent.coordinate();
    resolution.modules.push_back(parent);
    const ProgramComposition composition{parent, resolution, {}};

    EXPECT_THROW((void)fixture.catalog.admit_composed(bundle, fixture.request(), composition),
                 std::invalid_argument);
}

TEST(ProgramCatalogTest, MigrationPlanCoversEveryDimensionWithNarrowMappings) {
    CatalogFixture fixture(registry());
    const auto     bundle = compile(fixture.snapshot);
    const auto     source = fixture.catalog.admit(bundle, fixture.request());

    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-policy-p5-mapping")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    const auto target = fixture.catalog.admit(
        bundle, ProgramAdmission{
                    "tenant:catalog", fixture.admission, std::move(policy_builder).build(), {}});

    const auto plan = fixture.catalog.plan_migration("tenant:catalog", source.id(), target.id());
    ASSERT_TRUE(plan.is_compatible());
    EXPECT_TRUE(plan.diagnostics().empty());
    ASSERT_EQ(plan.mappings().size(), 30U);
    for (std::uint8_t index = 0; index < 30; ++index) {
        EXPECT_EQ(static_cast<std::uint8_t>(plan.mappings()[index].dimension), index);
        EXPECT_FALSE(plan.mappings()[index].rule.empty());
    }
    const auto reparsed = MigrationPlan::parse(plan.serialize_canonical());
    for (std::size_t index = 0; index < plan.mappings().size(); ++index) {
        EXPECT_EQ(reparsed.mappings()[index].dimension, plan.mappings()[index].dimension);
        EXPECT_EQ(reparsed.mappings()[index].rule, plan.mappings()[index].rule);
    }

    json previous{{"format", "neograph-program-migration-plan"},
                  {"storage_schema_version",
                   MigrationPlan::PREVIOUS_STORAGE_SCHEMA_VERSION},
                  {"source_version_id", plan.source_version_id()},
                  {"target_version_id", plan.target_version_id()},
                  {"owner_scope", plan.owner_scope()},
                  {"compatibility", std::string(to_string(plan.compatibility()))},
                  {"blockers", plan.blockers()},
                  {"diagnostics", json::array()},
                  {"mappings", json::array()}};
    for (std::size_t index = 0; index < 14; ++index) {
        const auto& mapping = plan.mappings()[index];
        auto source = mapping.source;
        auto target = mapping.target;
        if (mapping.dimension == MigrationDimension::Authority) {
            json projected_source = json::object();
            json projected_target = json::object();
            for (const auto& [key, field] : source.items()) {
                if (key != "profile_minimum_execution_guarantee" &&
                    key != "policy_minimum_execution_guarantee") {
                    projected_source[key] = field;
                }
            }
            for (const auto& [key, field] : target.items()) {
                if (key != "profile_minimum_execution_guarantee" &&
                    key != "policy_minimum_execution_guarantee") {
                    projected_target[key] = field;
                }
            }
            source = std::move(projected_source);
            target = std::move(projected_target);
        }
        previous["mappings"].push_back(
            json{{"dimension", std::string(to_string(mapping.dimension))},
                 {"rule", mapping.rule}, {"source", std::move(source)},
                 {"target", std::move(target)}});
    }
    previous["id"] = neograph::program::detail::sha256_identity(
        "program-migration-plan/v1",
        neograph::program::detail::canonical_json_bytes(previous));
    const auto parsed_previous = MigrationPlan::parse(previous.dump());
    EXPECT_TRUE(parsed_previous.semantically_matches(plan));
    EXPECT_FALSE(plan.semantically_matches(parsed_previous));
}

TEST(ProgramCatalogTest, MigrationPlanFailsClosedForUnknownCompatibilityAndMismatches) {
    CatalogFixture        fixture(registry());
    const auto            bundle = compile(fixture.snapshot);
    const auto            source = fixture.catalog.admit(bundle, fixture.request());
    PolicySnapshotBuilder policy_builder;
    policy_builder.id("catalog-policy-p5-blocked")
        .semantic_version("1.0.0")
        .owner_scope("tenant:catalog")
        .admission_profile(fixture.admission)
        .budget_ceiling(BudgetLimits{2000, 200, 200, 2, 2, 40, 2, 2, 2});
    const auto target = fixture.catalog.admit(
        bundle, ProgramAdmission{
                    "tenant:catalog", fixture.admission, std::move(policy_builder).build(), {}});
    const auto expanded =
        fixture.catalog.plan_migration("tenant:catalog", source.id(), target.id());
    EXPECT_TRUE(expanded.is_compatible());

    const auto blocked = MigrationPlan::create(MigrationPlanData{
        source.id(),
        target.id(),
        "tenant:catalog",
        MigrationCompatibility::Blocked,
        {"budget_ceiling"},
        {MigrationDiagnostic{MigrationDimension::Budget, "budget_ceiling",
                             "source budget is not covered", json{{"max_core_steps", 20}},
                             json{{"max_core_steps", 10}}}},
        {}});
    EXPECT_FALSE(blocked.is_compatible());
    EXPECT_FALSE(blocked.diagnostics().empty());
    EXPECT_EQ(blocked.diagnostics().front().dimension, MigrationDimension::Budget);

    const auto compatible = MigrationPlan::between(source, source);
    auto       stored     = compatible.serialize_canonical();
    const auto marker     = std::string("fork_compatible");
    const auto position   = stored.find(marker);
    ASSERT_NE(position, std::string::npos);
    stored.replace(position, marker.size(), "unknown_compatibility");
    EXPECT_THROW((void)MigrationPlan::parse(stored), std::invalid_argument);
}

TEST(ProgramCatalogTest, MigrationPlanClassMatrixAndEvidenceAreFailClosed) {
    const auto source   = digest('a');
    const auto target   = digest('b');
    const auto evidence = MigrationDiagnostic{MigrationDimension::Recovery, "recovery_required",
                                              "operator recovery is required",
                                              json{{"state", "source"}}, json{{"state", "target"}}};
    const std::vector classes = {
        MigrationCompatibility::NewRunsOnly, MigrationCompatibility::ForkCompatible,
        MigrationCompatibility::DrainOnly, MigrationCompatibility::OperatorReconciliation,
        MigrationCompatibility::Blocked};
    for (const auto compatibility : classes) {
        MigrationPlanData data{source, target, "tenant:catalog", compatibility, {}, {}, {}};
        if (compatibility == MigrationCompatibility::ForkCompatible)
            data.mappings.push_back(MigrationMapping{
                MigrationDimension::Continuation, "exact_checkpoint_continuation", source, target});
        else
            data.diagnostics.push_back(evidence);
        const auto plan = MigrationPlan::create(std::move(data));
        EXPECT_EQ(plan.compatibility(), compatibility);
        EXPECT_EQ(MigrationPlan::parse(plan.serialize_canonical()).id(), plan.id());
    }

    const auto alias =
        MigrationPlan::create(MigrationPlanData{source,
                                                target,
                                                "tenant:catalog",
                                                MigrationCompatibility::CompilerMismatch,
                                                {"compiler_build_id"}});
    EXPECT_EQ(alias.compatibility(), MigrationCompatibility::Blocked);
    EXPECT_FALSE(alias.is_compatible());
}

TEST(ProgramCatalogTest, MigrationPlanRejectsMissingEvidenceAndArbitraryIdentity) {
    const auto plan =
        MigrationPlan::create(MigrationPlanData{digest('c'),
                                                digest('d'),
                                                "tenant:catalog",
                                                MigrationCompatibility::ForkCompatible,
                                                {},
                                                {},
                                                {}});
    auto       missing_diagnostics = plan.serialize_canonical();
    const auto diagnostics_key     = missing_diagnostics.find("\"diagnostics\"");
    ASSERT_NE(diagnostics_key, std::string::npos);
    const auto diagnostics_end = missing_diagnostics.find(",\"mappings\"", diagnostics_key);
    ASSERT_NE(diagnostics_end, std::string::npos);
    missing_diagnostics.erase(diagnostics_key, diagnostics_end - diagnostics_key);
    EXPECT_ANY_THROW((void)MigrationPlan::parse(missing_diagnostics));

    auto       arbitrary_id = plan.serialize_canonical();
    const auto id_key       = arbitrary_id.find("\"id\":\"");
    ASSERT_NE(id_key, std::string::npos);
    const auto id_start = id_key + 6;
    const auto id_end   = arbitrary_id.find('"', id_start);
    arbitrary_id.replace(id_start, id_end - id_start, "not-an-identity");
    EXPECT_THROW((void)MigrationPlan::parse(arbitrary_id), std::invalid_argument);
}

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_SQLITE
TEST(ProgramCatalogTest, SQLiteProgramStoreReopensActivationAndRetention) {
    static std::atomic<unsigned> sequence{0};
    const auto                   path = (std::filesystem::temp_directory_path() /
                       ("neograph-program-store-" + std::to_string(sequence.fetch_add(1)) + ".db"))
                          .string();
    std::filesystem::remove(path);

    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());

    {
        OwnedProgramStore<SQLiteProgramStore> store(path);
        store.publish_admitted(bundle, version);
        EXPECT_EQ(store.compare_activate("tenant:catalog", 0, version.id(),
                                         version.policy_snapshot().fingerprint()),
                  ProgramActivationResult::Activated);
    }
    {
        OwnedProgramStore<SQLiteProgramStore> store(path);
        ASSERT_TRUE(store.get_bundle(bundle.id()).has_value());
        ASSERT_TRUE(store.get_version(version.id()).has_value());
        ASSERT_TRUE(store.get_version("tenant:catalog", version.id()).has_value());
        EXPECT_FALSE(store.get_version("tenant:other", version.id()).has_value());
        ASSERT_TRUE(store.get_bundle("tenant:catalog", bundle.id()).has_value());
        EXPECT_FALSE(store.get_bundle("tenant:other", bundle.id()).has_value());
        const auto activation = store.get_activation("tenant:catalog");
        ASSERT_TRUE(activation.has_value());
        EXPECT_EQ(activation->generation(), 1U);
        EXPECT_EQ(activation->active_version_id(), version.id());
        EXPECT_EQ(store.compare_activate("tenant:catalog", 0, version.id(),
                                         version.policy_snapshot().fingerprint()),
                  ProgramActivationResult::Conflict);
        EXPECT_THROW(store.compare_activate("tenant:catalog", 1, version.id(), digest('z')),
                     std::invalid_argument);
        EXPECT_THROW(store.collect_garbage("tenant:catalog", {"sha256:missing"}),
                     std::invalid_argument);
        EXPECT_EQ(store.collect_garbage("tenant:catalog", {}).versions_removed, 0U);
    }

    std::filesystem::remove(path);
}
#endif

#ifdef NEOGRAPH_PROGRAM_TESTS_HAVE_POSTGRES
TEST(ProgramCatalogTest, PostgreSQLProgramStoreReopensActivationAndOwnerVisibility) {
    const auto* url = std::getenv("NEOGRAPH_TEST_POSTGRES_URL");
    if (!url || !*url) {
        GTEST_SKIP() << "NEOGRAPH_TEST_POSTGRES_URL not set; "
                     << "skipping PostgreSQLProgramStore integration test.";
    }

    CatalogFixture fixture(registry());
    const auto     bundle  = compile(fixture.snapshot);
    const auto     version = fixture.catalog.admit(bundle, fixture.request());

    std::uint64_t persisted_generation = 0;
    {
        OwnedProgramStore<PostgreSQLProgramStore> store(url);
        store.publish_admitted(bundle, version);
        const auto current = store.get_activation("tenant:catalog");
        const auto expected_generation = current ? current->generation() : std::uint64_t{0};
        const auto activation = store.compare_activate(
            "tenant:catalog", expected_generation, version.id(),
            version.policy_snapshot().fingerprint());
        ASSERT_TRUE(activation == ProgramActivationResult::Activated ||
                    activation == ProgramActivationResult::AlreadyPresent);
        persisted_generation =
            activation == ProgramActivationResult::Activated ? expected_generation + 1
                                                             : expected_generation;
    }
    {
        OwnedProgramStore<PostgreSQLProgramStore> store(url);
        ASSERT_TRUE(store.get_bundle(bundle.id()).has_value());
        ASSERT_TRUE(store.get_version(version.id()).has_value());
        ASSERT_TRUE(store.get_version("tenant:catalog", version.id()).has_value());
        EXPECT_FALSE(store.get_version("tenant:other", version.id()).has_value());
        ASSERT_TRUE(store.get_bundle("tenant:catalog", bundle.id()).has_value());
        EXPECT_FALSE(store.get_bundle("tenant:other", bundle.id()).has_value());

        const auto activation = store.get_activation("tenant:catalog");
        ASSERT_TRUE(activation.has_value());
        EXPECT_EQ(activation->generation(), persisted_generation);
        EXPECT_EQ(activation->active_version_id(), version.id());
        EXPECT_EQ(activation->policy_snapshot_hash(), version.policy_snapshot().fingerprint());
    }
}
#endif

// ---------------------------------------------------------------------------
// The contract every ProgramStore meets, run on each backend in
// tests/fixtures/program_store_backends.h. The in-memory store is the reference;
// a clause it cannot meet is skipped for it with its reason, and PostgreSQL
// cases skip without NEOGRAPH_TEST_POSTGRES_URL.
// ---------------------------------------------------------------------------

namespace {
using neograph::program::test_support::CatalogWriteStage;
using neograph::program::test_support::StoreBackend;
using neograph::program::test_support::StoreCase;
using neograph::program::test_support::StoreDeployment;

constexpr const char* CATALOG_OWNER = "tenant:catalog";

// One bundle admitted under two policies: two versions an activation can move between.
struct ConformanceVersions {
    CatalogFixture fixture{registry()};
    ProgramBundle  bundle = compile(fixture.snapshot);
    ProgramVersion first  = fixture.catalog.admit(bundle, fixture.request());
    ProgramVersion second = fixture.catalog.admit(
        bundle, ProgramAdmission{CATALOG_OWNER, fixture.admission, next_policy(fixture), {}});

    static PolicySnapshot next_policy(const CatalogFixture& fixture) {
        PolicySnapshotBuilder builder;
        builder.id("catalog-policy-next")
            .semantic_version("1.0.0")
            .owner_scope(CATALOG_OWNER)
            .admission_profile(fixture.admission)
            .budget_ceiling(BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
        return std::move(builder).build();
    }

    static std::string policy_hash(const ProgramVersion& version) {
        return version.policy_snapshot().fingerprint();
    }
};

class ProgramStoreConformance : public ::testing::TestWithParam<StoreCase> {
protected:
    void SetUp() override {
        if (const auto reason =
                neograph::program::test_support::backend_unavailable_reason(GetParam().backend))
            GTEST_SKIP() << *reason;
        deployment_.emplace(GetParam().backend, GetParam().form);
        store_ = deployment_->blocking_program_store();
    }
    void TearDown() override {
        store_.reset();
        deployment_.reset();
    }

    StoreDeployment& deployment() { return *deployment_; }
    // Called in the form of the case: through a synchronous store's own operations, or through its awaitable ones.
    BlockingProgramStore&                 primary_store() { return *store_; }
    std::shared_ptr<BlockingProgramStore> second_store() { return deployment_->blocking_program_store(); }
    // Closes the primary store and opens another over the same data, as after a process restart.
    void restart_store() {
        store_.reset();
        store_ = deployment_->blocking_program_store();
    }

private:
    std::optional<StoreDeployment>        deployment_;
    std::shared_ptr<BlockingProgramStore> store_;
};

constexpr const char* CATALOG_NOT_DURABLE =
    "the in-memory store keeps typed values in the process: durability, restart and "
    "stored-byte tamper detection need a durable backend (declared capability, #556)";
constexpr const char* CATALOG_NO_FAULT_POINT =
    "the in-memory store has no point to fail one of its writes at, so unit atomicity is "
    "checked on the database backends only (#556)";

INSTANTIATE_TEST_SUITE_P(
    Backends, ProgramStoreConformance,
    ::testing::ValuesIn(neograph::program::test_support::store_cases()),
    [](const ::testing::TestParamInfo<StoreCase>& info) {
        return neograph::program::test_support::case_name(info.param);
    });
}  // namespace

// Own writes and owner isolation: a published tuple is readable by id and by owner, and a
// wrong owner cannot tell it from an absent one.
TEST_P(ProgramStoreConformance, PublishedTupleIsReadableByItsOwnerOnly) {
    auto&                     store = primary_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    ASSERT_TRUE(store.get_bundle(v.bundle.id()));
    ASSERT_TRUE(store.get_version(v.first.id()));
    EXPECT_EQ(store.get_version(v.first.id())->serialize_canonical(), v.first.serialize_canonical());
    EXPECT_EQ(store.get_bundle(v.bundle.id())->serialize_canonical(), v.bundle.serialize_canonical());
    ASSERT_TRUE(store.get_version(CATALOG_OWNER, v.first.id()));
    ASSERT_TRUE(store.get_bundle(CATALOG_OWNER, v.bundle.id()));
    EXPECT_FALSE(store.get_version("tenant:other", v.first.id()));
    EXPECT_FALSE(store.get_bundle("tenant:other", v.bundle.id()));
    EXPECT_FALSE(store.get_version("", v.first.id()));
    EXPECT_FALSE(store.get_version(digest('9')));
    EXPECT_FALSE(store.get_bundle(CATALOG_OWNER, digest('9')));

    const auto versions = store.list_versions(CATALOG_OWNER);
    ASSERT_EQ(versions.size(), 1U);
    EXPECT_EQ(versions.front().id(), v.first.id());
    EXPECT_TRUE(store.list_versions("tenant:other").empty());
    EXPECT_THROW((void)store.list_versions(""), std::invalid_argument);
}

// The awaitable operations, called from a coroutine on the host's executor, give the answers the blocking form gives.
TEST_P(ProgramStoreConformance, AnAwaitingCoroutineSeesTheAnswersOfTheBlockingForm) {
    if (GetParam().form == neograph::program::test_support::StoreForm::Awaited)
        GTEST_SKIP() << "every call of the Awaited form is an awaitable call";
    const auto                raw = primary_store().store();
    const ConformanceVersions v;

    std::optional<ProgramVersion> version;
    std::optional<ProgramBundle>  bundle;
    std::optional<ProgramVersion> foreign;
    std::size_t                   listed = 0;
    std::exception_ptr            failure;
    asio::io_context              io;
    asio::co_spawn(
        io,
        [&]() -> asio::awaitable<void> {
            co_await raw->publish_admitted(v.bundle, v.first);
            version = co_await raw->get_version(v.first.id());
            bundle  = co_await raw->get_bundle(v.bundle.id());
            foreign = co_await raw->get_version("tenant:other", v.first.id());
            listed  = (co_await raw->list_versions(CATALOG_OWNER)).size();
        },
        [&](std::exception_ptr error) { failure = error; });
    io.run();
    if (failure) std::rethrow_exception(failure);

    ASSERT_TRUE(version);
    ASSERT_TRUE(bundle);
    EXPECT_FALSE(foreign);
    EXPECT_EQ(listed, 1U);
    EXPECT_EQ(version->serialize_canonical(), v.first.serialize_canonical());
    EXPECT_EQ(bundle->serialize_canonical(), v.bundle.serialize_canonical());
    // What the coroutine published is what a blocking read gives afterwards.
    const auto blocking = primary_store().get_version(v.first.id());
    ASSERT_TRUE(blocking);
    EXPECT_EQ(blocking->serialize_canonical(), v.first.serialize_canonical());
}

TEST_P(ProgramStoreConformance, RepublishingTheSameTupleIsIdempotent) {
    auto&                     store = primary_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    EXPECT_NO_THROW(store.publish_admitted(v.bundle, v.first));
    EXPECT_NO_THROW(store.publish_admitted(v.bundle, v.second));
    EXPECT_EQ(store.list_versions(CATALOG_OWNER).size(), 2U);
}

// Duplicate and stale refusal: an activation moves only from the generation the caller saw,
// only to a published version of the same owner, and only with that version's policy.
TEST_P(ProgramStoreConformance, ActivationIsACompareAndSwapOnTheGeneration) {
    auto&                     store = primary_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    store.publish_admitted(v.bundle, v.second);
    const auto first_policy  = ConformanceVersions::policy_hash(v.first);
    const auto second_policy = ConformanceVersions::policy_hash(v.second);

    EXPECT_FALSE(store.get_activation(CATALOG_OWNER));
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 0, v.first.id(), first_policy),
              ProgramActivationResult::Activated);
    ASSERT_TRUE(store.get_activation(CATALOG_OWNER));
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->generation(), 1U);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->active_version_id(), v.first.id());

    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 0, v.second.id(), second_policy),
              ProgramActivationResult::Conflict);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->active_version_id(), v.first.id());
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 1, v.second.id(), second_policy),
              ProgramActivationResult::Activated);
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 2, v.second.id(), second_policy),
              ProgramActivationResult::AlreadyPresent);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->generation(), 2U);

    EXPECT_THROW((void)store.compare_activate(CATALOG_OWNER, 2, v.first.id(), digest('z')),
                 std::invalid_argument);
    EXPECT_THROW((void)store.compare_activate("tenant:other", 0, v.first.id(), first_policy),
                 std::invalid_argument);
    EXPECT_THROW((void)store.compare_activate(CATALOG_OWNER, 2, digest('9'), first_policy),
                 std::invalid_argument);
    EXPECT_THROW((void)store.compare_activate("", 0, v.first.id(), first_policy),
                 std::invalid_argument);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->generation(), 2U);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->active_version_id(), v.second.id());

    const auto binding = store.get_active_binding(CATALOG_OWNER);
    ASSERT_TRUE(binding);
    EXPECT_EQ(binding->activation.active_version_id(), v.second.id());
    EXPECT_EQ(binding->version.id(), v.second.id());
    EXPECT_FALSE(store.get_activation("tenant:other"));
    EXPECT_FALSE(store.get_active_binding("tenant:other"));
}

// One writer: two stores race for the same activation generation and exactly one wins.
TEST_P(ProgramStoreConformance, ConcurrentActivationHasOneWinner) {
    auto&                     store = primary_store();
    const auto                other = second_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    store.publish_admitted(v.bundle, v.second);

#if NEOGRAPH_BUILD_THREADS
    std::barrier ready(3);
    auto         activate = [&](BlockingProgramStore& writer, const ProgramVersion& version) {
        ready.arrive_and_wait();
        return writer.compare_activate(CATALOG_OWNER, 0, version.id(),
                                       ConformanceVersions::policy_hash(version));
    };
    auto a = std::async(std::launch::async, [&] { return activate(store, v.first); });
    auto b = std::async(std::launch::async, [&] { return activate(*other, v.second); });
    ready.arrive_and_wait();
    const auto ar = a.get();
    const auto br = b.get();
#else
    // A build without threads has one thread: the two writers take turns, and the second one finds the generation moved.
    const auto ar = store.compare_activate(CATALOG_OWNER, 0, v.first.id(),
                                           ConformanceVersions::policy_hash(v.first));
    const auto br = other->compare_activate(CATALOG_OWNER, 0, v.second.id(),
                                            ConformanceVersions::policy_hash(v.second));
#endif
    EXPECT_TRUE((ar == ProgramActivationResult::Activated && br == ProgramActivationResult::Conflict) ||
                (br == ProgramActivationResult::Activated && ar == ProgramActivationResult::Conflict));
    const auto activation = store.get_activation(CATALOG_OWNER);
    ASSERT_TRUE(activation);
    EXPECT_EQ(activation->generation(), 1U);
    EXPECT_EQ(activation->active_version_id(),
              ar == ProgramActivationResult::Activated ? v.first.id() : v.second.id());
}

// Retention: the active version and explicit pins survive; the rest of that owner scope's
// versions go, and a bundle goes with its last version. A bad pin changes nothing.
TEST_P(ProgramStoreConformance, RetentionKeepsTheActiveVersionAndPinsAndIsOwnerScoped) {
    auto&                     store = primary_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    store.publish_admitted(v.bundle, v.second);
    ASSERT_EQ(store.compare_activate(CATALOG_OWNER, 0, v.second.id(),
                                     ConformanceVersions::policy_hash(v.second)),
              ProgramActivationResult::Activated);

    EXPECT_THROW((void)store.collect_garbage(CATALOG_OWNER, {digest('9')}), std::invalid_argument);
    EXPECT_THROW((void)store.collect_garbage("tenant:other", {v.first.id()}), std::invalid_argument);
    EXPECT_THROW((void)store.collect_garbage("", {}), std::invalid_argument);
    EXPECT_TRUE(store.get_version(v.first.id()));
    EXPECT_TRUE(store.get_version(v.second.id()));

    const auto report = store.collect_garbage(CATALOG_OWNER, {});
    EXPECT_EQ(report.versions_removed, 1U);
    EXPECT_EQ(report.bundles_removed, 0U);
    const std::vector<ProgramRetentionReference> expected{{v.second.id(), "active_pointer"}};
    EXPECT_EQ(report.references, expected);
    EXPECT_FALSE(store.get_version(v.first.id()));
    EXPECT_TRUE(store.get_version(v.second.id()));
    EXPECT_TRUE(store.get_bundle(v.bundle.id()));
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->active_version_id(), v.second.id());

    // A collection that finds nothing to remove removes nothing.
    EXPECT_EQ(store.collect_garbage(CATALOG_OWNER, {v.second.id()}).versions_removed, 0U);
    EXPECT_EQ(store.collect_garbage("tenant:other", {}).versions_removed, 0U);
    EXPECT_TRUE(store.get_version(v.second.id()));
}

// Unit atomicity: a bundle and its version are published together, so a failed write of the
// version leaves neither visible, and the same tuple publishes once the fault is gone.
TEST_P(ProgramStoreConformance, FailedVersionWriteLeavesNeitherBundleNorVersion) {
    if (!deployment().can_fault_catalog()) GTEST_SKIP() << CATALOG_NO_FAULT_POINT;
    auto&                     store = primary_store();
    const ConformanceVersions v;
    deployment().arm_catalog_fault(CatalogWriteStage::Version);
    EXPECT_THROW(store.publish_admitted(v.bundle, v.first), std::runtime_error);
    deployment().disarm_faults();
    EXPECT_FALSE(store.get_bundle(v.bundle.id()));
    EXPECT_FALSE(store.get_version(v.first.id()));
    EXPECT_TRUE(store.list_versions(CATALOG_OWNER).empty());
    EXPECT_NO_THROW(store.publish_admitted(v.bundle, v.first));
    EXPECT_TRUE(store.get_bundle(v.bundle.id()));
    EXPECT_TRUE(store.get_version(v.first.id()));
}

TEST_P(ProgramStoreConformance, FailedActivationWriteLeavesTheActivationAsItWas) {
    if (!deployment().can_fault_catalog()) GTEST_SKIP() << CATALOG_NO_FAULT_POINT;
    auto&                     store = primary_store();
    const ConformanceVersions v;
    store.publish_admitted(v.bundle, v.first);
    store.publish_admitted(v.bundle, v.second);
    ASSERT_EQ(store.compare_activate(CATALOG_OWNER, 0, v.first.id(),
                                     ConformanceVersions::policy_hash(v.first)),
              ProgramActivationResult::Activated);
    deployment().arm_catalog_fault(CatalogWriteStage::Activation);
    EXPECT_THROW((void)store.compare_activate(CATALOG_OWNER, 1, v.second.id(),
                                              ConformanceVersions::policy_hash(v.second)),
                 std::runtime_error);
    deployment().disarm_faults();
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->generation(), 1U);
    EXPECT_EQ(store.get_activation(CATALOG_OWNER)->active_version_id(), v.first.id());
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 1, v.second.id(),
                                     ConformanceVersions::policy_hash(v.second)),
              ProgramActivationResult::Activated);
}

// Durability and restart: the tuple and the activation are still there, and a stale
// activation is still refused, after the store is closed and opened again.
TEST_P(ProgramStoreConformance, PublishedStateAndActivationSurviveRestart) {
    if (!deployment().durable()) GTEST_SKIP() << CATALOG_NOT_DURABLE;
    const ConformanceVersions v;
    primary_store().publish_admitted(v.bundle, v.first);
    primary_store().publish_admitted(v.bundle, v.second);
    ASSERT_EQ(primary_store().compare_activate(CATALOG_OWNER, 0, v.first.id(),
                                               ConformanceVersions::policy_hash(v.first)),
              ProgramActivationResult::Activated);
    restart_store();
    auto& store = primary_store();
    ASSERT_TRUE(store.get_bundle(v.bundle.id()));
    ASSERT_TRUE(store.get_version(CATALOG_OWNER, v.second.id()));
    EXPECT_FALSE(store.get_version("tenant:other", v.second.id()));
    const auto activation = store.get_activation(CATALOG_OWNER);
    ASSERT_TRUE(activation);
    EXPECT_EQ(activation->generation(), 1U);
    EXPECT_EQ(activation->active_version_id(), v.first.id());
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 0, v.second.id(),
                                     ConformanceVersions::policy_hash(v.second)),
              ProgramActivationResult::Conflict);
    EXPECT_EQ(store.compare_activate(CATALOG_OWNER, 1, v.first.id(),
                                     ConformanceVersions::policy_hash(v.first)),
              ProgramActivationResult::AlreadyPresent);
    EXPECT_EQ(store.list_versions(CATALOG_OWNER).size(), 2U);
}

// Fail closed and tamper detection: stored bytes that are not canonical are never read as a
// valid version, and an activation that points at one never resolves.
TEST_P(ProgramStoreConformance, TamperedStoredVersionFailsClosed) {
    if (!deployment().durable()) GTEST_SKIP() << CATALOG_NOT_DURABLE;
    const ConformanceVersions v;
    primary_store().publish_admitted(v.bundle, v.first);
    ASSERT_EQ(primary_store().compare_activate(CATALOG_OWNER, 0, v.first.id(),
                                               ConformanceVersions::policy_hash(v.first)),
              ProgramActivationResult::Activated);
    deployment().corrupt_program_version(v.first.id());
    restart_store();
    auto& store = primary_store();
    EXPECT_THROW((void)store.get_version(v.first.id()), std::exception);
    EXPECT_THROW((void)store.get_version(CATALOG_OWNER, v.first.id()), std::exception);
    EXPECT_THROW((void)store.get_active_binding(CATALOG_OWNER), std::exception);
    EXPECT_THROW(store.publish_admitted(v.bundle, v.first), std::exception);
}

TEST(ProgramCatalogTest, Scale256SpawnAwaitValidationInCompilerAndCatalog) {
    constexpr std::size_t kSpawns    = 256;
    json                  doc        = document();
    const auto            definition = doc["root"]["definition"];
    auto                  children   = json::array();
    children.push_back(json{{"op", "call_core"}});
    for (std::size_t i = 0; i < kSpawns; ++i) {
        children.push_back(json{
            {"op", "await"},
            {"body", json{{"op", "spawn"}, {"child_binding", "child-" + std::to_string(i)}}}});
    }
    doc["program_schema_version"] = PROGRAM_SCHEMA_VERSION_V2;
    doc["root"] = json{{"op", "sequence"},
                       {"name", "main"},
                       {"definition", definition},
                       {"children", std::move(children)}};
    doc["declared_budget_requirements"] = json::array({
        json{{"resource", "wall_time_ms"}, {"minimum", 1}, {"maximum", 1000}},
        json{{"resource", "model_tokens"}, {"minimum", 0}, {"maximum", 100}},
        json{{"resource", "monetary_microunits"}, {"minimum", 0}, {"maximum", 100}},
        json{{"resource", "max_concurrency"}, {"minimum", 1}, {"maximum", 1}},
        json{{"resource", "max_program_operations"}, {"minimum", 1}, {"maximum", 1024}},
        json{{"resource", "max_core_steps"}, {"minimum", 1}, {"maximum", 200}},
        json{{"resource", "max_dynamic_compiles"}, {"minimum", 0}, {"maximum", 0}},
        json{{"resource", "max_child_depth"}, {"minimum", 1}, {"maximum", 1}},
        json{{"resource", "max_total_children"}, {"minimum", 256}, {"maximum", 256}},
    });

    const auto       snap          = registry();
    const auto       v2_admission  = profile(snap, true, true, true, PROGRAM_SCHEMA_VERSION_V2);
    const auto       v2_policy     = policy(v2_admission, BudgetLimits{1000, 100, 100, 1, 1024, 200, 1, 1, 256});
    const auto       v2_store      = std::make_shared<InMemoryProgramStore>();
    ProgramCatalog   v2_catalog(CatalogConfig{v2_store, snap, std::make_shared<EngineGenerationCache>(),
                                              "catalog-test/v1"});
    const auto       v2_request    = ProgramAdmission{"tenant:catalog", v2_admission, v2_policy, {}};
    ProgramCompiler  compiler(snap, {"catalog-test/v1"});
    const auto       bundle = compiler.compile(
        ProgramSource::from_cpp_builder("test:catalog-scale-256", PROGRAM_SCHEMA_VERSION_V2, doc));
    const auto version = v2_catalog.admit(bundle, v2_request);
    EXPECT_EQ(version.bundle_id(), bundle.id());

    auto bad_doc                         = doc;
    bad_doc["root"]["children"][kSpawns] = json{{"op", "spawn"}, {"child_binding", "child-unawaited"}};
    EXPECT_THROW((void)compiler.compile(ProgramSource::from_cpp_builder(
                     "test:catalog-scale-256-bad", PROGRAM_SCHEMA_VERSION_V2, bad_doc)),
                 std::exception);

    auto        bad_data = copy_data(bundle);
    auto        ops      = bad_data.orchestration_plan.plan.at("operations");
    std::string target_spawn_id;
    std::string target_await_id;
    for (const auto& op : ops) {
        if (op.at("op") == "await" && op.contains("body") && op.at("body").is_string()) {
            const auto candidate_body = op.at("body").get<std::string>();
            for (const auto& inner : ops) {
                if (inner.at("id") == candidate_body && inner.at("op") == "spawn") {
                    target_await_id = op.at("id").get<std::string>();
                    target_spawn_id = candidate_body;
                    break;
                }
            }
            if (!target_await_id.empty()) break;
        }
    }
    ASSERT_FALSE(target_await_id.empty());
    ASSERT_FALSE(target_spawn_id.empty());

    auto rewritten = json::array();
    for (auto op : ops) {
        if (op.at("id") == target_await_id) continue;
        if (op.at("op") == "sequence" && op.contains("children") && op.at("children").is_array()) {
            auto updated_children = json::array();
            for (const auto& child_ref : op.at("children")) {
                if (child_ref == target_await_id) {
                    updated_children.push_back(target_spawn_id);
                } else {
                    updated_children.push_back(child_ref);
                }
            }
            op["children"] = std::move(updated_children);
        }
        rewritten.push_back(std::move(op));
    }
    bad_data.orchestration_plan.plan["operations"] = std::move(rewritten);
    EXPECT_THROW(
        (void)v2_catalog.admit(ProgramBundle(std::move(bad_data)), v2_request),
        ProgramAdmissionError);
}

TEST(ProgramCatalogTest, AdmittedContractValueValidationMatchesPublicValidatorParity) {
    const ContractRecord contract{
        1,
        json{
            {"type", "object"},
            {"required", json::array({"mode", "payload", "items"})},
            {"properties",
             json{
                 {"mode", json{{"type", "string"}, {"const", "strict"}}},
                 {"tag", json{{"type", "string"}, {"enum", json::array({"alpha", "beta"})}}},
                 {"nullable", json{{"type", json::array({"string", "null"})}}},
                 {"", json{{"type", "integer"}}},
                 {"payload",
                  json{
                      {"type", "object"},
                      {"required", json::array({"count"})},
                      {"properties", json{{"count", json{{"type", "integer"}}}}},
                      {"additionalProperties", false},
                  }},
                 {"ext",
                  json{
                      {"type", "object"},
                      {"additionalProperties", json{{"type", "boolean"}}},
                  }},
                 {"items", json{{"type", "array"}, {"items", json{{"type", "string"}}}}},
             }},
            {"additionalProperties", false},
        }};

    const json valid_value = {
        {"mode", "strict"},
        {"tag", "alpha"},
        {"nullable", nullptr},
        {"", 7},
        {"payload", json{{"count", 3}}},
        {"ext", json{{"flag", true}}},
        {"items", json::array({"one", "two"})},
    };
    EXPECT_NO_THROW(validate_contract_value(valid_value, contract, "Parity contract"));
    EXPECT_NO_THROW(
        neograph::program::detail::ProgramBundleAccess::validate_admitted_contract_value(
            valid_value, contract, "Parity contract"));

    const auto expect_same_failure = [&](const ContractRecord& target_contract, const json& value,
                                         std::string_view expected_substr) {
        std::string public_err;
        std::string admitted_err;
        try {
            validate_contract_value(value, target_contract, "Parity subject", "$");
            FAIL() << "Expected public validate_contract_value to throw";
        } catch (const std::invalid_argument& err) {
            public_err = err.what();
        }
        try {
            neograph::program::detail::ProgramBundleAccess::validate_admitted_contract_value(
                value, target_contract, "Parity subject", "$");
            FAIL() << "Expected validate_admitted_contract_value to throw";
        } catch (const std::invalid_argument& err) {
            admitted_err = err.what();
        }
        EXPECT_EQ(admitted_err, public_err);
        EXPECT_NE(admitted_err.find(expected_substr), std::string::npos) << admitted_err;
    };

    auto bad_const = valid_value;
    bad_const["mode"] = "loose";
    expect_same_failure(contract, bad_const, "at $/mode does not match const");

    auto bad_enum = valid_value;
    bad_enum["tag"] = "gamma";
    expect_same_failure(contract, bad_enum, "at $/tag is not in enum");

    auto bad_type = valid_value;
    bad_type["nullable"] = 42;
    expect_same_failure(contract, bad_type, "at $/nullable has the wrong JSON type");

    auto missing_req = valid_value;
    missing_req["payload"].erase("count");
    expect_same_failure(contract, missing_req, "at $/payload is missing required property count");

    auto extra_prop = valid_value;
    extra_prop["payload"]["extra"] = 1;
    expect_same_failure(contract, extra_prop, "at $/payload has unexpected property extra");

    auto bad_add_schema = valid_value;
    bad_add_schema["ext"]["ok"] = "not-bool";
    expect_same_failure(contract, bad_add_schema, "at $/ext/ok has the wrong JSON type");

    auto bad_item = valid_value;
    bad_item["items"][1] = 99;
    expect_same_failure(contract, bad_item, "at $/items/1 has the wrong JSON type");

    auto bad_empty_key = valid_value;
    bad_empty_key[""] = "nope";
    expect_same_failure(contract, bad_empty_key, "at $/ has the wrong JSON type");

    ContractRecord bad_ver{2, json::object()};
    expect_same_failure(bad_ver, json::object(), "schema_version must be 1");

    // Depth 64 succeeds; depth 65 fails identically with lazy path formatting.
    const auto build_nested = [](std::size_t depth, bool leaf_valid) {
        json schema_leaf = json{{"type", "integer"}};
        json value_leaf  = leaf_valid ? json(1) : json("bad");
        for (std::size_t i = 0; i < depth; ++i) {
            schema_leaf = json{{"type", "object"}, {"properties", json{{"n", std::move(schema_leaf)}}}};
            value_leaf  = json{{"n", std::move(value_leaf)}};
        }
        return std::pair{ContractRecord{1, std::move(schema_leaf)}, std::move(value_leaf)};
    };
    const auto [schema64, val64] = build_nested(64, true);
    EXPECT_NO_THROW(validate_contract_value(val64, schema64));
    EXPECT_NO_THROW(
        neograph::program::detail::ProgramBundleAccess::validate_admitted_contract_value(val64, schema64));

    const auto [schema64_bad, val64_bad] = build_nested(64, false);
    expect_same_failure(schema64_bad, val64_bad, "has the wrong JSON type");

    const auto [schema65, val65] = build_nested(65, true);
    try {
        validate_contract_value(val65, schema65);
        FAIL() << "Expected public validate_contract_value to reject depth 65";
    } catch (const std::invalid_argument& err) {
        EXPECT_NE(std::string_view(err.what()).find("nesting exceeds 64 levels at $/properties/n"),
                  std::string_view::npos)
            << err.what();
    }
    try {
        neograph::program::detail::ProgramBundleAccess::validate_admitted_contract_value(val65, schema65);
        FAIL() << "Expected validate_admitted_contract_value to reject depth 65";
    } catch (const std::invalid_argument& err) {
        EXPECT_NE(std::string_view(err.what()).find("nesting exceeds 64 levels at $/n"), std::string_view::npos)
            << err.what();
    }
}

namespace {

class GatedCountingProgramStore final : public ProgramStore {
public:
    explicit GatedCountingProgramStore(std::shared_ptr<ProgramStore> inner) : inner_(std::move(inner)) {}

    void gate_next_get_version(std::string_view target_id, asio::steady_timer* gate) {
        gated_version_id_ = std::string(target_id);
        gate_timer_       = gate;
    }

    asio::awaitable<void> publish_admitted(const ProgramBundle&  bundle,
                                           const ProgramVersion& version) override {
        co_await inner_->publish_admitted(bundle, version);
    }
    asio::awaitable<std::optional<ProgramBundle>> get_bundle(std::string_view id) const override {
        ++unqualified_bundle_calls;
        co_return co_await inner_->get_bundle(id);
    }
    asio::awaitable<std::optional<ProgramVersion>> get_version(std::string_view id) const override {
        ++version_calls;
        co_return co_await inner_->get_version(id);
    }
    asio::awaitable<std::optional<ProgramBundle>> get_bundle(std::string_view owner_scope,
                                                             std::string_view id) const override {
        ++owner_bundle_calls;
        co_return co_await inner_->get_bundle(owner_scope, id);
    }
    asio::awaitable<std::optional<ProgramVersion>> get_version(std::string_view owner_scope,
                                                               std::string_view id) const override {
        ++version_calls;
        if (gate_timer_ && id == gated_version_id_) {
            asio::steady_timer* timer = gate_timer_;
            gate_timer_               = nullptr;
            gate_entered              = true;
            asio::error_code ec;
            (void)co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
        }
        co_return co_await inner_->get_version(owner_scope, id);
    }
    asio::awaitable<std::optional<ProgramActivation>> get_activation(
        std::string_view owner_scope) const override {
        co_return co_await inner_->get_activation(owner_scope);
    }
    asio::awaitable<std::optional<ProgramActivationBinding>> get_active_binding(
        std::string_view owner_scope) const override {
        co_return co_await inner_->get_active_binding(owner_scope);
    }
    asio::awaitable<ProgramActivationResult> compare_activate(std::string_view owner_scope,
                                                              std::uint64_t    expected_generation,
                                                              std::string_view version_id,
                                                              std::string_view policy_snapshot_hash) override {
        co_return co_await inner_->compare_activate(owner_scope, expected_generation, version_id,
                                                    policy_snapshot_hash);
    }
    asio::awaitable<std::vector<ProgramVersion>> list_versions(std::string_view owner_scope) const override {
        co_return co_await inner_->list_versions(owner_scope);
    }
    asio::awaitable<ProgramRetentionReport> collect_garbage(
        std::string_view owner_scope, const std::vector<std::string>& pinned_version_ids) override {
        co_return co_await inner_->collect_garbage(owner_scope, pinned_version_ids);
    }

    void reset_counts() noexcept {
        version_calls            = 0;
        owner_bundle_calls       = 0;
        unqualified_bundle_calls = 0;
    }

    mutable std::atomic<std::uint64_t> version_calls{0};
    mutable std::atomic<std::uint64_t> owner_bundle_calls{0};
    mutable std::atomic<std::uint64_t> unqualified_bundle_calls{0};
    mutable bool                       gate_entered = false;

private:
    std::shared_ptr<ProgramStore> inner_;
    std::string                   gated_version_id_;
    mutable asio::steady_timer*   gate_timer_ = nullptr;
};

}  // namespace

TEST(ProgramCatalogTest, InMemoryStoreBundleOwnersIndexMaintainsMultiOwnerVisibilityAndGc) {
    auto       snapshot = registry();
    const auto adm      = profile(snapshot);
    const auto bundle   = compile(snapshot);
    auto       store    = std::make_shared<InMemoryProgramStore>();
    auto       engines  = std::make_shared<EngineGenerationCache>();

    PolicySnapshotBuilder pol_a1;
    pol_a1.id("p-a1").semantic_version("1.0.0").owner_scope("tenant:a").admission_profile(adm).budget_ceiling(
        BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    PolicySnapshotBuilder pol_a2;
    pol_a2.id("p-a2").semantic_version("1.0.0").owner_scope("tenant:a").admission_profile(adm).budget_ceiling(
        BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    PolicySnapshotBuilder pol_b1;
    pol_b1.id("p-b1").semantic_version("1.0.0").owner_scope("tenant:b").admission_profile(adm).budget_ceiling(
        BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});

    ProgramCatalog cat(CatalogConfig{store, snapshot, engines, "catalog-test/v1"});
    const auto     v_a1 = cat.admit(bundle, ProgramAdmission{"tenant:a", adm, std::move(pol_a1).build(), {}});
    const auto     v_a2 = cat.admit(bundle, ProgramAdmission{"tenant:a", adm, std::move(pol_a2).build(), {}});
    const auto     v_b1 = cat.admit(bundle, ProgramAdmission{"tenant:b", adm, std::move(pol_b1).build(), {}});

    EXPECT_TRUE(store->get_bundle_sync("tenant:a", bundle.id()).has_value());
    EXPECT_TRUE(store->get_bundle_sync("tenant:b", bundle.id()).has_value());
    EXPECT_FALSE(store->get_bundle_sync("tenant:c", bundle.id()).has_value());

    const auto gc1 = store->collect_garbage_sync("tenant:a", {v_a1.id()});
    EXPECT_EQ(gc1.versions_removed, 1U);
    EXPECT_EQ(gc1.bundles_removed, 0U);
    EXPECT_TRUE(store->get_bundle_sync("tenant:a", bundle.id()).has_value());
    EXPECT_TRUE(store->get_bundle_sync("tenant:b", bundle.id()).has_value());

    const auto gc2 = store->collect_garbage_sync("tenant:a", {});
    EXPECT_EQ(gc2.versions_removed, 1U);
    EXPECT_EQ(gc2.bundles_removed, 0U);
    EXPECT_FALSE(store->get_bundle_sync("tenant:a", bundle.id()).has_value());
    EXPECT_TRUE(store->get_bundle_sync("tenant:b", bundle.id()).has_value());
    EXPECT_TRUE(store->get_bundle_sync(bundle.id()).has_value());

    const auto gc3 = store->collect_garbage_sync("tenant:b", {});
    EXPECT_EQ(gc3.versions_removed, 1U);
    EXPECT_EQ(gc3.bundles_removed, 1U);
    EXPECT_FALSE(store->get_bundle_sync("tenant:b", bundle.id()).has_value());
    EXPECT_FALSE(store->get_bundle_sync(bundle.id()).has_value());
    EXPECT_FALSE(store->get_version_sync(v_a2.id()).has_value());
    EXPECT_FALSE(store->get_version_sync(v_b1.id()).has_value());
}

TEST(ProgramCatalogTest, ResolveAndPinUsesSingleStorePairDoesNotHoldLockAcrossAwaitAndRespectsGc) {
    auto                  snapshot = registry();
    const auto            adm      = profile(snapshot);
    const auto            bundle   = compile(snapshot);
    auto                  backing  = std::make_shared<InMemoryProgramStore>();
    auto                  store    = std::make_shared<GatedCountingProgramStore>(backing);
    auto                  engines  = std::make_shared<EngineGenerationCache>();
    PolicySnapshotBuilder pol1;
    pol1.id("pol-1").semantic_version("1.0.0").owner_scope("tenant:catalog").admission_profile(adm).budget_ceiling(
        BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});
    PolicySnapshotBuilder pol2;
    pol2.id("pol-2").semantic_version("1.0.0").owner_scope("tenant:catalog").admission_profile(adm).budget_ceiling(
        BudgetLimits{1000, 100, 100, 1, 1, 20, 1, 1, 1});

    ProgramCatalog catalog(CatalogConfig{store, snapshot, engines, "catalog-test/v1"});
    const auto     v1 = catalog.admit(bundle, ProgramAdmission{"tenant:catalog", adm, std::move(pol1).build(), {}});
    const auto     v2 = catalog.admit(bundle, ProgramAdmission{"tenant:catalog", adm, std::move(pol2).build(), {}});
    store->reset_counts();

    asio::io_context   ioc;
    asio::steady_timer gate(ioc, std::chrono::hours(1));
    store->gate_next_get_version(v1.id(), &gate);

    std::shared_ptr<const neograph::program::detail::MaterializedProgram> p1;
    std::shared_ptr<const neograph::program::detail::MaterializedProgram> p2;
    std::optional<ProgramVersion>                                         f2;
    bool                                                                  first_done  = false;
    bool                                                                  second_done = false;

    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            p1         = co_await neograph::program::detail::CatalogRuntimeAccess::resolve_and_pin_async(
                catalog, "tenant:catalog", v1.id());
            first_done = true;
        },
        asio::detached);

    // Advance until first coroutine suspends inside get_version(v1).
    while (!store->gate_entered && ioc.run_one() > 0) {}
    ASSERT_TRUE(store->gate_entered);
    ASSERT_FALSE(first_done);

    // Concurrent resolve_and_pin and find_version must complete WITHOUT waiting for gate (lock-free across await).
    asio::co_spawn(
        ioc,
        [&]() -> asio::awaitable<void> {
            p2          = co_await neograph::program::detail::CatalogRuntimeAccess::resolve_and_pin_async(
                catalog, "tenant:catalog", v2.id());
            f2          = co_await catalog.find_version_async("tenant:catalog", v2.id());
            second_done = true;
            gate.cancel();
        },
        asio::detached);

    ioc.run();
    EXPECT_TRUE(second_done);
    EXPECT_TRUE(first_done);
    ASSERT_TRUE(p1);
    ASSERT_TRUE(p2);
    ASSERT_TRUE(f2.has_value());
    EXPECT_EQ(p1->version.id(), v1.id());
    EXPECT_EQ(p2->version.id(), v2.id());
    // 2 resolve_and_pin (1 version + 1 bundle each) + 1 find_version (1 version) = 3 version, 2 owner bundle.
    EXPECT_EQ(store->version_calls.load(), 3U);
    EXPECT_EQ(store->owner_bundle_calls.load(), 2U);
    EXPECT_EQ(store->unqualified_bundle_calls.load(), 0U);

    // After GC removes v1, resolve_and_pin returns nullptr and pin_async fails closed.
    backing->collect_garbage_sync("tenant:catalog", {v2.id()});
    asio::io_context ioc2;
    std::shared_ptr<const neograph::program::detail::MaterializedProgram> after_gc;
    bool                                                                  pin_threw = false;
    asio::co_spawn(
        ioc2,
        [&]() -> asio::awaitable<void> {
            after_gc = co_await neograph::program::detail::CatalogRuntimeAccess::resolve_and_pin_async(
                catalog, "tenant:catalog", v1.id());
            try {
                (void)co_await neograph::program::detail::CatalogRuntimeAccess::pin_async(catalog, v1);
            } catch (const ProgramDiagnosticError&) {
                pin_threw = true;
            }
        },
        asio::detached);
    ioc2.run();
    EXPECT_EQ(after_gc, nullptr);
    EXPECT_TRUE(pin_threw);
}

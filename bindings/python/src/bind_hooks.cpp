#include "json_bridge.h"
#include "interpreter_exit.h"

#include <neograph/hook.h>
#include <neograph/hook_outbox.h>
#include <neograph/hook_runtime.h>
#include <neograph/tool_effect_broker.h>
#include <neograph/tool_execution.h>

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
#include <neograph/sqlite_runtime_stores.h>
#endif

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace py = pybind11;

namespace neograph::pybind {
namespace {

class PythonHookTarget final : public Tool {
public:
    explicit PythonHookTarget(std::string name) : name_(std::move(name)) {}
    ChatTool get_definition() const override {
        ChatTool value;
        value.name = name_;
        value.description = "Python lifecycle Hook target";
        value.parameters = json{{"type", "object"}};
        return value;
    }
    std::string execute(const json&) override {
        throw std::logic_error("Python Hook targets execute only through HookExecutionBackend");
    }
    std::string get_name() const override { return name_; }
private:
    std::string name_;
};

struct PythonHookRuntimeOwner {
    std::vector<std::unique_ptr<PythonHookTarget>> targets;
    std::shared_ptr<HookRuntime> runtime;
};

std::shared_ptr<HookRuntime> make_python_hook_runtime(
    std::vector<HookDefinition> definitions,
    py::dict callbacks,
    std::uint64_t timeout_ms,
    std::shared_ptr<HookJournal> journal) {
    if (!timeout_ms) throw std::invalid_argument("Hook timeout_ms must be positive");
    if (!journal) journal = std::make_shared<InMemoryHookJournal>();
    auto owner = std::make_shared<PythonHookRuntimeOwner>();
    auto contracts = std::make_shared<std::map<std::string, HookTargetContract, std::less<>>>();

    std::map<std::string, std::set<std::string>, std::less<>> capabilities;
    std::map<std::string, ToolEffectClass, std::less<>> maximum_effect;
    for (const auto& definition : definitions) {
        const auto& data = definition.data();
        if (!callbacks.contains(py::str(data.target_id))) {
            throw std::invalid_argument("Missing Python Hook callback for target: " +
                                        data.target_id);
        }
        capabilities[data.target_id].insert(data.required_capabilities.begin(),
                                             data.required_capabilities.end());
        auto& effect = maximum_effect[data.target_id];
        if (static_cast<unsigned>(data.effect) > static_cast<unsigned>(effect))
            effect = data.effect;
    }
    for (const auto& [target, required] : capabilities) {
        owner->targets.push_back(std::make_unique<PythonHookTarget>(target));
        (*contracts)[target] = HookTargetContract{
            owner->targets.back().get(), required, maximum_effect.at(target)};
    }
    HookTargetResolver resolver = [contracts](std::string_view target)
        -> std::optional<HookTargetContract> {
        const auto found = contracts->find(std::string(target));
        if (found == contracts->end()) return std::nullopt;
        return found->second;
    };
    auto registry = std::make_shared<HookRegistry>(resolver);
    for (auto& definition : definitions) registry->admit(std::move(definition));

    auto held_callbacks = std::shared_ptr<py::dict>(
        new py::dict(std::move(callbacks)),
        &neograph::pybind::delete_with_gil<py::dict>);
    HookExecutionBackend backend =
        [held_callbacks](const HookInvocation& invocation,
                         const RuntimeEvent& event,
                         std::uint32_t attempt,
                         ToolExecutionContext) -> asio::awaitable<HookExecutionAttempt> {
        HookExecutionState state = HookExecutionState::Succeeded;
        std::string error;
        {
            py::gil_scoped_acquire acquire;
            try {
                py::object callback = (*held_callbacks)[py::str(invocation.data().target_id)];
                callback(json_to_py(invocation.data().arguments),
                         py::str(event.type()), json_to_py(event.data()));
            } catch (const py::error_already_set& exception) {
                state = HookExecutionState::Failed;
                error = exception.what();
                PyErr_Clear();
            }
        }
        const bool succeeded = state == HookExecutionState::Succeeded;
        auto receipt = HookExecutionReceipt::create(
            {invocation.id(), attempt, state,
             ExternalEffectReceipt{invocation.id(), true, succeeded,
                                   succeeded ? "python hook completed" : error},
             error});
        co_return HookExecutionAttempt{std::move(receipt), {}};
    };
    auto runner = std::make_shared<MandatoryHookRunner>(
        std::move(journal), std::move(registry), std::move(backend));
    owner->runtime = std::make_shared<HookRuntime>(
        std::move(runner), std::chrono::milliseconds(timeout_ms));
    return std::shared_ptr<HookRuntime>(owner, owner->runtime.get());
}

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
// Owns the resolved shared_ptr<Tool> handles alongside the SQLiteToolEffectBroker.
// Declaration order guarantees ~broker() finishes before ~tools(), keeping every
// bound Tool* valid until the last broker reference drops with zero reference cycles.
struct SQLiteToolEffectBrokerBundle {
    std::vector<std::shared_ptr<neograph::Tool>> tools;
    SQLiteToolEffectBroker broker;

    SQLiteToolEffectBrokerBundle(std::string database_path,
                                 std::vector<std::shared_ptr<neograph::Tool>> held_tools,
                                 std::vector<SQLiteToolExecutableBinding> bindings)
        : tools(std::move(held_tools)),
          broker(std::move(database_path), std::move(bindings)) {}
};

std::shared_ptr<SQLiteToolEffectBroker> make_sqlite_tool_effect_broker(
    std::string database_path,
    py::handle bindings_obj) {
    std::vector<std::shared_ptr<neograph::Tool>> held_tools;
    std::vector<SQLiteToolExecutableBinding> bindings;

    auto add_binding = [&](py::handle tool_obj, py::handle exec_obj) {
        auto shared = resolve_python_tool_shared(tool_obj, /*require_stable_identity=*/true);
        std::string exec_id = exec_obj.cast<std::string>();
        bindings.push_back(SQLiteToolExecutableBinding{shared.get(), std::move(exec_id)});
        held_tools.push_back(std::move(shared));
    };

    if (py::isinstance<py::dict>(bindings_obj)) {
        for (const auto& item : py::reinterpret_borrow<py::dict>(bindings_obj)) {
            add_binding(item.first, item.second);
        }
    } else {
        for (const auto& entry : bindings_obj) {
            py::sequence pair = py::reinterpret_borrow<py::sequence>(entry);
            if (py::len(pair) != 2) {
                throw py::value_error(
                    "Each tool binding must be a (tool, executable_id) 2-tuple");
            }
            add_binding(pair[0], pair[1]);
        }
    }

    // Keep the GIL held during construction: SQLiteToolEffectBroker calls
    // tool->get_name(), which invokes Python on PyToolOwner instances.
    auto bundle = std::make_shared<SQLiteToolEffectBrokerBundle>(
        std::move(database_path), std::move(held_tools), std::move(bindings));
    return std::shared_ptr<SQLiteToolEffectBroker>(bundle, &bundle->broker);
}
#endif

}  // namespace

void init_hooks(py::module_& m) {
    py::enum_<HookPhase>(m, "HookPhase")
        .value("MessageAdmitted", HookPhase::MessageAdmitted)
        .value("BeforeProviderRequest", HookPhase::BeforeProviderRequest)
        .value("AfterProviderResponse", HookPhase::AfterProviderResponse)
        .value("BeforeToolExecution", HookPhase::BeforeToolExecution)
        .value("AfterToolExecution", HookPhase::AfterToolExecution)
        .value("CheckpointPublished", HookPhase::CheckpointPublished)
        .value("BeforeTerminalPublication", HookPhase::BeforeTerminalPublication)
        .value("RunFailed", HookPhase::RunFailed)
        .value("RunCancelled", HookPhase::RunCancelled);
    py::enum_<HookDelivery>(m, "HookDelivery")
        .value("BlockingMandatory", HookDelivery::BlockingMandatory)
        .value("DurableObservational", HookDelivery::DurableObservational);
    py::enum_<HookFailureMode>(m, "HookFailureMode")
        .value("FailClosed", HookFailureMode::FailClosed)
        .value("Continue", HookFailureMode::Continue);
    py::enum_<HookIdempotency>(m, "HookIdempotency")
        .value("Idempotent", HookIdempotency::Idempotent)
        .value("NonIdempotent", HookIdempotency::NonIdempotent);
    py::enum_<HookPredicateKind>(m, "HookPredicateKind")
        .value("True", HookPredicateKind::True)
        .value("All", HookPredicateKind::All)
        .value("Any", HookPredicateKind::Any)
        .value("Not", HookPredicateKind::Not)
        .value("Equals", HookPredicateKind::Equals)
        .value("Exists", HookPredicateKind::Exists);
    py::enum_<RuntimeEventField>(m, "RuntimeEventField")
        .value("Type", RuntimeEventField::Type)
        .value("OwnerScope", RuntimeEventField::OwnerScope)
        .value("RunId", RuntimeEventField::RunId)
        .value("DataPointer", RuntimeEventField::DataPointer);
    py::enum_<HookInputMapperKind>(m, "HookInputMapperKind")
        .value("JsonPointer", HookInputMapperKind::JsonPointer)
        .value("Template", HookInputMapperKind::Template)
        .value("HostMapper", HookInputMapperKind::HostMapper);
    py::enum_<ToolEffectClass>(m, "ToolEffectClass")
        .value("Unknown", ToolEffectClass::Unknown)
        .value("ReadOnly", ToolEffectClass::ReadOnly)
        .value("ExternalRead", ToolEffectClass::ExternalRead)
        .value("WorkspaceWrite", ToolEffectClass::WorkspaceWrite)
        .value("ExternalWrite", ToolEffectClass::ExternalWrite);

    py::class_<HookPredicate>(m, "HookPredicate")
        .def(py::init<>())
        .def_readwrite("kind", &HookPredicate::kind)
        .def_readwrite("field", &HookPredicate::field)
        .def_readwrite("pointer", &HookPredicate::pointer)
        .def_property("value",
            [](const HookPredicate& value) { return json_to_py(value.value); },
            [](HookPredicate& value, py::object input) { value.value = py_to_json(input); })
        .def_readwrite("children", &HookPredicate::children);
    py::class_<HookInputMapper>(m, "HookInputMapper")
        .def(py::init<>())
        .def_readwrite("kind", &HookInputMapper::kind)
        .def_readwrite("json_pointer", &HookInputMapper::json_pointer)
        .def_property("value_template",
            [](const HookInputMapper& value) { return json_to_py(value.value_template); },
            [](HookInputMapper& value, py::object input) {
                value.value_template = py_to_json(input);
            })
        .def_readwrite("host_mapper_id", &HookInputMapper::host_mapper_id);
    py::class_<HookDefinitionData>(m, "HookDefinitionData")
        .def(py::init<>())
        .def_readwrite("definition_id", &HookDefinitionData::definition_id)
        .def_readwrite("priority", &HookDefinitionData::priority)
        .def_readwrite("phase", &HookDefinitionData::phase)
        .def_readwrite("delivery", &HookDefinitionData::delivery)
        .def_readwrite("failure_mode", &HookDefinitionData::failure_mode)
        .def_readwrite("idempotency", &HookDefinitionData::idempotency)
        .def_readwrite("effect", &HookDefinitionData::effect)
        .def_readwrite("target_id", &HookDefinitionData::target_id)
        .def_readwrite("required_capabilities", &HookDefinitionData::required_capabilities)
        .def_readwrite("predicate", &HookDefinitionData::predicate)
        .def_readwrite("input_mapper", &HookDefinitionData::input_mapper);
    py::class_<HookDefinition> definition(m, "HookDefinition");
    definition.def_static("create", &HookDefinition::create)
        .def_static("parse", &HookDefinition::parse)
        .def_property_readonly("id", &HookDefinition::id)
        .def_property_readonly("data", &HookDefinition::data)
        .def("serialize_canonical", &HookDefinition::serialize_canonical);

    py::class_<HookRuntime, std::shared_ptr<HookRuntime>>(m, "HookRuntime");
    py::register_exception<HookBoundaryBlocked>(m, "HookBoundaryBlocked");
    // Registered after the plain translator, so pybind11 tries it first: the
    // Python exception keeps the typed fields of the C++ one, invocation_id
    // and state ("failed", "timed_out", ...), as a Python tool or caller
    // needs them to tell which Hook blocked and why.
    py::register_exception_translator([](std::exception_ptr pointer) {
        if (!pointer) return;
        try {
            std::rethrow_exception(pointer);
        } catch (const HookBoundaryBlocked& error) {
            try {
                py::object type = py::module_::import("neograph_engine._neograph")
                                      .attr("HookBoundaryBlocked");
                py::object instance = type(py::str(error.what()));
                instance.attr("invocation_id") = py::str(error.invocation_id());
                instance.attr("state") = py::str(std::string(to_string(error.state())));
                PyErr_SetObject(type.ptr(), instance.ptr());
            } catch (py::error_already_set& failure) {
                failure.restore();
            }
        }
    });
    m.def("create_hook_runtime", &make_python_hook_runtime,
          py::arg("definitions"), py::arg("callbacks"),
          py::arg("timeout_ms") = 30'000,
          py::arg("journal") = nullptr,
          "Create a mandatory lifecycle Hook runtime backed by Python callbacks "
          "and an optional HookJournal (defaults to InMemoryHookJournal; pass "
          "SQLiteHookJournal for durable write-ahead outbox persistence).");

    py::enum_<HookExecutionState>(m, "HookExecutionState")
        .value("Triggered", HookExecutionState::Triggered)
        .value("Pending", HookExecutionState::Pending)
        .value("Dispatched", HookExecutionState::Dispatched)
        .value("Succeeded", HookExecutionState::Succeeded)
        .value("Failed", HookExecutionState::Failed)
        .value("TimedOut", HookExecutionState::TimedOut)
        .value("ReconciliationRequired", HookExecutionState::ReconciliationRequired)
        .value("Cancelled", HookExecutionState::Cancelled);

    py::class_<ExternalEffectReceipt>(m, "ExternalEffectReceipt")
        .def(py::init<>())
        .def_readwrite("receipt_id", &ExternalEffectReceipt::receipt_id)
        .def_readwrite("outcome_known", &ExternalEffectReceipt::outcome_known)
        .def_readwrite("succeeded", &ExternalEffectReceipt::succeeded)
        .def_readwrite("detail", &ExternalEffectReceipt::detail);

    py::class_<HookExecutionReceipt>(m, "HookExecutionReceipt")
        .def_property_readonly("id", &HookExecutionReceipt::id)
        .def_property_readonly("invocation_id",
            [](const HookExecutionReceipt& r) { return r.data().invocation_id; })
        .def_property_readonly("attempt",
            [](const HookExecutionReceipt& r) { return r.data().attempt; })
        .def_property_readonly("state",
            [](const HookExecutionReceipt& r) { return r.data().state; })
        .def_property_readonly("external_effect",
            [](const HookExecutionReceipt& r) { return r.data().external_effect; })
        .def_property_readonly("error",
            [](const HookExecutionReceipt& r) { return r.data().error; })
        .def("serialize_canonical", &HookExecutionReceipt::serialize_canonical);

    py::class_<HookOutboxEntry>(m, "HookOutboxEntry")
        .def_property_readonly("id", &HookOutboxEntry::id)
        .def_property_readonly("invocation_id",
            [](const HookOutboxEntry& e) { return e.data().invocation.id(); })
        .def_property_readonly("target_id",
            [](const HookOutboxEntry& e) { return e.data().invocation.data().target_id; })
        .def_property_readonly("event_id",
            [](const HookOutboxEntry& e) { return e.data().event.id(); })
        .def_property_readonly("event_type",
            [](const HookOutboxEntry& e) { return e.data().event.type(); })
        .def_property_readonly("state",
            [](const HookOutboxEntry& e) { return e.data().state; })
        .def_property_readonly("attempt_count",
            [](const HookOutboxEntry& e) { return e.data().attempt_count; })
        .def_property_readonly("max_attempts",
            [](const HookOutboxEntry& e) { return e.data().max_attempts; })
        .def_property_readonly("fencing_token",
            [](const HookOutboxEntry& e) { return e.data().fencing_token; })
        .def_property_readonly("receipt",
            [](const HookOutboxEntry& e) { return e.data().receipt; })
        .def("serialize_canonical", &HookOutboxEntry::serialize_canonical);

    py::class_<HookJournal, std::shared_ptr<HookJournal>>(m, "HookJournal",
        "Durable write-ahead journal base for MandatoryHookRunner.")
        .def("pending",
             [](const HookJournal& self) {
                 py::gil_scoped_release release;
                 return self.pending();
             })
        .def("reconciliation_required",
             [](const HookJournal& self) {
                 py::gil_scoped_release release;
                 return self.reconciliation_required();
             })
        .def("get",
             [](const HookJournal& self, const std::string& invocation_id) {
                 py::gil_scoped_release release;
                 return self.get(invocation_id);
             },
             py::arg("invocation_id"));

    py::class_<InMemoryHookJournal, HookJournal, std::shared_ptr<InMemoryHookJournal>>(
        m, "InMemoryHookJournal",
        "In-process ephemeral HookJournal.")
        .def(py::init<>());

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
    py::class_<SQLiteHookJournal, HookJournal, std::shared_ptr<SQLiteHookJournal>>(
        m, "SQLiteHookJournal",
        "Durable SQLite write-ahead outbox journal for create_hook_runtime(..., journal=...).")
        .def(py::init([](const std::string& database_path) {
                 py::gil_scoped_release release;
                 return std::make_shared<SQLiteHookJournal>(database_path);
             }),
             py::arg("database_path"));
#endif

    py::class_<ToolEffectGrantIdentity>(m, "ToolEffectGrantIdentity",
        "Host grant identity attached to mediated tool dispatches when using "
        "SQLiteToolEffectBroker.")
        .def(py::init([](std::string program_version_id,
                         std::string operation_id,
                         std::string grant_id,
                         std::uint64_t attempt,
                         std::string binding_fingerprint) {
                 ToolEffectGrantIdentity identity;
                 identity.program_version_id = std::move(program_version_id);
                 identity.operation_id = std::move(operation_id);
                 identity.grant_id = std::move(grant_id);
                 identity.attempt = attempt;
                 identity.binding_fingerprint = std::move(binding_fingerprint);
                 return identity;
             }),
             py::arg("program_version_id") = "",
             py::arg("operation_id") = "",
             py::arg("grant_id") = "",
             py::arg("attempt") = 0,
             py::arg("binding_fingerprint") = "")
        .def_readwrite("program_version_id", &ToolEffectGrantIdentity::program_version_id)
        .def_readwrite("operation_id", &ToolEffectGrantIdentity::operation_id)
        .def_readwrite("grant_id", &ToolEffectGrantIdentity::grant_id)
        .def_readwrite("attempt", &ToolEffectGrantIdentity::attempt)
        .def_readwrite("binding_fingerprint", &ToolEffectGrantIdentity::binding_fingerprint);

    py::class_<ToolEffectBroker, std::shared_ptr<ToolEffectBroker>>(
        m, "ToolEffectBroker",
        "Host-owned write-ahead broker base for mediated tool effects.");

#ifdef NEOGRAPH_PYBIND_HAS_SQLITE
    py::class_<SQLiteToolEffectBroker, ToolEffectBroker, std::shared_ptr<SQLiteToolEffectBroker>>(
        m, "SQLiteToolEffectBroker",
        "Durable write-ahead SQLite ToolEffectBroker preserving exact Tool* "
        "bindings for Python Tool/AsyncTool instances and native MCPTools.")
        .def(py::init(&make_sqlite_tool_effect_broker),
             py::arg("database_path"),
             py::arg("bindings"),
             "Create a durable SQLite ToolEffectBroker. `bindings` is a dict "
             "{tool: executable_id} or iterable of (tool, executable_id) pairs.");
#endif
}

}  // namespace neograph::pybind

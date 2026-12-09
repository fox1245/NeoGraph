#include <neograph/program/invocation.h>

#include "canonical_emit.h"
#include "canonical_json.h"
#include "../core/json_builder.h"
#include "node_retry_budget.h"
#include "record_v3_schema.h"
#include "record_v3_typed.h"

#include <limits>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace neograph::program {
namespace {
constexpr std::string_view INVOCATION_FORMAT = detail::kRunInvocationFormat;
constexpr std::string_view TERMINAL_FORMAT = "neograph-program-invocation-terminal";

std::string required_string(const json& value, std::string_view field) {
    const std::string key(field);
    if (!value.contains(key) || !value[key].is_string()) {
        throw std::invalid_argument("Invocation field '" + key + "' must be a string");
    }
    return value[key].get<std::string>();
}

std::uint64_t required_unsigned(const json& value, std::string_view field) {
    const std::string key(field);
    if (!value.contains(key) || !value[key].is_number_unsigned()) {
        throw std::invalid_argument("Invocation field '" + key + "' must be unsigned");
    }
    return value[key].get<std::uint64_t>();
}

std::uint32_t required_u32(const json& value, std::string_view field) {
    const auto number = required_unsigned(value, field);
    if (number > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("Invocation field '" + std::string(field) +
                                    "' exceeds uint32 range");
    }
    return static_cast<std::uint32_t>(number);
}

json required_value(const json& value, std::string_view field) {
    const std::string key(field);
    if (!value.contains(key)) {
        throw std::invalid_argument("Invocation field '" + key + "' is required");
    }
    return value[key];
}

// Invocation objects are written directly via MeasuredCanonicalJsonWriter.
using Builder = ::neograph::detail::JsonBuilder;

RunBudget decode_budget(const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Invocation budget must be an object");
    detail::reject_unknown_fields(value,
                                  "Invocation budget",
                                  {"wall_time_ms",
                                   "model_tokens",
                                   "monetary_microunits",
                                   "max_concurrency",
                                   "max_program_operations",
                                   "max_core_steps",
                                   "max_dynamic_compiles",
                                   "max_child_depth",
                                   "max_total_children",
                                   "max_node_retries"});
    RunBudget budget{required_unsigned(value, "wall_time_ms"),
                     required_unsigned(value, "model_tokens"),
                     required_unsigned(value, "monetary_microunits"),
                     required_u32(value, "max_concurrency"),
                     required_unsigned(value, "max_program_operations"),
                     required_unsigned(value, "max_core_steps"),
                     required_unsigned(value, "max_dynamic_compiles"),
                     required_u32(value, "max_child_depth"),
                     required_unsigned(value, "max_total_children")};
    budget.max_node_retries = detail::decode_node_retries(value);
    return budget;
}

json encode_artifact(const InvocationArtifactReference& artifact) {
    Builder j;
    auto*   value = j.object({{"artifact_identity", j.make(artifact.artifact_identity)},
                              {"uri", j.make(artifact.uri)},
                              {"media_type", j.make(artifact.media_type)},
                              {"size_bytes", j.make(artifact.size_bytes)}});
    return std::move(j).finish(value);
}

InvocationArtifactReference decode_artifact(const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Invocation artifact must be an object");
    detail::reject_unknown_fields(
        value, "Invocation artifact", {"artifact_identity", "uri", "media_type", "size_bytes"});
    return InvocationArtifactReference{required_string(value, "artifact_identity"),
                                       required_string(value, "uri"),
                                       required_string(value, "media_type"),
                                       required_unsigned(value, "size_bytes")};
}

void validate_invocation_fields(const RunInvocation& invocation) {
    if (invocation.protocol_revision != RunInvocation::PROTOCOL_REVISION) {
        throw std::invalid_argument("Unsupported RunInvocation protocol revision");
    }
    detail::validate_token(invocation.owner_scope, "RunInvocation owner_scope");
    detail::validate_token(invocation.agent_id, "RunInvocation agent_id");
    detail::validate_token(invocation.program_version_id, "RunInvocation program_version_id");
    detail::validate_token(invocation.run_id, "RunInvocation run_id");
    if (!invocation.parent_run_id.empty()) {
        detail::validate_token(invocation.parent_run_id, "RunInvocation parent_run_id");
    }
    if (invocation.message_sequence == 0) {
        throw std::invalid_argument("RunInvocation message_sequence must start at one");
    }
    detail::validate_token(invocation.idempotency_key, "RunInvocation idempotency_key");
    detail::validate_token(invocation.correlation_id, "RunInvocation correlation_id");
    if (invocation.artifact) {
        detail::validate_token(invocation.artifact->artifact_identity, "RunInvocation artifact_identity");
        detail::validate_token(invocation.artifact->uri, "RunInvocation artifact uri");
        detail::validate_token(invocation.artifact->media_type, "RunInvocation artifact media_type");
    }
    if (invocation.selected_activation &&
        (invocation.selected_activation->owner_scope() != invocation.owner_scope ||
         invocation.selected_activation->active_version_id() != invocation.program_version_id ||
         !invocation.parent_run_id.empty())) {
        throw std::invalid_argument(
            "RunInvocation activation must bind its exact top-level owner and version");
    }
}

void append_artifact_json(detail::MeasuredCanonicalJsonWriter&  w,
                          const InvocationArtifactReference& artifact) {
    w.open_object();
    w.key("artifact_identity");
    w.str(artifact.artifact_identity);
    w.comma_key("media_type");
    w.str(artifact.media_type);
    w.comma_key("size_bytes");
    w.u64(artifact.size_bytes);
    w.comma_key("uri");
    w.str(artifact.uri);
    w.close_object();
}

void emit_invocation_object(detail::MeasuredCanonicalJsonWriter& w,
                            const RunInvocation&                 invocation,
                            std::optional<std::string_view>      format_value,
                            std::optional<std::string_view>      id_value,
                            std::optional<std::string_view>      idempotency_key_value,
                            std::optional<std::uint32_t>         version_value,
                            std::size_t*                         out_after_correlation,
                            std::size_t*                         out_before_close,
                            std::size_t*                         out_input_charge) {
    w.open_object();
    w.key("agent_id");
    w.str(invocation.agent_id);
    w.comma_key("artifact");
    if (invocation.artifact) append_artifact_json(w, *invocation.artifact);
    else w.null_val();
    w.comma_key("budget");
    detail::append_canonical_budget(w, invocation.budget);
    w.comma_key("correlation_id");
    w.str(invocation.correlation_id);
    if (out_after_correlation) *out_after_correlation = w.out.size();
    if (format_value) {
        w.comma_key("format");
        w.ascii_str(*format_value);
    }
    if (id_value) {
        w.comma_key("id");
        w.str(*id_value);
    }
    if (idempotency_key_value) {
        w.comma_key("idempotency_key");
        w.str(*idempotency_key_value);
    }
    w.comma_key("input");
    const std::size_t before_input = w.charge;
    w.subvalue(invocation.input);
    if (out_input_charge) *out_input_charge = w.charge - before_input;
    w.comma_key("message_sequence");
    w.u64(invocation.message_sequence);
    w.comma_key("owner_scope");
    w.str(invocation.owner_scope);
    w.comma_key("parent_run_id");
    w.str(invocation.parent_run_id);
    w.comma_key("program_version_id");
    w.str(invocation.program_version_id);
    w.comma_key("protocol_revision");
    w.u64(invocation.protocol_revision);
    w.comma_key("run_id");
    w.str(invocation.run_id);
    if (invocation.selected_activation) {
        w.comma_key("selected_activation");
        w.splice_canonical_text(invocation.selected_activation->serialize_canonical());
    }
    if (out_before_close) *out_before_close = w.out.size();
    if (version_value) {
        w.comma_key("storage_schema_version");
        w.u64(*version_value);
    }
    w.close_object();
}

void compute_invocation_canonical(const RunInvocation&                    invocation,
                                  std::string&                            out_bytes,
                                  neograph::detail::CanonicalTextMeasure& out_measure,
                                  std::size_t&                            out_input_charge) {
    validate_invocation_fields(invocation);
    detail::MeasuredCanonicalJsonWriter pw(512);
    std::size_t                         after_corr   = 0;
    std::size_t                         before_close = 0;
    std::size_t                         input_charge = 0;
    emit_invocation_object(pw, invocation, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                           &after_corr, &before_close, &input_charge);
    const std::string identity = detail::sha256_identity("program-run-invocation/v1", pw.out);

    detail::CanonicalJsonWriter mid(192);
    mid.comma_key("format");
    mid.ascii_str(INVOCATION_FORMAT);
    mid.comma_key("id");
    mid.ascii_str(identity);
    mid.comma_key("idempotency_key");
    mid.str(invocation.idempotency_key);

    detail::CanonicalJsonWriter tail(32);
    tail.comma_key("storage_schema_version");
    tail.u64(RunInvocation::STORAGE_SCHEMA_VERSION);

    pw.add_charge(mid.charge);
    pw.add_charge(tail.charge);

    std::string assembled;
    assembled.reserve(pw.out.size() + mid.out.size() + tail.out.size());
    assembled.append(pw.out.data(), after_corr);
    assembled.append(mid.out);
    assembled.append(pw.out.data() + after_corr, before_close - after_corr);
    assembled.append(tail.out);
    assembled.push_back('}');
    if (assembled.capacity() - assembled.size() > assembled.size()) assembled.shrink_to_fit();

    out_bytes        = std::move(assembled);
    out_measure      = pw.measure();
    out_input_charge = input_charge;
}

std::string compute_invocation_digest(const RunInvocation& invocation) {
    validate_invocation_fields(invocation);
    const auto& schema = detail::record_v3::schema_data();
    const auto* fmt    = detail::record_v3::find_format(schema, INVOCATION_FORMAT);
    const auto* table  = (fmt != nullptr)
                             ? detail::record_v3::find_table(
                                   schema, fmt->code, RunInvocation::STORAGE_SCHEMA_VERSION)
                             : nullptr;
    if (fmt == nullptr || table == nullptr || !fmt->own_id || fmt->preamble.empty() ||
        fmt->content_domain.empty()) {
        throw std::logic_error("RunInvocation schema lacks a content digest domain");
    }
    if (schema.format_member == "format" && fmt->version_member == "storage_schema_version") {
        detail::MeasuredCanonicalJsonWriter dw(512);
        emit_invocation_object(dw, invocation, fmt->format, std::nullopt,
                               invocation.idempotency_key, table->storage_schema_version, nullptr,
                               nullptr, nullptr);
        return detail::sha256_identity(fmt->preamble, fmt->content_domain, dw.out);
    }
    Builder j;
    auto*   value = j.object(
        {{schema.format_member, j.make(fmt->format)},
         {fmt->version_member, j.make(table->storage_schema_version)},
         {"protocol_revision", j.make(invocation.protocol_revision)},
         {"owner_scope", j.make(invocation.owner_scope)},
         {"agent_id", j.make(invocation.agent_id)},
         {"program_version_id", j.make(invocation.program_version_id)},
         {"run_id", j.make(invocation.run_id)},
         {"parent_run_id", j.make(invocation.parent_run_id)},
         {"input", j.make(invocation.input)},
         {"message_sequence", j.make(invocation.message_sequence)},
         {"idempotency_key", j.make(invocation.idempotency_key)},
         {"correlation_id", j.make(invocation.correlation_id)},
         {"artifact",
          invocation.artifact ? j.make(encode_artifact(*invocation.artifact)) : j.make(nullptr)}});
    j.set(value, "budget",
          j.make(detail::parse_json_strict([&]() {
              detail::CanonicalJsonWriter bw(256);
              detail::append_canonical_budget(bw, invocation.budget);
              return bw.out;
          }())));
    if (invocation.selected_activation) {
        j.set(value, "selected_activation",
              j.make(detail::ProgramActivationAccess::to_json(*invocation.selected_activation)));
    }
    return detail::sha256_identity(
        fmt->preamble, fmt->content_domain,
        detail::canonical_json_bytes(std::move(j).finish(value)));
}

void validate_diagnostic(const InvocationDiagnostic& diagnostic) {
    detail::validate_token(diagnostic.code, "Invocation diagnostic code");
    detail::validate_utf8(diagnostic.message);
    const auto canonical = std::string(to_string(diagnostic.severity));
    if (diagnostic.severity == InvocationDiagnosticSeverity::Unknown) {
        if (diagnostic.severity_value.empty()) {
            throw std::invalid_argument("Unknown invocation diagnostic severity must preserve its value");
        }
        detail::validate_token(diagnostic.severity_value, "Invocation diagnostic severity");
    } else if (!diagnostic.severity_value.empty() && diagnostic.severity_value != canonical) {
        throw std::invalid_argument("Invocation diagnostic severity value does not match severity");
    }
    (void)detail::canonical_json_bytes(diagnostic.witness);
}

json diagnostic_json(const InvocationDiagnostic& diagnostic) {
    validate_diagnostic(diagnostic);
    const auto severity = diagnostic.severity == InvocationDiagnosticSeverity::Unknown
                              ? diagnostic.severity_value
                              : std::string(to_string(diagnostic.severity));
    return json{{"code", diagnostic.code},
                {"message", diagnostic.message},
                {"severity", severity},
                {"blocking", diagnostic.blocking},
                {"witness", diagnostic.witness}};
}

InvocationDiagnostic diagnostic_from_json(const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Invocation diagnostic must be an object");
    detail::reject_unknown_fields(value,
                                  "Invocation diagnostic",
                                  {"code", "message", "severity", "blocking", "witness"});
    InvocationDiagnostic diagnostic;
    diagnostic.code = required_string(value, "code");
    diagnostic.message = required_string(value, "message");
    diagnostic.severity_value = required_string(value, "severity");
    diagnostic.severity = invocation_diagnostic_severity_from_string(diagnostic.severity_value);
    diagnostic.blocking = required_value(value, "blocking").is_boolean()
                              ? required_value(value, "blocking").get<bool>()
                              : throw std::invalid_argument("Invocation diagnostic blocking must be boolean");
    diagnostic.witness = required_value(value, "witness");
    validate_diagnostic(diagnostic);
    return diagnostic;
}

json terminal_json(const InvocationTerminal& terminal) {
    std::string status_value = terminal.status_value;
    if (terminal.status != InvocationTerminalStatus::Unknown && status_value == "unknown") {
        status_value = std::string(to_string(terminal.status));
    }
    if (status_value.empty()) {
        throw std::invalid_argument("Invocation terminal status value must not be empty");
    }
    detail::validate_token(status_value, "Invocation terminal status");
    const auto parsed = invocation_terminal_status_from_string(status_value);
    if (parsed != terminal.status) {
        throw std::invalid_argument("Invocation terminal status does not match status value");
    }
    json diagnostics = json::array();
    for (const auto& diagnostic : terminal.diagnostics) diagnostics.push_back(diagnostic_json(diagnostic));
    (void)detail::canonical_json_bytes(terminal.output);
    return json{{"format", std::string(TERMINAL_FORMAT)},
                {"storage_schema_version", InvocationTerminal::STORAGE_SCHEMA_VERSION},
                {"status", status_value},
                {"diagnostics", diagnostics},
                {"output", terminal.output}};
}

InvocationTerminal terminal_from_json(const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Invocation terminal must be an object");
    detail::reject_unknown_fields(
        value, "Invocation terminal", {"format", "storage_schema_version", "status", "diagnostics", "output"});
    if (required_string(value, "format") != TERMINAL_FORMAT ||
        required_u32(value, "storage_schema_version") != InvocationTerminal::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Unsupported invocation terminal format or schema version");
    }
    InvocationTerminal terminal;
    terminal.status_value = required_string(value, "status");
    terminal.status = invocation_terminal_status_from_string(terminal.status_value);
    const auto& diagnostics = required_value(value, "diagnostics");
    if (!diagnostics.is_array()) throw std::invalid_argument("Invocation terminal diagnostics must be an array");
    for (const auto& diagnostic : diagnostics) terminal.diagnostics.push_back(diagnostic_from_json(diagnostic));
    terminal.output = required_value(value, "output");
    (void)terminal_json(terminal);
    return terminal;
}

RunInvocation seal_unwrapped_invocation(std::uint32_t                   storage_schema_version,
                                        RunInvocation                   invocation,
                                        const std::optional<json>&      raw_activation,
                                        std::optional<std::string_view> stored_id) {
    if (storage_schema_version != RunInvocation::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Unsupported RunInvocation format or schema version");
    }
    if (raw_activation.has_value()) {
        invocation.selected_activation =
            detail::ProgramActivationAccess::parse_json(*raw_activation);
    }
    invocation.validate();
    if (!stored_id.has_value()) {
        throw std::invalid_argument("Invocation field 'id' must be a string");
    }
    if (invocation.canonical_identity() != *stored_id) {
        throw std::invalid_argument("RunInvocation id does not match its canonical payload");
    }
    return invocation;
}

RunInvocation invocation_from_json(const json& value) {
    if (!value.is_object()) throw std::invalid_argument("RunInvocation must be an object");
    detail::reject_unknown_fields(value,
                                  "Stored RunInvocation",
                                  {"format",
                                   "storage_schema_version",
                                   "id",
                                   "protocol_revision",
                                   "owner_scope",
                                   "agent_id",
                                   "program_version_id",
                                   "run_id",
                                   "parent_run_id",
                                   "budget",
                                   "input",
                                   "message_sequence",
                                   "idempotency_key",
                                   "correlation_id",
                                   "artifact",
                                   "selected_activation"});
    if (required_string(value, "format") != INVOCATION_FORMAT) {
        throw std::invalid_argument("Unsupported RunInvocation format or schema version");
    }
    const auto version = required_u32(value, "storage_schema_version");
    if (version != RunInvocation::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Unsupported RunInvocation format or schema version");
    }
    RunInvocation invocation;
    invocation.protocol_revision  = required_u32(value, "protocol_revision");
    invocation.owner_scope        = required_string(value, "owner_scope");
    invocation.agent_id           = required_string(value, "agent_id");
    invocation.program_version_id = required_string(value, "program_version_id");
    invocation.run_id             = required_string(value, "run_id");
    invocation.parent_run_id      = required_string(value, "parent_run_id");
    invocation.budget             = decode_budget(required_value(value, "budget"));
    invocation.input              = required_value(value, "input");
    invocation.message_sequence   = required_unsigned(value, "message_sequence");
    invocation.idempotency_key    = required_string(value, "idempotency_key");
    invocation.correlation_id     = required_string(value, "correlation_id");
    const auto& artifact          = required_value(value, "artifact");
    if (!artifact.is_null()) invocation.artifact = decode_artifact(artifact);
    std::optional<json> raw_activation;
    if (value.contains("selected_activation")) {
        raw_activation = value.at("selected_activation");
    }
    const std::optional<std::string> stored_id =
        (value.contains("id") && value["id"].is_string())
            ? std::optional<std::string>(value["id"].get<std::string>())
            : std::nullopt;
    return seal_unwrapped_invocation(version, std::move(invocation), raw_activation, stored_id);
}

}  // namespace

std::string_view to_string(InvocationTerminalStatus status) noexcept {
    switch (status) {
        case InvocationTerminalStatus::Unknown:
            return "unknown";
        case InvocationTerminalStatus::Completed:
            return "completed";
        case InvocationTerminalStatus::Failed:
            return "failed";
        case InvocationTerminalStatus::Interrupted:
            return "interrupted";
        case InvocationTerminalStatus::Cancelled:
            return "cancelled";
        case InvocationTerminalStatus::BudgetExhausted:
            return "budget_exhausted";
        case InvocationTerminalStatus::TimedOut:
            return "timed_out";
    }
    return "unknown";
}

InvocationTerminalStatus invocation_terminal_status_from_string(std::string_view value) noexcept {
    if (value == "completed") return InvocationTerminalStatus::Completed;
    if (value == "failed") return InvocationTerminalStatus::Failed;
    if (value == "interrupted") return InvocationTerminalStatus::Interrupted;
    if (value == "cancelled") return InvocationTerminalStatus::Cancelled;
    if (value == "budget_exhausted") return InvocationTerminalStatus::BudgetExhausted;
    if (value == "timed_out") return InvocationTerminalStatus::TimedOut;
    return InvocationTerminalStatus::Unknown;
}

bool invocation_terminal_status_succeeded(InvocationTerminalStatus status) noexcept {
    return status == InvocationTerminalStatus::Completed;
}

bool invocation_terminal_status_failed(InvocationTerminalStatus status) noexcept {
    return status != InvocationTerminalStatus::Completed;
}

std::string_view to_string(InvocationDiagnosticSeverity severity) noexcept {
    switch (severity) {
        case InvocationDiagnosticSeverity::Unknown:
            return "unknown";
        case InvocationDiagnosticSeverity::Error:
            return "error";
        case InvocationDiagnosticSeverity::Warning:
            return "warning";
        case InvocationDiagnosticSeverity::Info:
            return "info";
    }
    return "unknown";
}

InvocationDiagnosticSeverity invocation_diagnostic_severity_from_string(std::string_view value) noexcept {
    if (value == "error") return InvocationDiagnosticSeverity::Error;
    if (value == "warning") return InvocationDiagnosticSeverity::Warning;
    if (value == "info") return InvocationDiagnosticSeverity::Info;
    return InvocationDiagnosticSeverity::Unknown;
}

InvocationTerminal InvocationTerminal::create(std::string value,
                                              json output,
                                              std::vector<InvocationDiagnostic> diagnostics) {
    InvocationTerminal terminal;
    terminal.status_value = std::move(value);
    terminal.status = invocation_terminal_status_from_string(terminal.status_value);
    terminal.output = std::move(output);
    terminal.diagnostics = std::move(diagnostics);
    (void)terminal_json(terminal);
    return terminal;
}

InvocationTerminal InvocationTerminal::parse(std::string_view stored_bytes) {
    try {
        return terminal_from_json(detail::parse_json_strict(stored_bytes));
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::string("Invalid stored InvocationTerminal JSON: ") + error.what());
    }
}

bool InvocationTerminal::succeeded() const noexcept {
    return status == InvocationTerminalStatus::Completed &&
           (status_value.empty() || status_value == "unknown" || status_value == "completed");
}

bool InvocationTerminal::failed() const noexcept {
    return !succeeded();
}

std::string InvocationTerminal::serialize_canonical() const {
    return detail::canonical_json_bytes(terminal_json(*this));
}

void to_json(json& value, const InvocationDiagnostic& diagnostic) { value = diagnostic_json(diagnostic); }

void from_json(const json& value, InvocationDiagnostic& diagnostic) {
    diagnostic = diagnostic_from_json(value);
}

void to_json(json& value, const InvocationTerminal& terminal) { value = terminal_json(terminal); }
void from_json(const json& value, InvocationTerminal& terminal) {
    terminal = terminal_from_json(value);
}

void to_json(json& value, const InvocationArtifactReference& artifact) {
    detail::validate_token(artifact.artifact_identity, "Invocation artifact_identity");
    detail::validate_token(artifact.uri, "Invocation artifact uri");
    detail::validate_token(artifact.media_type, "Invocation artifact media_type");
    value = encode_artifact(artifact);
}

void from_json(const json& value, InvocationArtifactReference& artifact) {
    artifact = decode_artifact(value);
    detail::validate_token(artifact.artifact_identity, "Invocation artifact_identity");
    detail::validate_token(artifact.uri, "Invocation artifact uri");
    detail::validate_token(artifact.media_type, "Invocation artifact media_type");
}

void to_json(json& value, const RunInvocation& invocation) {
    value = detail::parse_json_strict(invocation.serialize_canonical());
}

void from_json(const json& value, RunInvocation& invocation) {
    invocation = invocation_from_json(value);
}


void RunInvocation::validate() const {
    validate_invocation_fields(*this);
    (void)neograph::detail::canonical_json_value_charge(input);
}

std::string RunInvocation::canonical_payload() const {
    validate_invocation_fields(*this);
    detail::MeasuredCanonicalJsonWriter w(512);
    emit_invocation_object(w, *this, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
                           nullptr, nullptr, nullptr);
    return std::move(w.out);
}

std::string RunInvocation::canonical_identity() const {
    return detail::sha256_identity("program-run-invocation/v1", canonical_payload());
}

std::string RunInvocation::serialize_canonical() const {
    std::string                            serialized;
    neograph::detail::CanonicalTextMeasure measure{};
    std::size_t                            input_charge = 0;
    compute_invocation_canonical(*this, serialized, measure, input_charge);
    return serialized;
}

RunInvocation detail::RunInvocationAccess::seal_parsed(
    std::uint32_t                   storage_schema_version,
    RunInvocation                   invocation,
    const std::optional<json>&      raw_activation,
    std::optional<std::string_view> stored_id) {
    try {
        return seal_unwrapped_invocation(storage_schema_version, std::move(invocation),
                                         raw_activation, stored_id);
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::string("Invalid stored RunInvocation JSON: ") +
                                    error.what());
    }
}

RunInvocation RunInvocation::parse(std::string_view stored_bytes) {
    json value;
    try {
        value = detail::parse_json_strict(stored_bytes);
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::string("Invalid stored RunInvocation JSON: ") + error.what());
    }
    return parse_json(value);
}
RunInvocation RunInvocation::parse_json(const json& value) {
    try {
        return invocation_from_json(value);
    } catch (const std::exception& error) {
        throw std::invalid_argument(std::string("Invalid stored RunInvocation JSON: ") + error.what());
    }
}
RunInvocation detail::RunInvocationAccess::parse_json(const json& value) {
    return RunInvocation::parse_json(value);
}

void detail::RunInvocationAccess::validate_fields(const RunInvocation& invocation) {
    validate_invocation_fields(invocation);
}

void detail::RunInvocationAccess::ensure_canonical(const RunInvocation&       invocation,
                                                   const CachedRunInvocation& cached) {
    std::call_once(cached.canonical_once, [&]() {
        compute_invocation_canonical(invocation, cached.canonical_bytes, cached.measure,
                                     cached.input_charge);
    });
}

void detail::RunInvocationAccess::ensure_content_digest(const RunInvocation&       invocation,
                                                        const CachedRunInvocation& cached) {
    std::call_once(cached.digest_once,
                   [&]() { cached.content_digest = compute_invocation_digest(invocation); });
}

std::shared_ptr<const detail::CachedRunInvocation> detail::RunInvocationAccess::build_cached(
    const RunInvocation& invocation, bool need_canonical, bool need_digest) {
    auto cached = std::make_shared<CachedRunInvocation>();
    if (need_canonical) ensure_canonical(invocation, *cached);
    if (need_digest) ensure_content_digest(invocation, *cached);
    return cached;
}

std::string detail::RunInvocationAccess::content_digest(const RunInvocation& invocation) {
    return compute_invocation_digest(invocation);
}


bool RunInvocation::operator==(const RunInvocation& other) const {
    return idempotency_key == other.idempotency_key &&
           canonical_payload() == other.canonical_payload();
}
std::string_view to_string(InvocationIdempotencyResult result) noexcept {
    switch (result) {
        case InvocationIdempotencyResult::Distinct:
            return "distinct";
        case InvocationIdempotencyResult::Duplicate:
            return "duplicate";
        case InvocationIdempotencyResult::Conflict:
            return "conflict";
    }
    return "conflict";
}

InvocationIdempotencyResult compare_invocations(const RunInvocation& existing,
                                                const RunInvocation& incoming) {
    if (existing.idempotency_key.empty() || incoming.idempotency_key.empty() ||
        existing.idempotency_key != incoming.idempotency_key) {
        return InvocationIdempotencyResult::Distinct;
    }
    return existing.canonical_payload() == incoming.canonical_payload()
               ? InvocationIdempotencyResult::Duplicate
               : InvocationIdempotencyResult::Conflict;
}

InvocationIdempotencyResult compare_invocation_idempotency(const RunInvocation& existing,
                                                           const RunInvocation& incoming) {
    return compare_invocations(existing, incoming);
}

}  // namespace neograph::program

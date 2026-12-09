#include <neograph/program/command.h>

#include "../core/json_builder.h"
#include "canonical_json.h"
#include "record_v3_typed.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <initializer_list>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace neograph::program {
namespace {

constexpr std::array<std::string_view, 8> kCommandNames = {
    "call_core", "spawn", "await", "join", "emit", "checkpoint", "cancel_scope",
    "host_capability"};

struct CommandStructureStats {
    std::size_t depth   = 1;
    std::size_t members = 0;
};

struct CommandStructureFrame {
    JavaScriptCommandKind kind;
    json                  arguments;
    std::size_t           depth;
};

std::optional<CommandStructureFrame> nested_command_frame(const json& value, std::size_t depth) {
    if (!value.is_object() || !value.contains("kind") || !value.at("kind").is_string() ||
        !value.contains("arguments") || !value.at("arguments").is_object())
        return std::nullopt;
    const auto name  = value.at("kind").get<std::string>();
    const auto found = std::find(kCommandNames.begin(), kCommandNames.end(), name);
    if (found == kCommandNames.end()) return std::nullopt;
    return CommandStructureFrame{
        static_cast<JavaScriptCommandKind>(std::distance(kCommandNames.begin(), found)),
        value.at("arguments"), depth};
}

[[noreturn]] void throw_command_depth_limit() {
    throw std::invalid_argument("JavaScript command exceeds maximum structured nesting depth");
}

[[noreturn]] void throw_command_member_limit() {
    throw std::invalid_argument("JavaScript command exceeds maximum aggregate member count");
}

CommandStructureStats preflight_command_structure(JavaScriptCommandKind root_kind,
                                                  const json&           root_arguments) {
    std::vector<CommandStructureFrame> pending;
    pending.push_back({root_kind, root_arguments, 1});
    CommandStructureStats stats;
    while (!pending.empty()) {
        const auto frame = pending.back();
        pending.pop_back();
        if (frame.depth > JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH) throw_command_depth_limit();
        if (stats.members >= JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS) throw_command_member_limit();
        ++stats.members;
        stats.depth = std::max(stats.depth, frame.depth);
        if (!frame.arguments.is_object()) continue;

        if (frame.kind == JavaScriptCommandKind::Await) {
            const auto child = frame.arguments.find("command");
            if (child != frame.arguments.end()) {
                if (auto nested = nested_command_frame(*child, frame.depth + 1))
                    pending.push_back(*nested);
            }
            continue;
        }
        if (frame.kind != JavaScriptCommandKind::Join) continue;
        const auto members = frame.arguments.find("members");
        if (members == frame.arguments.end()) continue;
        const auto member_values = *members;
        if (!member_values.is_array()) continue;
        const auto remaining = JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS - stats.members;
        if (pending.size() > remaining || member_values.size() > remaining - pending.size())
            throw_command_member_limit();
        for (const auto& member : member_values) {
            if (auto nested = nested_command_frame(member, frame.depth + 1))
                pending.push_back(*nested);
        }
    }
    return stats;
}

std::string require_string(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value.at(key).is_string() || value.at(key).get<std::string>().empty())
        throw std::invalid_argument("JavaScript command field '" + key + "' must be a nonempty string");
    return value.at(key).get<std::string>();
}

std::uint32_t require_uint32(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value.at(key).is_number_unsigned())
        throw std::invalid_argument("JavaScript command field '" + key + "' must be unsigned");
    const auto number = value.at(key).get<std::uint64_t>();
    if (number > std::numeric_limits<std::uint32_t>::max())
        throw std::invalid_argument("JavaScript command field '" + key + "' exceeds uint32 range");
    return static_cast<std::uint32_t>(number);
}

std::uint64_t require_positive_uint64(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value.at(key).is_number_unsigned() ||
        value.at(key).get<std::uint64_t>() == 0)
        throw std::invalid_argument("JavaScript command field '" + key + "' must be positive");
    return value.at(key).get<std::uint64_t>();
}

bool contains_field(std::initializer_list<std::string_view> fields, std::string_view needle) noexcept {
    return std::find(fields.begin(), fields.end(), needle) != fields.end();
}

void reject_unknown_fields(const json& value,
                           std::string_view object_name,
                           std::initializer_list<std::string_view> required,
                           std::initializer_list<std::string_view> optional = {}) {
    for (const auto& [field, ignored] : value.items()) {
        (void)ignored;
        if (!contains_field(required, field) && !contains_field(optional, field))
            throw std::invalid_argument("Unknown field in " + std::string(object_name) + ": " + field);
    }
}

void require_exact_fields(const json& value,
                          std::string_view object_name,
                          std::initializer_list<std::string_view> required,
                          std::initializer_list<std::string_view> optional = {}) {
    if (!value.is_object())
        throw std::invalid_argument(std::string(object_name) + " must be an object");
    reject_unknown_fields(value, object_name, required, optional);
    for (const auto field : required) {
        if (!value.contains(std::string(field)))
            throw std::invalid_argument(std::string(object_name) + " requires field '" +
                                        std::string(field) + "'");
    }
}

void validate_site(std::string_view source_site) {
    if (source_site.empty()) throw std::invalid_argument("JavaScript command source_site is empty");
    detail::validate_utf8(source_site);
    for (const unsigned char value : source_site) {
        if (value < 0x20u || value == 0x7fu)
            throw std::invalid_argument("JavaScript command source_site contains a control character");
    }
}

void validate_join_fields(std::string_view mode,
                          std::size_t      member_count,
                          std::uint64_t    required_successes,
                          std::string_view failure_policy);

void validate_leaf_arguments(JavaScriptCommandKind kind, const json& arguments) {
    switch (kind) {
        case JavaScriptCommandKind::CallCore:
            require_exact_fields(arguments, "JavaScript call_core arguments", {"name", "input"});
            (void)require_string(arguments, "name");
            break;
        case JavaScriptCommandKind::Spawn:
            require_exact_fields(arguments, "JavaScript spawn arguments", {"child_binding", "input"});
            (void)require_string(arguments, "child_binding");
            break;
        case JavaScriptCommandKind::Emit:
            require_exact_fields(arguments, "JavaScript emit arguments", {"value"});
            break;
        case JavaScriptCommandKind::Checkpoint:
            require_exact_fields(arguments, "JavaScript checkpoint arguments", {"value"});
            break;
        case JavaScriptCommandKind::CancelScope:
            require_exact_fields(arguments, "JavaScript cancel_scope arguments", {"scope"},
                                 {"reason"});
            (void)require_string(arguments, "scope");
            if (arguments.contains("reason")) (void)require_string(arguments, "reason");
            break;
        case JavaScriptCommandKind::HostCapability:
            require_exact_fields(arguments, "JavaScript host_capability arguments", {"input"});
            break;
        case JavaScriptCommandKind::Await:
        case JavaScriptCommandKind::Join:
            throw std::invalid_argument("Aggregate command cannot be validated as a leaf command");
    }
}

void validate_join_fields(std::string_view mode,
                          std::size_t      member_count,
                          std::uint64_t    required_successes,
                          std::string_view failure_policy) {
    if (mode.empty())
        throw std::invalid_argument("JavaScript command field 'mode' must be a nonempty string");
    if (mode != "all" && mode != "race" && mode != "quorum")
        throw std::invalid_argument("JavaScript join mode is unsupported: " + std::string(mode));
    if (member_count == 0)
        throw std::invalid_argument("JavaScript join members must be a nonempty array");
    if (mode == "race" && member_count < 2)
        throw std::invalid_argument("JavaScript race requires at least two members");
    if (mode == "quorum") {
        if (required_successes == 0)
            throw std::invalid_argument("JavaScript command field 'required_successes' must be positive");
        if (required_successes > member_count)
            throw std::invalid_argument("JavaScript quorum required_successes exceeds member count");
    } else if (required_successes != 0) {
        throw std::invalid_argument("JavaScript all/race join must not include required_successes");
    }
    if (!failure_policy.empty() && failure_policy != "fail_fast" && failure_policy != "collect")
        throw std::invalid_argument("JavaScript join failure_policy is unsupported: " +
                                    std::string(failure_policy));
}

bool is_plain_canonical_string(std::string_view value) noexcept {
    for (const unsigned char ch : value) {
        if (ch < 0x20u || ch == '"' || ch == '\\' || ch >= 0x80u) return false;
    }
    return true;
}

std::string encode_canonical_string(std::string_view value) {
    if (is_plain_canonical_string(value)) {
        std::string out;
        out.reserve(value.size() + 2);
        out.push_back('"');
        out.append(value);
        out.push_back('"');
        return out;
    }
    return detail::canonical_json_bytes(json(std::string(value)));
}

std::string format_u64(std::uint64_t value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    (void)ec;
    return std::string(buf, static_cast<std::size_t>(ptr - buf));
}

std::size_t checked_add_json_bytes(std::size_t current, std::size_t additional) {
    if (current > neograph::detail::MAX_JSON_BYTES ||
        additional > neograph::detail::MAX_JSON_BYTES - current) {
        throw neograph::detail::JsonLimitExceeded(
            neograph::detail::JsonLimit::Bytes,
            "Program JSON exceeds the 16 MiB materialized limit");
    }
    return current + additional;
}

// Assemble canonical JSON for a command envelope from already-canonical `arguments_bytes`.
// Keys are in exact bytewise lexicographical order:
//   arguments, import_slot, kind, protocol_version, source_site.
std::string build_command_canonical(std::uint32_t         protocol_version,
                                    JavaScriptCommandKind kind,
                                    std::uint32_t         import_slot,
                                    std::string_view      source_site,
                                    std::string_view      arguments_canonical_bytes) {
    const std::string      pv_s   = format_u64(protocol_version);
    const std::string      slot_s = format_u64(import_slot);
    const std::string_view kind_s = to_string(kind);
    const std::string      site_q = encode_canonical_string(source_site);

    constexpr std::string_view kP0 = "{\"arguments\":";
    constexpr std::string_view kP1 = ",\"import_slot\":";
    constexpr std::string_view kP2 = ",\"kind\":\"";
    constexpr std::string_view kP3 = "\",\"protocol_version\":";
    constexpr std::string_view kP4 = ",\"source_site\":";
    constexpr std::string_view kP5 = "}";

    const std::size_t exact_len = kP0.size() + arguments_canonical_bytes.size() + kP1.size() +
                                  slot_s.size() + kP2.size() + kind_s.size() + kP3.size() +
                                  pv_s.size() + kP4.size() + site_q.size() + kP5.size();
    std::string out;
    out.reserve(exact_len);
    out.append(kP0);
    out.append(arguments_canonical_bytes);
    out.append(kP1);
    out.append(slot_s);
    out.append(kP2);
    out.append(kind_s);
    out.append(kP3);
    out.append(pv_s);
    out.append(kP4);
    out.append(site_q);
    out.append(kP5);
    return out;
}

std::uint32_t builtin_slot(JavaScriptCommandKind kind) {
    switch (kind) {
        case JavaScriptCommandKind::CallCore: return JAVASCRIPT_IMPORT_SLOT_CALL_CORE;
        case JavaScriptCommandKind::Spawn: return JAVASCRIPT_IMPORT_SLOT_SPAWN;
        case JavaScriptCommandKind::Await: return JAVASCRIPT_IMPORT_SLOT_AWAIT;
        case JavaScriptCommandKind::Join: return JAVASCRIPT_IMPORT_SLOT_JOIN;
        case JavaScriptCommandKind::Emit: return JAVASCRIPT_IMPORT_SLOT_EMIT;
        case JavaScriptCommandKind::Checkpoint: return JAVASCRIPT_IMPORT_SLOT_CHECKPOINT;
        case JavaScriptCommandKind::CancelScope: return JAVASCRIPT_IMPORT_SLOT_CANCEL_SCOPE;
        case JavaScriptCommandKind::HostCapability:
            throw std::invalid_argument("Host capabilities require an admitted import slot");
    }
    throw std::invalid_argument("Unknown JavaScript command kind");
}

neograph::detail::JsonBuilder::Value build_command_value(neograph::detail::JsonBuilder& builder,
                                                         std::uint32_t                  protocol_version,
                                                         JavaScriptCommandKind          kind,
                                                         std::uint32_t                  import_slot,
                                                         std::string_view               source_site,
                                                         const json&                    arguments) {
    return builder.object({
        {"protocol_version", builder.make(protocol_version)},
        {"kind", builder.make(to_string(kind))},
        {"import_slot", builder.make(import_slot)},
        {"source_site", builder.make(source_site)},
        {"arguments", builder.make(arguments)},
    });
}

json command_json(std::uint32_t         protocol_version,
                  JavaScriptCommandKind kind,
                  std::uint32_t         import_slot,
                  std::string_view      source_site,
                  const json&           arguments) {
    neograph::detail::JsonBuilder builder;
    return std::move(builder).finish(build_command_value(
        builder, protocol_version, kind, import_slot, source_site, arguments));
}

void validate_command_header(std::uint32_t         protocol_version,
                             JavaScriptCommandKind kind,
                             std::uint32_t         import_slot,
                             std::string_view      source_site) {
    if (protocol_version != JavaScriptCommand::PROTOCOL_VERSION)
        throw std::invalid_argument("JavaScript command protocol_version is unsupported");
    if (to_string(kind) == "unknown") throw std::invalid_argument("Unknown JavaScript command kind");
    if (kind != JavaScriptCommandKind::HostCapability && import_slot != builtin_slot(kind))
        throw std::invalid_argument("JavaScript command import_slot does not match its kind");
    validate_site(source_site);
}

neograph::detail::MeasuredCanonicalText validate_owned_leaf(JavaScriptCommandKind kind,
                                                            std::uint32_t         import_slot,
                                                            std::string_view      source_site,
                                                            const json&           owned_arguments) {
    validate_command_header(JavaScriptCommand::PROTOCOL_VERSION, kind, import_slot, source_site);
    validate_leaf_arguments(kind, owned_arguments);
    return neograph::detail::canonical_json_bytes_measured(owned_arguments, nullptr);
}

}  // namespace

std::string_view to_string(JavaScriptCommandKind kind) noexcept {
    const auto index = static_cast<std::size_t>(kind);
    return index < kCommandNames.size() ? kCommandNames[index] : "unknown";
}

JavaScriptCommandKind javascript_command_kind_from_string(std::string_view value) {
    const auto found = std::find(kCommandNames.begin(), kCommandNames.end(), value);
    if (found == kCommandNames.end())
        throw std::invalid_argument("Unknown JavaScript command kind: " + std::string(value));
    return static_cast<JavaScriptCommandKind>(std::distance(kCommandNames.begin(), found));
}

struct JavaScriptCommand::Impl {
    Impl(std::uint32_t                   pv,
         JavaScriptCommandKind           k,
         std::uint32_t                   slot,
         std::size_t                     depth,
         std::size_t                     members,
         std::size_t                     args_depth,
         std::size_t                     args_charge,
         std::string                     site,
         json                            args,
         std::optional<JavaScriptCommand> child,
         std::vector<JavaScriptCommand>  members_vec,
         std::string                     args_canon)
        : protocol_version(pv),
          kind(k),
          import_slot(slot),
          structured_depth(depth),
          aggregate_members(members),
          arguments_depth(args_depth),
          arguments_charge(args_charge),
          source_site(std::move(site)),
          arguments(std::move(args)),
          await_child(std::move(child)),
          join_members(std::move(members_vec)),
          arguments_canonical_bytes(std::move(args_canon)),
          canonical_bytes(build_command_canonical(
              protocol_version, kind, import_slot, source_site, arguments_canonical_bytes)) {}

    std::uint32_t                    protocol_version  = PROTOCOL_VERSION;
    JavaScriptCommandKind            kind              = JavaScriptCommandKind::CallCore;
    std::uint32_t                    import_slot       = 0;
    std::size_t                      structured_depth  = 1;
    std::size_t                      aggregate_members = 1;
    std::size_t                      arguments_depth   = 1;
    std::size_t                      arguments_charge  = 0;
    std::string                      source_site;
    json                             arguments;
    std::optional<JavaScriptCommand> await_child;
    std::vector<JavaScriptCommand>   join_members;
    std::string                      arguments_canonical_bytes;
    std::string                      canonical_bytes;

    static constexpr std::size_t kMaterializedNumberCharge = 32;

    static std::size_t command_json_charge(const Impl& impl) {
        const std::size_t kind_charge = 2u + to_string(impl.kind).size();
        const std::size_t site_charge =
            neograph::detail::canonical_json_string_charge(impl.source_site);
        const std::size_t header_base = 2u + 9u * neograph::detail::CANONICAL_JSON_SEPARATOR_CHARGE +
                                        18u + kMaterializedNumberCharge + 6u + kind_charge +
                                        13u + kMaterializedNumberCharge + 13u;
        std::size_t charge = checked_add_json_bytes(header_base, site_charge);
        charge             = checked_add_json_bytes(charge, 11u);
        charge             = checked_add_json_bytes(charge, impl.arguments_charge);
        return charge;
    }

    static std::size_t command_charge(const JavaScriptCommand& cmd) {
        return command_json_charge(*cmd.impl_);
    }

    static std::size_t await_arguments_charge(const Impl& child_impl, std::uint64_t timeout_ms) {
        const std::size_t cmd_charge = command_json_charge(child_impl);
        std::size_t       charge     = checked_add_json_bytes(12u, cmd_charge);
        if (timeout_ms != 0) {
            charge = checked_add_json_bytes(charge, 2u + 12u + kMaterializedNumberCharge);
        }
        return charge;
    }

    static std::size_t join_arguments_charge(
        std::string_view                      mode,
        const std::vector<JavaScriptCommand>& members,
        std::uint64_t                         required_successes,
        std::uint64_t                         max_in_flight,
        std::string_view                      failure_policy,
        std::size_t (*command_charge_fn)(const JavaScriptCommand&)) {
        std::size_t field_count = 2;
        std::size_t charge      = 2u + (6u + 2u + mode.size()) + (9u + 2u);
        if (!members.empty()) {
            charge = checked_add_json_bytes(
                charge, (members.size() - 1u) * neograph::detail::CANONICAL_JSON_SEPARATOR_CHARGE);
            for (const auto& member : members) {
                charge = checked_add_json_bytes(charge, command_charge_fn(member));
            }
        }
        if (required_successes != 0) {
            ++field_count;
            charge = checked_add_json_bytes(charge, 20u + kMaterializedNumberCharge);
        }
        if (max_in_flight != 0) {
            ++field_count;
            charge = checked_add_json_bytes(charge, 15u + kMaterializedNumberCharge);
        }
        if (!failure_policy.empty()) {
            ++field_count;
            charge = checked_add_json_bytes(charge, 16u + 2u + failure_policy.size());
        }
        charge = checked_add_json_bytes(
            charge, (2u * field_count - 1u) * neograph::detail::CANONICAL_JSON_SEPARATOR_CHARGE);
        return charge;
    }

    static std::string build_await_arguments_canonical(std::string_view child_canonical_bytes,
                                                       std::uint64_t    timeout_ms) {
        constexpr std::string_view kP0       = "{\"command\":";
        constexpr std::string_view kP1       = ",\"timeout_ms\":";
        const std::string          timeout_s = timeout_ms != 0 ? format_u64(timeout_ms) : std::string();
        const std::size_t          exact_len =
            kP0.size() + child_canonical_bytes.size() + 1u +
            (timeout_ms != 0 ? (kP1.size() + timeout_s.size()) : 0u);
        std::string out;
        out.reserve(exact_len);
        out.append(kP0);
        out.append(child_canonical_bytes);
        if (timeout_ms != 0) {
            out.append(kP1);
            out.append(timeout_s);
        }
        out.push_back('}');
        return out;
    }

    // Keys are in exact bytewise lexicographical order:
    //   [failure_policy], [max_in_flight], members, mode, [required_successes].
    static std::string build_join_arguments_canonical(
        std::string_view                     mode,
        const std::vector<std::string_view>& member_canonicals,
        std::uint64_t                        required_successes,
        std::uint64_t                        max_in_flight,
        std::string_view                     failure_policy) {
        const std::string mode_q = encode_canonical_string(mode);
        const std::string policy_q =
            !failure_policy.empty() ? encode_canonical_string(failure_policy) : std::string();
        const std::string flight_s = max_in_flight != 0 ? format_u64(max_in_flight) : std::string();
        const std::string req_s =
            required_successes != 0 ? format_u64(required_successes) : std::string();

        constexpr std::string_view kPolicyP  = "\"failure_policy\":";
        constexpr std::string_view kFlightP  = "\"max_in_flight\":";
        constexpr std::string_view kMembersP = "\"members\":[";
        constexpr std::string_view kModeP    = ",\"mode\":";
        constexpr std::string_view kReqP     = ",\"required_successes\":";

        std::size_t exact_len = 1u;  // {
        if (!failure_policy.empty()) exact_len += kPolicyP.size() + policy_q.size() + 1u;
        if (max_in_flight != 0) exact_len += kFlightP.size() + flight_s.size() + 1u;
        exact_len += kMembersP.size() + 1u;  // ]
        for (std::size_t i = 0; i < member_canonicals.size(); ++i) {
            if (i != 0) exact_len += 1u;
            exact_len += member_canonicals[i].size();
        }
        exact_len += kModeP.size() + mode_q.size();
        if (required_successes != 0) exact_len += kReqP.size() + req_s.size();
        exact_len += 1u;  // }

        std::string out;
        out.reserve(exact_len);
        out.push_back('{');
        if (!failure_policy.empty()) {
            out.append(kPolicyP);
            out.append(policy_q);
            out.push_back(',');
        }
        if (max_in_flight != 0) {
            out.append(kFlightP);
            out.append(flight_s);
            out.push_back(',');
        }
        out.append(kMembersP);
        for (std::size_t i = 0; i < member_canonicals.size(); ++i) {
            if (i != 0) out.push_back(',');
            out.append(member_canonicals[i]);
        }
        out.push_back(']');
        out.append(kModeP);
        out.append(mode_q);
        if (required_successes != 0) {
            out.append(kReqP);
            out.append(req_s);
        }
        out.push_back('}');
        return out;
    }

    static JavaScriptCommand from_json_impl(const json& value,
                                            bool        preflight_done,
                                            bool        verify_canonical) {
        require_exact_fields(value, "JavaScript command",
                             {"protocol_version", "kind", "import_slot", "source_site", "arguments"});
        const auto protocol_version = require_uint32(value, "protocol_version");
        const auto kind = javascript_command_kind_from_string(require_string(value, "kind"));
        const auto import_slot      = require_uint32(value, "import_slot");
        auto       source_site      = require_string(value, "source_site");
        validate_site(source_site);
        const auto& arguments_value = value.at("arguments");
        if (!arguments_value.is_object())
            throw std::invalid_argument("JavaScript command arguments must be an object");
        return construct_from_validated(
            protocol_version, kind, import_slot, std::move(source_site), arguments_value,
            preflight_done, verify_canonical ? &value : nullptr);
    }

    static JavaScriptCommand construct_from_validated(std::uint32_t         protocol_version,
                                                      JavaScriptCommandKind kind,
                                                      std::uint32_t         import_slot,
                                                      std::string           source_site,
                                                      const json&           arguments_value,
                                                      bool                  preflight_done,
                                                      const json*           canonical_root_check) {
        std::optional<CommandStructureStats> preflight_stats;
        if (!preflight_done) {
            preflight_stats = preflight_command_structure(kind, arguments_value);
        }
        validate_command_header(protocol_version, kind, import_slot, source_site);
        auto owned_arguments = detail::owned_json_copy(arguments_value);

        std::size_t structured_depth  = preflight_stats ? preflight_stats->depth : 1;
        std::size_t aggregate_members = preflight_stats ? preflight_stats->members : 1;
        std::size_t args_depth        = 1;
        std::size_t args_charge       = 0;
        std::optional<JavaScriptCommand> await_child;
        std::vector<JavaScriptCommand>   join_members;
        std::string                      args_canonical_bytes;

        if (kind == JavaScriptCommandKind::Await) {
            require_exact_fields(owned_arguments, "JavaScript await arguments", {"command"},
                                 {"timeout_ms"});
            JavaScriptCommand child =
                from_json_impl(owned_arguments.at("command"), /*preflight_done=*/true,
                               /*verify_canonical=*/false);
            std::uint64_t timeout_ms = 0;
            if (owned_arguments.contains("timeout_ms"))
                timeout_ms = require_positive_uint64(owned_arguments, "timeout_ms");
            if (child.impl_->arguments_depth > neograph::detail::MAX_JSON_DEPTH - 2)
                throw neograph::detail::JsonLimitExceeded(
                    neograph::detail::JsonLimit::Depth,
                    "Program JSON exceeds the maximum nesting depth");
            if (child.impl_->arguments_charge >= neograph::detail::MAX_JSON_BYTES ||
                child.impl_->source_site.size() >=
                    neograph::detail::MAX_JSON_BYTES - child.impl_->arguments_charge)
                throw neograph::detail::JsonLimitExceeded(
                    neograph::detail::JsonLimit::Bytes,
                    "Program JSON exceeds the 16 MiB materialized limit");
            structured_depth  = child.impl_->structured_depth + 1;
            aggregate_members = 1 + child.impl_->aggregate_members;
            args_depth        = child.impl_->arguments_depth + 2;
            args_charge       = await_arguments_charge(*child.impl_, timeout_ms);
            args_canonical_bytes =
                build_await_arguments_canonical(child.impl_->canonical_bytes, timeout_ms);
            await_child = std::move(child);
        } else if (kind == JavaScriptCommandKind::Join) {
            require_exact_fields(owned_arguments, "JavaScript join arguments", {"mode", "members"},
                                 {"required_successes", "max_in_flight", "failure_policy"});
            const auto mode = require_string(owned_arguments, "mode");
            if (mode != "all" && mode != "race" && mode != "quorum")
                throw std::invalid_argument("JavaScript join mode is unsupported: " + mode);
            if (!owned_arguments.at("members").is_array() ||
                owned_arguments.at("members").empty())
                throw std::invalid_argument("JavaScript join members must be a nonempty array");
            const auto& members_json = owned_arguments.at("members");
            if (mode == "race" && members_json.size() < 2)
                throw std::invalid_argument("JavaScript race requires at least two members");
            std::uint64_t required_successes = 0;
            if (mode == "quorum") {
                required_successes = require_positive_uint64(owned_arguments, "required_successes");
                if (required_successes > members_json.size())
                    throw std::invalid_argument(
                        "JavaScript quorum required_successes exceeds member count");
            } else if (owned_arguments.contains("required_successes")) {
                throw std::invalid_argument(
                    "JavaScript all/race join must not include required_successes");
            }
            std::uint64_t max_in_flight = 0;
            if (owned_arguments.contains("max_in_flight"))
                max_in_flight = require_positive_uint64(owned_arguments, "max_in_flight");
            std::string failure_policy;
            if (owned_arguments.contains("failure_policy")) {
                failure_policy = require_string(owned_arguments, "failure_policy");
                if (failure_policy != "fail_fast" && failure_policy != "collect")
                    throw std::invalid_argument(
                        "JavaScript join failure_policy is unsupported: " + failure_policy);
            }

            join_members.reserve(members_json.size());
            std::vector<std::string_view> member_canonicals;
            member_canonicals.reserve(members_json.size());
            std::size_t computed_agg         = 1;
            std::size_t max_child_depth      = 0;
            std::size_t max_child_args_depth = 0;
            std::size_t min_total_charge     = 0;
            bool        over_depth           = false;
            bool        over_bytes           = false;
            for (const auto& encoded_member : members_json) {
                JavaScriptCommand member =
                    from_json_impl(encoded_member, /*preflight_done=*/true,
                                   /*verify_canonical=*/false);
                computed_agg += member.impl_->aggregate_members;
                max_child_depth = std::max(max_child_depth, member.impl_->structured_depth);
                if (member.impl_->arguments_depth > neograph::detail::MAX_JSON_DEPTH - 3) {
                    over_depth = true;
                } else {
                    max_child_args_depth =
                        std::max(max_child_args_depth, member.impl_->arguments_depth);
                }
                auto add_min_charge = [&](std::size_t bytes) {
                    if (bytes >= neograph::detail::MAX_JSON_BYTES - min_total_charge) {
                        over_bytes       = true;
                        min_total_charge = neograph::detail::MAX_JSON_BYTES;
                    } else {
                        min_total_charge += bytes;
                    }
                };
                add_min_charge(member.impl_->arguments_charge);
                add_min_charge(member.impl_->source_site.size());
                member_canonicals.push_back(member.impl_->canonical_bytes);
                join_members.push_back(std::move(member));
            }
            if (over_depth)
                throw neograph::detail::JsonLimitExceeded(
                    neograph::detail::JsonLimit::Depth,
                    "Program JSON exceeds the maximum nesting depth");
            if (over_bytes)
                throw neograph::detail::JsonLimitExceeded(
                    neograph::detail::JsonLimit::Bytes,
                    "Program JSON exceeds the 16 MiB materialized limit");
            structured_depth  = max_child_depth + 1;
            aggregate_members = computed_agg;
            args_depth        = max_child_args_depth + 3;
            args_charge       = join_arguments_charge(mode, join_members, required_successes,
                                                max_in_flight, failure_policy, &command_charge);
            args_canonical_bytes = build_join_arguments_canonical(
                mode, member_canonicals, required_successes, max_in_flight, failure_policy);
        } else {
            validate_leaf_arguments(kind, owned_arguments);
            auto measured        = neograph::detail::canonical_json_bytes_measured(owned_arguments, nullptr);
            args_depth           = measured.measure.depth;
            args_charge          = measured.measure.charge;
            args_canonical_bytes = std::move(measured.text);
        }

        JavaScriptCommand result(std::make_shared<Impl>(
            protocol_version, kind, import_slot, structured_depth, aggregate_members, args_depth,
            args_charge, std::move(source_site), std::move(owned_arguments), std::move(await_child),
            std::move(join_members), std::move(args_canonical_bytes)));
        if (canonical_root_check != nullptr) {
            if (detail::canonical_json_bytes(*canonical_root_check) != result.impl_->canonical_bytes)
                throw std::invalid_argument("JavaScript command is not canonical");
        }
        return result;
    }
};

JavaScriptCommand::JavaScriptCommand(std::shared_ptr<const Impl> impl) : impl_(std::move(impl)) {}
JavaScriptCommand::~JavaScriptCommand() = default;

JavaScriptCommand JavaScriptCommand::make(std::uint32_t         protocol_version,
                                          JavaScriptCommandKind kind,
                                          std::uint32_t         import_slot,
                                          std::string           source_site,
                                          json                  arguments) {
    validate_command_header(protocol_version, kind, import_slot, source_site);
    if (!arguments.is_object())
        throw std::invalid_argument("JavaScript command arguments must be an object");
    return Impl::construct_from_validated(
        protocol_version, kind, import_slot, std::move(source_site), arguments,
        /*preflight_done=*/false, /*canonical_root_check=*/nullptr);
}

JavaScriptCommand JavaScriptCommand::from_json(const json& value) {
    return Impl::from_json_impl(
        value, /*preflight_done=*/false, /*verify_canonical=*/true);
}

JavaScriptCommand JavaScriptCommand::call_core(std::string source_site,
                                               std::string core_name,
                                               json        input) {
    const auto owned_input = detail::owned_json_copy(input);
    neograph::detail::JsonBuilder builder;
    auto*                         root =
        builder.object({{"name", builder.make(core_name)}, {"input", builder.make(owned_input)}});
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::CallCore, JAVASCRIPT_IMPORT_SLOT_CALL_CORE,
                                        source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::CallCore, JAVASCRIPT_IMPORT_SLOT_CALL_CORE,
        std::size_t{1}, std::size_t{1}, measured.measure.depth, measured.measure.charge,
        std::move(source_site), std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

JavaScriptCommand JavaScriptCommand::spawn(std::string source_site,
                                           std::string child_binding,
                                           json        input) {
    const auto owned_input = detail::owned_json_copy(input);
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object(
        {{"child_binding", builder.make(child_binding)}, {"input", builder.make(owned_input)}});
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::Spawn, JAVASCRIPT_IMPORT_SLOT_SPAWN,
                                        source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::Spawn, JAVASCRIPT_IMPORT_SLOT_SPAWN,
        std::size_t{1}, std::size_t{1}, measured.measure.depth, measured.measure.charge,
        std::move(source_site), std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

JavaScriptCommand JavaScriptCommand::await(std::string source_site,
                                           JavaScriptCommand child,
                                           std::uint64_t timeout_ms) {
    if (child.impl_->structured_depth >= JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH)
        throw_command_depth_limit();
    if (child.impl_->aggregate_members >= JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS)
        throw_command_member_limit();
    validate_site(source_site);
    if (child.impl_->arguments_depth > neograph::detail::MAX_JSON_DEPTH - 2)
        throw neograph::detail::JsonLimitExceeded(
            neograph::detail::JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    if (child.impl_->arguments_charge >= neograph::detail::MAX_JSON_BYTES ||
        child.impl_->source_site.size() >=
            neograph::detail::MAX_JSON_BYTES - child.impl_->arguments_charge)
        throw neograph::detail::JsonLimitExceeded(
            neograph::detail::JsonLimit::Bytes,
            "Program JSON exceeds the 16 MiB materialized limit");
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object({
        {"command",
         build_command_value(builder, child.impl_->protocol_version, child.impl_->kind,
                             child.impl_->import_slot, child.impl_->source_site,
                             child.impl_->arguments)},
    });
    if (timeout_ms != 0) builder.add(root, "timeout_ms", builder.make(timeout_ms));
    json              args        = std::move(builder).finish(root);
    const std::size_t args_charge = Impl::await_arguments_charge(*child.impl_, timeout_ms);
    const std::size_t args_depth  = child.impl_->arguments_depth + 2;
    std::string       args_canon =
        Impl::build_await_arguments_canonical(child.impl_->canonical_bytes, timeout_ms);
    const std::size_t depth       = child.impl_->structured_depth + 1;
    const std::size_t agg         = 1 + child.impl_->aggregate_members;
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::Await, JAVASCRIPT_IMPORT_SLOT_AWAIT,
        depth, agg, args_depth, args_charge, std::move(source_site), std::move(args),
        std::move(child), std::vector<JavaScriptCommand>{}, std::move(args_canon)));
}

JavaScriptCommand JavaScriptCommand::join(std::string                    source_site,
                                          std::string                    mode,
                                          std::vector<JavaScriptCommand> members,
                                          std::uint64_t                  required_successes,
                                          std::uint64_t                  max_in_flight,
                                          std::string                    failure_policy) {
    std::size_t aggregate_members    = 1;
    std::size_t max_child_depth      = 0;
    std::size_t max_child_args_depth = 0;
    std::size_t min_total_charge     = 0;
    bool        over_depth           = false;
    bool        over_bytes           = false;
    for (const auto& member : members) {
        if (member.impl_->aggregate_members >
            JAVASCRIPT_COMMAND_MAX_AGGREGATE_MEMBERS - aggregate_members)
            throw_command_member_limit();
        aggregate_members += member.impl_->aggregate_members;
        if (member.impl_->structured_depth >= JAVASCRIPT_COMMAND_MAX_STRUCTURED_DEPTH)
            throw_command_depth_limit();
        max_child_depth = std::max(max_child_depth, member.impl_->structured_depth);
        if (member.impl_->arguments_depth > neograph::detail::MAX_JSON_DEPTH - 3) {
            over_depth = true;
        } else {
            max_child_args_depth = std::max(max_child_args_depth, member.impl_->arguments_depth);
        }
        auto add_min_charge = [&](std::size_t bytes) {
            if (bytes >= neograph::detail::MAX_JSON_BYTES - min_total_charge) {
                over_bytes       = true;
                min_total_charge = neograph::detail::MAX_JSON_BYTES;
            } else {
                min_total_charge += bytes;
            }
        };
        add_min_charge(member.impl_->arguments_charge);
        add_min_charge(member.impl_->source_site.size());
    }
    validate_site(source_site);
    validate_join_fields(mode, members.size(), required_successes, failure_policy);
    if (over_depth)
        throw neograph::detail::JsonLimitExceeded(
            neograph::detail::JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    if (over_bytes)
        throw neograph::detail::JsonLimitExceeded(
            neograph::detail::JsonLimit::Bytes,
            "Program JSON exceeds the 16 MiB materialized limit");
    neograph::detail::JsonBuilder builder;
    auto*                         encoded_members = builder.array();
    std::vector<std::string_view> member_canonicals;
    member_canonicals.reserve(members.size());
    for (const auto& member : members) {
        builder.push(encoded_members,
                     build_command_value(builder, member.impl_->protocol_version, member.impl_->kind,
                                         member.impl_->import_slot, member.impl_->source_site,
                                         member.impl_->arguments));
        member_canonicals.push_back(member.impl_->canonical_bytes);
    }
    auto* root = builder.object({{"mode", builder.make(mode)}, {"members", encoded_members}});
    if (required_successes != 0)
        builder.add(root, "required_successes", builder.make(required_successes));
    if (max_in_flight != 0) builder.add(root, "max_in_flight", builder.make(max_in_flight));
    if (!failure_policy.empty()) builder.add(root, "failure_policy", builder.make(failure_policy));
    json args = std::move(builder).finish(root);

    std::vector<JavaScriptCommand> owned_members;
    owned_members.reserve(members.size());
    for (auto& member : members) owned_members.push_back(std::move(member));

    const std::size_t args_charge = Impl::join_arguments_charge(
        mode, owned_members, required_successes, max_in_flight, failure_policy,
        &Impl::command_charge);
    const std::size_t args_depth = max_child_args_depth + 3;
    std::string       args_canon = Impl::build_join_arguments_canonical(
        mode, member_canonicals, required_successes, max_in_flight, failure_policy);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::Join, JAVASCRIPT_IMPORT_SLOT_JOIN,
        max_child_depth + 1, aggregate_members, args_depth, args_charge, std::move(source_site),
        std::move(args), std::nullopt, std::move(owned_members), std::move(args_canon)));
}

JavaScriptCommand JavaScriptCommand::emit(std::string source_site, json value) {
    const auto owned_value = detail::owned_json_copy(value);
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object({{"value", builder.make(owned_value)}});
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::Emit, JAVASCRIPT_IMPORT_SLOT_EMIT,
                                        source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::Emit, JAVASCRIPT_IMPORT_SLOT_EMIT, std::size_t{1},
        std::size_t{1}, measured.measure.depth, measured.measure.charge, std::move(source_site),
        std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

JavaScriptCommand JavaScriptCommand::checkpoint(std::string source_site, json value) {
    const auto owned_value = detail::owned_json_copy(value);
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object({{"value", builder.make(owned_value)}});
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::Checkpoint,
                                        JAVASCRIPT_IMPORT_SLOT_CHECKPOINT, source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::Checkpoint, JAVASCRIPT_IMPORT_SLOT_CHECKPOINT,
        std::size_t{1}, std::size_t{1}, measured.measure.depth, measured.measure.charge,
        std::move(source_site), std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

JavaScriptCommand JavaScriptCommand::cancel_scope(std::string source_site,
                                                  std::string scope,
                                                  std::string reason) {
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object({{"scope", builder.make(scope)}});
    if (!reason.empty()) builder.add(root, "reason", builder.make(reason));
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::CancelScope,
                                        JAVASCRIPT_IMPORT_SLOT_CANCEL_SCOPE, source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::CancelScope, JAVASCRIPT_IMPORT_SLOT_CANCEL_SCOPE,
        std::size_t{1}, std::size_t{1}, measured.measure.depth, measured.measure.charge,
        std::move(source_site), std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

JavaScriptCommand JavaScriptCommand::host_capability(std::string source_site,
                                                     std::uint32_t import_slot,
                                                     json            input) {
    const auto owned_input = detail::owned_json_copy(input);
    neograph::detail::JsonBuilder builder;
    auto*                         root = builder.object({{"input", builder.make(owned_input)}});
    json args     = std::move(builder).finish(root);
    auto measured = validate_owned_leaf(JavaScriptCommandKind::HostCapability, import_slot,
                                        source_site, args);
    return JavaScriptCommand(std::make_shared<Impl>(
        PROTOCOL_VERSION, JavaScriptCommandKind::HostCapability, import_slot, std::size_t{1},
        std::size_t{1}, measured.measure.depth, measured.measure.charge, std::move(source_site),
        std::move(args), std::nullopt, std::vector<JavaScriptCommand>{},
        std::move(measured.text)));
}

std::uint32_t JavaScriptCommand::protocol_version() const noexcept { return impl_->protocol_version; }
JavaScriptCommandKind JavaScriptCommand::kind() const noexcept { return impl_->kind; }
std::uint32_t JavaScriptCommand::import_slot() const noexcept { return impl_->import_slot; }
const std::string& JavaScriptCommand::source_site() const noexcept { return impl_->source_site; }
json JavaScriptCommand::arguments() const { return detail::owned_json_copy(impl_->arguments); }

json JavaScriptCommand::to_json() const {
    return command_json(impl_->protocol_version, impl_->kind, impl_->import_slot,
                        impl_->source_site, impl_->arguments);
}

std::size_t detail::JavaScriptCommandAccess::held_bytes(const JavaScriptCommand& command) noexcept {
    const JavaScriptCommand::Impl& impl = *command.impl_;
    std::size_t bytes = sizeof(JavaScriptCommand::Impl) +
                        detail::record_v3::document_bytes(impl.arguments) +
                        detail::record_v3::string_heap_bytes(impl.source_site) +
                        detail::record_v3::string_heap_bytes(impl.arguments_canonical_bytes) +
                        detail::record_v3::string_heap_bytes(impl.canonical_bytes);
    if (impl.await_child) bytes += held_bytes(*impl.await_child);
    if (!impl.join_members.empty()) {
        bytes += impl.join_members.capacity() * sizeof(JavaScriptCommand);
        for (const auto& member : impl.join_members) bytes += held_bytes(member);
    }
    return bytes;
}

const json& detail::JavaScriptCommandAccess::arguments_ref(const JavaScriptCommand& command) noexcept {
    return command.impl_->arguments;
}

std::string_view detail::JavaScriptCommandAccess::canonical_bytes(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->canonical_bytes;
}

std::string_view detail::JavaScriptCommandAccess::arguments_canonical_bytes(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->arguments_canonical_bytes;
}

const JavaScriptCommand* detail::JavaScriptCommandAccess::await_child(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->await_child ? &*command.impl_->await_child : nullptr;
}

const std::vector<JavaScriptCommand>& detail::JavaScriptCommandAccess::join_members(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->join_members;
}

std::size_t detail::JavaScriptCommandAccess::tree_size(const JavaScriptCommand& command) noexcept {
    return command.impl_->aggregate_members;
}

std::size_t detail::JavaScriptCommandAccess::structured_depth(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->structured_depth;
}

std::size_t detail::JavaScriptCommandAccess::arguments_depth(
    const JavaScriptCommand& command) noexcept {
    return command.impl_->arguments_depth;
}

bool JavaScriptCommand::operator==(const JavaScriptCommand& other) const {
    if (impl_ == other.impl_) return true;
    return impl_->protocol_version == other.impl_->protocol_version &&
           impl_->kind == other.impl_->kind && impl_->import_slot == other.impl_->import_slot &&
           impl_->source_site == other.impl_->source_site && impl_->arguments == other.impl_->arguments;
}

}  // namespace neograph::program

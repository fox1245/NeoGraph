// JSON Schema 2020-12 validation facade backed by neomcp::json_schema::Validator.
#include <neograph/mcp/json_schema.h>

#include "json_schema_internal.h"

#include <neomcp/json.h>
#include <neomcp/json_schema.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

namespace neograph::mcp {
namespace {

constexpr std::size_t kMaxConvertDepth = 512;

std::string unescape_pointer_segment(std::string_view escaped) {
    std::string out;
    out.reserve(escaped.size());
    for (std::size_t i = 0; i < escaped.size(); ++i) {
        if (escaped[i] == '~' && i + 1 < escaped.size()) {
            if (escaped[i + 1] == '1') {
                out.push_back('/');
                ++i;
                continue;
            }
            if (escaped[i + 1] == '0') {
                out.push_back('~');
                ++i;
                continue;
            }
        }
        out.push_back(escaped[i]);
    }
    return out;
}

std::string unquote_json_string(std::string_view raw) {
    if (raw.size() >= 2 && raw.front() == '"' && raw.back() == '"') {
        auto parsed = neomcp::json::parse(raw, nullptr, false);
        if (parsed.is_string()) {
            return parsed.get<std::string>();
        }
    }
    return std::string(raw);
}

// Convert neograph::json directly so in-memory nesting depths (e.g., 256 vs 257 for const/enum
// equality bounds) reach neomcp::json_schema::Validator without hitting parser depth caps.
neomcp::json to_neomcp_json(const json& value, std::string_view subject, std::string_view root_path,
                            std::size_t depth = 0) {
    if (value.is_null()) return neomcp::json(nullptr);
    if (value.is_boolean()) return neomcp::json(value.get<bool>());
    if (value.is_number_unsigned()) return neomcp::json(value.get<std::uint64_t>());
    if (value.is_number_integer()) return neomcp::json(value.get<std::int64_t>());
    if (value.is_number_float()) {
        const double number = value.get<double>();
        if (!std::isfinite(number)) {
            throw std::invalid_argument(std::string(subject) + " at " + std::string(root_path) +
                                        " contains a non-finite number");
        }
        return neomcp::json(number);
    }
    if (value.is_string()) return neomcp::json(value.get<std::string>());
    if (depth >= kMaxConvertDepth) {
        throw std::invalid_argument(std::string(subject) + " at " + std::string(root_path) +
                                    " is nested deeper than " +
                                    std::to_string(kMaxConvertDepth) +
                                    " levels");
    }
    if (value.is_array()) {
        neomcp::json out = neomcp::json::array();
        const std::size_t count = value.size();
        for (std::size_t i = 0; i < count; ++i) {
            out.push_back(to_neomcp_json(value[i], subject, root_path, depth + 1));
        }
        return out;
    }
    if (value.is_object()) {
        neomcp::json out = neomcp::json::object();
        for (auto it = value.begin(); it != value.end(); ++it) {
            out[it.key()] = to_neomcp_json(it.value(), subject, root_path, depth + 1);
        }
        return out;
    }
    throw std::invalid_argument(std::string(subject) + " at " + std::string(root_path) +
                                " has unsupported JSON value kind");
}

std::string format_schema_issue(const std::string& path, const neomcp::json_schema::Issue& issue) {
    std::string out = path;
    if (!issue.schema_pointer.empty()) {
        out += issue.schema_pointer;
    }
    out += ": ";
    out += issue.message;
    return out;
}

std::string format_validation_issue(const std::string& subject, const std::string& path,
                                    const neomcp::json_schema::Issue& issue) {
    std::string_view instance_ptr = issue.instance_pointer;
    std::string message = issue.message;

    constexpr std::string_view kMissingPrefix = "is missing required property ";
    constexpr std::string_view kAdditionalMsg =
        "is an additional property that additionalProperties does not allow";
    constexpr std::string_view kUnevaluatedMsg =
        "is a property that no keyword evaluated and unevaluatedProperties does not allow";
    constexpr std::string_view kDepthPrefix =
        "arrays and objects are nested deeper than the limit max_value_depth";

    if ((message == kAdditionalMsg || message == kUnevaluatedMsg) && !instance_ptr.empty()) {
        const std::size_t last_slash = instance_ptr.rfind('/');
        if (last_slash != std::string_view::npos) {
            const std::string prop = unescape_pointer_segment(instance_ptr.substr(last_slash + 1));
            instance_ptr = instance_ptr.substr(0, last_slash);
            message = "has unexpected property " + prop;
        }
    } else if (message.rfind(kMissingPrefix, 0) == 0) {
        message = std::string(kMissingPrefix) +
                  unquote_json_string(message.substr(kMissingPrefix.size()));
    } else if (message.rfind(kDepthPrefix, 0) == 0) {
        message = "is nested deeper than " +
                  std::to_string(neomcp::json_schema::Limits{}.max_value_depth) + " levels";
    }

    std::string out = subject;
    out += " at ";
    out += path;
    if (!instance_ptr.empty()) {
        out.append(instance_ptr.data(), instance_ptr.size());
    }
    out += ' ';
    out += message;
    return out;
}

neomcp::json_schema::Validator compile_schema(const json& schema, const std::string& path) {
    auto compiled =
        neomcp::json_schema::Validator::compile(to_neomcp_json(schema, "JSON schema", path));
    if (const auto* issue = std::get_if<neomcp::json_schema::Issue>(&compiled)) {
        throw std::invalid_argument(format_schema_issue(path, *issue));
    }
    return std::get<neomcp::json_schema::Validator>(std::move(compiled));
}

std::mutex& compiled_schema_cache_mutex() {
    static std::mutex mutex;
    return mutex;
}

std::unordered_map<std::string, std::shared_ptr<const neomcp::json_schema::Validator>>&
compiled_schema_cache() {
    static std::unordered_map<std::string, std::shared_ptr<const neomcp::json_schema::Validator>>
        cache;
    return cache;
}

} // namespace

void validate_json_schema(const json& schema, const std::string& path) {
    (void)compile_schema(schema, path);
}

void validate_json_value(const json& value, const json& schema, const std::string& subject,
                         const std::string& path) {
    const auto validator = compile_schema(schema, path);
    const auto issue = validator.validate(to_neomcp_json(value, subject, path));
    if (issue) {
        throw std::invalid_argument(format_validation_issue(subject, path, *issue));
    }
}

namespace detail {

void validate_json_value_with_cached_schema(const json&        value,
                                            std::string_view   cache_key,
                                            const json&      (*schema_factory)(),
                                            const std::string& subject,
                                            const std::string& path) {
    if (schema_factory == nullptr) {
        throw std::invalid_argument("JSON schema factory must not be null");
    }
    std::string full_key;
    full_key.reserve(cache_key.size() + 1 + path.size());
    full_key.append(cache_key);
    full_key.push_back('\0');
    full_key.append(path);

    std::shared_ptr<const neomcp::json_schema::Validator> validator;
    {
        std::lock_guard<std::mutex> lock(compiled_schema_cache_mutex());
        const auto it = compiled_schema_cache().find(full_key);
        if (it != compiled_schema_cache().end()) {
            validator = it->second;
        }
    }
    if (!validator) {
        auto compiled = std::make_shared<neomcp::json_schema::Validator>(
            compile_schema(schema_factory(), path));
        std::lock_guard<std::mutex> lock(compiled_schema_cache_mutex());
        validator = compiled_schema_cache()
                        .try_emplace(std::move(full_key), std::move(compiled))
                        .first->second;
    }
    const auto issue = validator->validate(to_neomcp_json(value, subject, path));
    if (issue) {
        throw std::invalid_argument(format_validation_issue(subject, path, *issue));
    }
}

} // namespace detail

} // namespace neograph::mcp

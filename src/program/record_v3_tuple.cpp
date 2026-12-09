#include "record_v3_tuple.h"

#include "canonical_json.h"
#include "vouched_text.h"
#include "../core/json_tree.h"
#include "../core/sha256.h"

#if defined(NEOGRAPH_PROGRAM_TESTING)
#include "../core/v3_layer_work_counts.h"
#define NEOGRAPH_V3_LAYER_WORK_SCOPE() ::neograph::detail::V3LayerWorkScope v3_layer_work_scope_guard_
#else
#define NEOGRAPH_V3_LAYER_WORK_SCOPE() ((void)0)
#endif

#include <new>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

#if !defined(__EMSCRIPTEN__)
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define NEOGRAPH_V3_HAS_SSE2 1
#elif defined(__aarch64__) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
#include <arm_neon.h>
#define NEOGRAPH_V3_HAS_NEON 1
#endif
#endif

namespace neograph::program::detail::record_v3 {

using neograph::detail::JsonNode;
using neograph::detail::JsonTree;

namespace {

constexpr std::string_view kSha256Prefix = "sha256:";

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

std::uint32_t narrow_format_code(std::uint64_t format_code) {
    if (format_code > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownFormat, "format_code exceeds uint32");
    }
    return static_cast<std::uint32_t>(format_code);
}

template <typename DepthCache = void>
std::size_t json_container_depth_impl(JsonNode root, const DepthCache* cache) {
    if (!root.is_container()) {
        return 0;
    }
    if constexpr (!std::is_void_v<DepthCache>) {
        if (cache != nullptr) {
            if (const auto* cached = cache->find(root.identity())) {
                return *cached;
            }
        }
    }
    struct Frame {
        JsonNode    val;
        std::size_t depth;
    };
    std::array<Frame, 64> small;
    std::size_t           sp = 0;
    std::vector<Frame>    overflow;
    const auto            push = [&](JsonNode v, std::size_t d) {
        if (sp < small.size() && overflow.empty()) {
            small[sp++] = Frame{v, d};
        } else {
            overflow.push_back(Frame{v, d});
        }
    };
    push(root, 1);
    std::size_t max_depth = 1;
    while (!overflow.empty() || sp > 0) {
        Frame cur;
        if (!overflow.empty()) {
            cur = overflow.back();
            overflow.pop_back();
        } else {
            cur = small[--sp];
        }
        max_depth = std::max(max_depth, cur.depth);
        const auto visit_child = [&](JsonNode child) {
            if (!child.is_container()) {
                return;
            }
            if constexpr (!std::is_void_v<DepthCache>) {
                if (cache != nullptr) {
                    if (const auto* cached = cache->find(child.identity())) {
                        max_depth = std::max(max_depth, cur.depth + *cached);
                        return;
                    }
                }
            }
            push(child, cur.depth + 1);
        };
        if (cur.val.is_array()) {
            for (const JsonNode child : cur.val.elements()) {
                visit_child(child);
            }
        } else if (cur.val.is_object()) {
            for (const auto m : cur.val.members()) {
                visit_child(m.value());
            }
        }
    }
    return max_depth;
}

std::size_t json_container_depth(JsonNode root) {
    return json_container_depth_impl<void>(root, nullptr);
}

bool exceeds_canonical_json_depth(JsonNode root, std::size_t max_depth) {
    if (!root) {
        return false;
    }
    struct Frame {
        JsonNode    val;
        std::size_t depth;
    };
    std::vector<Frame> stack;
    stack.push_back(Frame{root, 1});
    while (!stack.empty()) {
        const Frame cur = stack.back();
        stack.pop_back();
        if (cur.depth > max_depth) {
            return true;
        }
        if (cur.val.is_array()) {
            for (const JsonNode child : cur.val.elements()) {
                stack.push_back(Frame{child, cur.depth + 1});
            }
        } else if (cur.val.is_object()) {
            for (const auto m : cur.val.members()) {
                stack.push_back(Frame{m.value(), cur.depth + 1});
            }
        }
    }
    return false;
}

std::string canonical_bytes_checked(const neograph::json& value) {
    try {
        return neograph::program::detail::canonical_json_bytes(value);
    } catch (const std::invalid_argument& err) {
        if (exceeds_canonical_json_depth(JsonTree::root(value), neograph::detail::MAX_JSON_DEPTH)) {
            fail(RecordV3ErrorCode::DepthExceeded, err.what());
        }
        fail(RecordV3ErrorCode::BadRecordText, err.what());
    }
}

constexpr auto kHexNibbleLut = []() consteval {
    std::array<std::uint8_t, 256> lut{};
    lut.fill(0xffu);
    for (std::uint8_t c = '0'; c <= '9'; ++c) {
        lut[c] = static_cast<std::uint8_t>(c - '0');
    }
    for (std::uint8_t c = 'a'; c <= 'f'; ++c) {
        lut[c] = static_cast<std::uint8_t>(10u + (c - 'a'));
    }
    return lut;
}();

bool decode_own_id_bytes(std::string_view sha256_identity, char* out) noexcept {
    constexpr std::size_t kExpectedLen = kSha256Prefix.size() + kOwnIdBytes * 2u;
    if (sha256_identity.size() != kExpectedLen || !sha256_identity.starts_with(kSha256Prefix)) {
        return false;
    }
    const char* const hex = sha256_identity.data() + kSha256Prefix.size();
    std::uint8_t      bad = 0;
    for (std::size_t i = 0; i < kOwnIdBytes; ++i) {
        const std::uint8_t hi = kHexNibbleLut[static_cast<unsigned char>(hex[i * 2u])];
        const std::uint8_t lo = kHexNibbleLut[static_cast<unsigned char>(hex[i * 2u + 1u])];
        bad |= hi | lo;
        out[i] = static_cast<char>((hi << 4u) | lo);
    }
    return (bad & 0xf0u) == 0u;
}

bool is_envelope_kind(FieldKind kind) noexcept {
    return kind == FieldKind::Format || kind == FieldKind::Version || kind == FieldKind::SelfId;
}

bool format_in_targets(std::uint32_t format_code, std::span<const std::uint32_t> targets) noexcept {
    return std::find(targets.begin(), targets.end(), format_code) != targets.end();
}

struct RawMember {
    std::string_view key;
    JsonNode         val;
};

struct RawMemberBuf {
    std::array<RawMember, 64> inline_buf{};
    std::vector<RawMember>    heap_buf;
    std::size_t               count = 0;

    void push(std::string_view k, JsonNode v) {
        if (count < inline_buf.size()) {
            inline_buf[count++] = RawMember{k, v};
            return;
        }
        if (heap_buf.empty()) {
            heap_buf.reserve(count * 2);
            heap_buf.insert(heap_buf.end(), inline_buf.begin(), inline_buf.end());
        }
        heap_buf.push_back(RawMember{k, v});
        ++count;
    }

    [[nodiscard]] std::span<const RawMember> span() const noexcept {
        if (!heap_buf.empty()) {
            return heap_buf;
        }
        return std::span<const RawMember>(inline_buf.data(), count);
    }
};

std::string_view raw_str_view(JsonNode v) noexcept {
    return v.as_string();
}

struct JsonValueMeasure {
    bool        fits   = false;
    std::size_t bytes  = 0;
    std::size_t height = 0;
};

constexpr std::size_t kJsonNullBytes          = std::string_view("null").size();
constexpr std::size_t kJsonTrueBytes          = std::string_view("true").size();
constexpr std::size_t kJsonFalseBytes         = std::string_view("false").size();
constexpr std::size_t kJsonQuotesBytes        = std::string_view("\"\"").size();
constexpr std::size_t kJsonBracketsBytes      = std::string_view("[]").size();
constexpr std::size_t kJsonBracesBytes        = std::string_view("{}").size();
constexpr std::size_t kJsonCommaBytes         = std::string_view(",").size();
constexpr std::size_t kJsonColonBytes         = std::string_view(":").size();
constexpr std::size_t kJsonShortEscapeExtra   = std::string_view("\\\"").size() - 1;
constexpr std::size_t kJsonControlEscapeExtra = std::string_view("\\u0000").size() - 1;
// Per-number byte charge in validate_json_value_limits (src/core/canonical_json.cpp:209).
constexpr std::size_t kJsonNumberBudgetBytes = 32;

bool add_json_bytes_within_limit(std::size_t& total, std::size_t add, std::size_t limit) noexcept {
    if (add > limit || total > limit - add) {
        return false;
    }
    total += add;
    return true;
}

std::optional<std::size_t> escaped_json_string_limit_bytes(std::string_view value, std::size_t limit) noexcept {
    std::size_t size = 0;
    if (!add_json_bytes_within_limit(size, kJsonQuotesBytes, limit) ||
        !add_json_bytes_within_limit(size, value.size(), limit)) {
        return std::nullopt;
    }
    for (const char ch : value) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte < static_cast<unsigned char>(' ')) {
            if (!add_json_bytes_within_limit(size, kJsonControlEscapeExtra, limit)) {
                return std::nullopt;
            }
        } else if (byte == '"' || byte == '\\') {
            if (!add_json_bytes_within_limit(size, kJsonShortEscapeExtra, limit)) {
                return std::nullopt;
            }
        }
    }
    return size;
}

JsonValueMeasure measure_json_value_limits(JsonNode root, std::size_t root_depth,
                                           std::size_t byte_limit) noexcept {
    if (root_depth > neograph::detail::MAX_JSON_DEPTH) {
        return {};
    }
    struct Frame {
        JsonNode    val;
        std::size_t depth;
    };
    std::vector<Frame> stack;
    stack.push_back(Frame{root, root_depth});
    std::size_t total_bytes = 0;
    std::size_t max_depth   = root_depth;
    while (!stack.empty()) {
        const Frame cur = stack.back();
        stack.pop_back();
        if (cur.depth > neograph::detail::MAX_JSON_DEPTH) {
            return {};
        }
        max_depth = std::max(max_depth, cur.depth);
        const JsonNode v = cur.val;
        switch (v.kind()) {
            case JsonNode::Kind::Null:
                if (!add_json_bytes_within_limit(total_bytes, kJsonNullBytes, byte_limit)) {
                    return {};
                }
                break;
            case JsonNode::Kind::Bool: {
                const std::size_t b = v.as_bool() ? kJsonTrueBytes : kJsonFalseBytes;
                if (!add_json_bytes_within_limit(total_bytes, b, byte_limit)) {
                    return {};
                }
                break;
            }
            case JsonNode::Kind::Unsigned:
            case JsonNode::Kind::Signed:
            case JsonNode::Kind::Real:
                if (!add_json_bytes_within_limit(total_bytes, kJsonNumberBudgetBytes, byte_limit)) {
                    return {};
                }
                break;
            case JsonNode::Kind::String: {
                const auto str_bytes = escaped_json_string_limit_bytes(v.as_string(), byte_limit - total_bytes);
                if (!str_bytes.has_value()) {
                    return {};
                }
                total_bytes += *str_bytes;
                break;
            }
            case JsonNode::Kind::Array: {
                if (!add_json_bytes_within_limit(total_bytes, kJsonBracketsBytes, byte_limit)) {
                    return {};
                }
                bool first = true;
                for (const JsonNode child : v.elements()) {
                    if (!first && !add_json_bytes_within_limit(total_bytes, kJsonCommaBytes, byte_limit)) {
                        return {};
                    }
                    first = false;
                    stack.push_back(Frame{child, cur.depth + 1});
                }
                break;
            }
            case JsonNode::Kind::Object: {
                if (!add_json_bytes_within_limit(total_bytes, kJsonBracesBytes, byte_limit)) {
                    return {};
                }
                bool first = true;
                for (const auto m : v.members()) {
                    if (!first && !add_json_bytes_within_limit(total_bytes, kJsonCommaBytes, byte_limit)) {
                        return {};
                    }
                    first = false;
                    const auto key_bytes = escaped_json_string_limit_bytes(m.name(), byte_limit - total_bytes);
                    if (!key_bytes.has_value()) {
                        return {};
                    }
                    total_bytes += *key_bytes;
                    if (!add_json_bytes_within_limit(total_bytes, kJsonColonBytes, byte_limit)) {
                        return {};
                    }
                    stack.push_back(Frame{m.value(), cur.depth + 1});
                }
                break;
            }
            case JsonNode::Kind::RawText:
                return {};
        }
    }
    return JsonValueMeasure{true, total_bytes, (max_depth - root_depth) + 1};
}

// The own id a record carries in `v`, as raw bytes: PresenceMismatch when absent or null, TypeMismatch when not a
// string, BadDigest when not a sha256 identity.
std::string raw_self_member_bytes(JsonNode v, const char* missing_msg, const char* type_msg) {
    if (!v || v.is_null()) {
        fail(RecordV3ErrorCode::PresenceMismatch, missing_msg);
    }
    if (!v.is_string()) {
        fail(RecordV3ErrorCode::TypeMismatch, type_msg);
    }
    return own_id_bytes(raw_str_view(v));
}

struct ScannedRecordMembers {
    RawMemberBuf members;
    JsonNode     format_val;
    JsonNode     common_version_val;
};

void scan_record_members(const SchemaData& data, JsonNode raw, bool check_common_version,
                         std::string_view common_version_member, ScannedRecordMembers& out) {
    if (!raw.is_object()) {
        fail(RecordV3ErrorCode::BadRecordText, "record must be a JSON object with a string format member");
    }
    for (const auto m : raw.members()) {
        const std::string_view key = m.name();
        const JsonNode         val = m.value();
        if (!out.format_val && key == data.format_member) {
            out.format_val = val;
        }
        if (check_common_version && !out.common_version_val && key == common_version_member) {
            out.common_version_val = val;
        }
        out.members.push(key, val);
    }
    if (!out.format_val.is_string()) {
        fail(RecordV3ErrorCode::BadRecordText, "record must be a JSON object with a string format member");
    }
}

neograph::json parse_strict_and_optionally_check_canonical(std::string_view stored_text, bool require_canonical) {
    neograph::json parsed;
    try {
        parsed = neograph::program::detail::parse_json_strict_v3_layer(stored_text);
    } catch (...) {
        fail(RecordV3ErrorCode::BadRecordText, "record text is not strict JSON");
    }
    if (require_canonical) {
        std::string canonical;
        try {
            canonical = neograph::program::detail::canonical_json_bytes(parsed);
        } catch (...) {
            fail(RecordV3ErrorCode::BadRecordText, "record text cannot be canonicalized");
        }
        if (canonical != stored_text) {
            fail(RecordV3ErrorCode::NotCanonical, "record text is not in canonical JSON form");
        }
    }
    return parsed;
}

std::string canonicalize_embedded_object(const neograph::json& doc_owner, JsonNode value, bool validate_limits) {
    try {
        const neograph::json view = JsonTree::view(doc_owner, value);
        return validate_limits ? neograph::program::detail::canonical_json_bytes(view)
                               : neograph::program::detail::canonical_json_bytes_unchecked(view);
    } catch (...) {
        fail(RecordV3ErrorCode::BadRecordText, "embedded object cannot be canonicalized");
    }
}

struct ParsedEnvelope {
    neograph::json     object;
    const FormatEntry* format   = nullptr;
    const FieldTable*  table    = nullptr;
    std::uint32_t      version  = 0;
    JsonNode           self_val;
};

struct RecordEnvelope {
    const FormatEntry* format   = nullptr;
    const FieldTable*  table    = nullptr;
    std::uint32_t      version  = 0;
    JsonNode           self_val;
};

// The envelope of a record value: a JSON object whose format member is a string naming a registered format, whose
// version member (the format's) is an unsigned integer of 32 bits, and a table for that format and version.
RecordEnvelope check_record_envelope(const SchemaData& data, JsonNode raw) {
    ScannedRecordMembers scanned;
    scan_record_members(data, raw, false, {}, scanned);
    const auto* fmt = find_format(data, raw_str_view(scanned.format_val));
    if (fmt == nullptr) {
        fail(RecordV3ErrorCode::UnknownFormat, "unregistered record format");
    }
    JsonNode version_val;
    JsonNode self_val;
    for (const RawMember& m : scanned.members.span()) {
        if (!version_val && m.key == fmt->version_member) {
            version_val = m.val;
        }
        if (!self_val && m.key == fmt->self_member) {
            self_val = m.val;
        }
    }
    if (!version_val.is_unsigned()) {
        fail(RecordV3ErrorCode::BadRecordText, "record must have an unsigned version member");
    }
    const auto version_u64 = version_val.as_unsigned();
    if (version_u64 > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownTable, "record version exceeds uint32");
    }
    const auto  version = static_cast<std::uint32_t>(version_u64);
    const auto* table   = find_table(data, fmt->code, version);
    if (table == nullptr) {
        fail(RecordV3ErrorCode::UnknownTable, "no field table for the record's format and version");
    }
    return RecordEnvelope{fmt, table, version, self_val};
}

ParsedEnvelope parse_and_check_envelope(const SchemaData& data, std::string_view stored_text, bool require_canonical) {
    neograph::json       parsed = parse_strict_and_optionally_check_canonical(stored_text, require_canonical);
    const RecordEnvelope env    = check_record_envelope(data, JsonTree::root(parsed));
    return ParsedEnvelope{std::move(parsed), env.format, env.table, env.version, env.self_val};
}

void apply_self_id_in_hash(const FormatEntry& format, const FieldTable& table, neograph::json& doc_owner,
                           JsonNode raw) {
    if (table.self_id == SelfIdInHash::Absent) {
        (void)JsonTree::erase_member(raw, format.self_member);
    } else if (table.self_id == SelfIdInHash::EmptyString) {
        JsonTree::put_string(doc_owner, raw, format.self_member, "");
    }
}

std::string content_digest_of_json_object(
    const SchemaData& data, neograph::json& doc_owner, JsonNode raw,
    std::optional<std::span<const std::uint32_t>> allowed_targets = std::nullopt);

void project_shallow_fields_in_place(const SchemaData& data, neograph::json& doc_owner,
                                     JsonNode obj_val, std::span<const FieldDecl> fields);

JsonNode project_shallow_value(const SchemaData& data, neograph::json& doc_owner,
                               JsonNode val, const TypeNode& t) {
    switch (t.kind) {
        case FieldKind::Embedded: {
            if (!val.is_object()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON object for Embedded field");
            }
            const std::string digest =
                content_digest_of_json_object(data, doc_owner, val, targets_of(data, t));
            return JsonTree::make_string(doc_owner, digest);
        }
        case FieldKind::Struct: {
            if (!val.is_object()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON object for Struct field");
            }
            project_shallow_fields_in_place(data, doc_owner, val, fields_of(data, struct_of(data, t)));
            return val;
        }
        case FieldKind::List: {
            if (!val.is_array()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON array for List field");
            }
            const TypeNode& elem_type = element_of(data, t);
            const JsonNode  next_arr  = JsonTree::make_array(doc_owner);
            for (const JsonNode item : val.elements()) {
                if (item.is_null() && elem_type.kind != FieldKind::Json) {
                    fail(RecordV3ErrorCode::TypeMismatch, "null element in non-Json List");
                }
                JsonTree::arr_append(next_arr, project_shallow_value(data, doc_owner, item, elem_type));
            }
            return next_arr;
        }
        default:
            return val;
    }
}

void project_shallow_fields_in_place(const SchemaData& data, neograph::json& doc_owner,
                                     JsonNode obj_val, std::span<const FieldDecl> fields) {
    for (const FieldDecl& f : fields) {
        const TypeNode& t = type_of(data, f);
        if (is_envelope_kind(t.kind)) {
            continue;
        }
        const JsonNode val = obj_val.member(f.name);
        if (!val || val.is_null()) {
            // A child that is not there cannot be bound by its digest: a required slot must hold one, and a slot that
            // is set only when it has a child never holds a null.
            if (t.kind == FieldKind::Embedded &&
                (f.presence == Presence::Required || (f.presence == Presence::AbsentUnlessSet && val.is_valid()))) {
                fail(RecordV3ErrorCode::PresenceMismatch,
                     f.presence == Presence::Required ? "required embedded member is missing or null"
                                                      : "absent-unless-set embedded member is null");
            }
            continue;
        }
        const JsonNode next = project_shallow_value(data, doc_owner, val, t);
        if (next.identity() != val.identity()) {
            JsonTree::put_member(doc_owner, obj_val, f.name, next);
        }
    }
}

std::string content_digest_of_json_object(const SchemaData& data, neograph::json& doc_owner, JsonNode raw,
                                          std::optional<std::span<const std::uint32_t>> allowed_targets) {
    ScannedRecordMembers scanned;
    scan_record_members(data, raw, false, {}, scanned);
    const FormatEntry* const fmt = find_format(data, raw_str_view(scanned.format_val));
    if (fmt == nullptr) {
        fail(RecordV3ErrorCode::UnknownFormat, "unregistered embedded record format");
    }
    if (allowed_targets.has_value() && !format_in_targets(fmt->code, *allowed_targets)) {
        fail(RecordV3ErrorCode::WrongTargetFormat, "embedded record format is not in declared target list");
    }
    JsonNode version_val;
    JsonNode self_val;
    for (const RawMember& m : scanned.members.span()) {
        if (!version_val && m.key == fmt->version_member) {
            version_val = m.val;
        }
        if (!self_val && m.key == fmt->self_member) {
            self_val = m.val;
        }
    }
    if (!version_val.is_unsigned()) {
        fail(RecordV3ErrorCode::BadRecordText, "embedded record must have an unsigned version member");
    }
    const auto version_u64 = version_val.as_unsigned();
    if (version_u64 > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownTable, "embedded record version exceeds uint32");
    }
    const FieldTable* const table = find_table(data, fmt->code, static_cast<std::uint32_t>(version_u64));
    if (table == nullptr) {
        fail(RecordV3ErrorCode::UnknownTable, "no field table for embedded record format and version");
    }
    if (!fmt->own_id || table->self_id == SelfIdInHash::NoOwnId) {
        fail(RecordV3ErrorCode::WrongTargetFormat, "embedded record format has no own id");
    }
    if (fmt->content_domain.empty() && table->omitted_count > 0) {
        fail(RecordV3ErrorCode::WrongTargetFormat,
             "record format omits members from own_id without declaring content_domain");
    }
    const std::string expected_own_id = own_id_text(
        raw_self_member_bytes(self_val, "embedded record has no id", "embedded record id must be a string"));

    if (table->rule == HashRule::Shallow) {
        project_shallow_fields_in_place(data, doc_owner, raw, fields_of(data, *table));
    }
    apply_self_id_in_hash(*fmt, *table, doc_owner, raw);
    const neograph::json view = JsonTree::view(doc_owner, raw);

    if (!fmt->content_domain.empty()) {
        const std::string content_bytes = canonical_bytes_checked(view);
        std::string       content_digest =
            neograph::program::detail::sha256_identity(fmt->preamble, fmt->content_domain, content_bytes);
        for (const std::string_view member : omitted_of(data, *table)) {
            (void)JsonTree::erase_member(raw, member);
        }
        const std::string id_bytes =
            (table->omitted_count == 0) ? content_bytes : canonical_bytes_checked(view);
        const std::string computed_id =
            neograph::program::detail::sha256_identity(fmt->preamble, table->domain, id_bytes);
        if (computed_id != expected_own_id) {
            fail(RecordV3ErrorCode::IdMismatch, "embedded record id differs from the id its content gives");
        }
        return content_digest;
    }

    const std::string id_bytes = canonical_bytes_checked(view);
    const std::string computed_id =
        neograph::program::detail::sha256_identity(fmt->preamble, table->domain, id_bytes);
    if (computed_id != expected_own_id) {
        fail(RecordV3ErrorCode::IdMismatch, "embedded record id differs from the id its content gives");
    }
    return computed_id;
}

std::string compute_content_digest_from_text(const SchemaData& data, std::string_view text) {
    neograph::json parsed;
    try {
        parsed = neograph::program::detail::parse_json_strict_v3_layer(text);
    } catch (...) {
        fail(RecordV3ErrorCode::BadRecordText, "record text is not strict JSON");
    }
    return content_digest_of_json_object(data, parsed, JsonTree::mutable_root(parsed));
}

std::string digest_from_prepared_object(const SchemaData& data, const FormatEntry& format, const FieldTable& table,
                                        neograph::json object, std::string* out_content_digest,
                                        bool compute_content_digest) {
    if (table.self_id == SelfIdInHash::NoOwnId) {
        return "";
    }
    const JsonNode raw = JsonTree::mutable_root(object);
    if (table.rule == HashRule::Shallow) {
        project_shallow_fields_in_place(data, object, raw, fields_of(data, table));
    }
    apply_self_id_in_hash(format, table, object, raw);
    if (compute_content_digest && out_content_digest != nullptr && !format.content_domain.empty()) {
        const std::string content_bytes = canonical_bytes_checked(object);
        *out_content_digest =
            neograph::program::detail::sha256_identity(format.preamble, format.content_domain, content_bytes);
    }
    for (const std::string_view member : omitted_of(data, table)) {
        (void)JsonTree::erase_member(raw, member);
    }
    const std::string bytes = canonical_bytes_checked(object);
    const std::string id    = neograph::program::detail::sha256_identity(format.preamble, table.domain, bytes);
    if (compute_content_digest && out_content_digest != nullptr && format.content_domain.empty() &&
        table.omitted_count == 0) {
        *out_content_digest = id;
    }
    return id;
}

// Identity hash over a parsed envelope: delegates through digest_from_prepared_object, projecting shallow fields when
// table.rule == HashRule::Shallow and preserving Text-era canonicalisation behavior otherwise.
std::string own_id_of(const SchemaData& data, const FormatEntry& format, const FieldTable& table,
                      neograph::json object) {
    return digest_from_prepared_object(data, format, table, std::move(object), nullptr, false);
}

// IdMismatch unless `own_id`, raw bytes, is the id today's rule gives `object`, a record of an own-id table.
void require_content_gives(const SchemaData& data, const FormatEntry& format, const FieldTable& table,
                           neograph::json object, std::string_view own_id) {
    if (own_id_of(data, format, table, std::move(object)) != own_id_text(own_id)) {
        fail(RecordV3ErrorCode::IdMismatch, "record id differs from the id its content gives");
    }
}

// The comparison verify_own_id makes of the id today's rule gives a record with its entry's own id: nothing when the
// rule gives no id (a table without an own id), BadOwnId when the entry carries none, IdMismatch when it carries
// another.
void require_entry_own_id(std::string_view computed, const SegmentEntry& entry) {
    if (computed.empty()) {
        return;
    }
    if (!entry.own_id.has_value()) {
        fail(RecordV3ErrorCode::BadOwnId, "format requires an own id, but entry has none");
    }
    if (computed != own_id_text(*entry.own_id)) {
        fail(RecordV3ErrorCode::IdMismatch, "rebuilt record id differs from entry own_id");
    }
}

// verify_own_id of a record by the value a rebuild built, whose canonical text the rebuild gave: the text is that
// value's canonical bytes, so a strict parse of it gives the same members and the same canonical bytes for each and
// refuses nothing the canonical writer let through. The envelope is checked on the value with the checks a parse of
// the text gets, and the id is today's rule over a copy of the value (the rule edits the record it hashes). A table
// without an own id gives no id: nothing is copied or hashed.
void verify_own_id_of_rebuilt_value(const SchemaData& data, const neograph::json& value, const SegmentEntry& entry) {
    const RecordEnvelope env = check_record_envelope(data, JsonTree::root(value));
    if (env.table->self_id == SelfIdInHash::NoOwnId) {
        return;
    }
    require_entry_own_id(own_id_of(data, *env.format, *env.table, neograph::json(value)), entry);
}

// A visible entry is the record its text holds. Its text is refused as add_record's front door refuses a text, and the
// entry with BadScope when its format code or version is not the text's. For a table with an own id: BadOwnId unless
// the entry's own id has kOwnIdBytes bytes, the self member refusals of add_record, and IdMismatch when the text's self
// member is not the entry's own id or not the id the text's content gives. For a table without one: BadOwnId when the
// entry carries an own id.
void check_visible_entry(const SchemaData& data, VisibleEntry& entry, bool populate_content_digest,
                         CheckCounter* counter) {
    if (counter != nullptr) {
        counter->fetch_add(1, std::memory_order_relaxed);
    }
    ParsedEnvelope env = parse_and_check_envelope(data, entry.text, true);
    entry.json_depth   = json_container_depth(JsonTree::root(env.object));
    if (env.format->code != entry.format_code || env.version != entry.storage_schema_version) {
        fail(RecordV3ErrorCode::BadScope, "visible entry format code or version differs from its text's");
    }
    if (env.table->self_id == SelfIdInHash::NoOwnId) {
        if (!entry.own_id.empty() || !entry.content_digest.empty()) {
            fail(RecordV3ErrorCode::BadOwnId, "visible entry carries an own id its table does not have");
        }
        return;
    }
    if (entry.own_id.size() != kOwnIdBytes) {
        fail(RecordV3ErrorCode::BadOwnId, "visible entry own id must be exactly kOwnIdBytes bytes");
    }
    const std::string self_member =
        raw_self_member_bytes(env.self_val, "missing SelfId field", "SelfId field must be a string");
    if (self_member != entry.own_id) {
        fail(RecordV3ErrorCode::IdMismatch, "visible entry own id differs from the id its text names");
    }
    if (!entry.content_digest.empty()) {
        if (!neograph::detail::is_sha256_identity(entry.content_digest)) {
            fail(RecordV3ErrorCode::BadDigest, "visible entry content_digest is not a sha256 identity");
        }
        std::string       computed_digest;
        const std::string computed_id = digest_from_prepared_object(
            data, *env.format, *env.table, std::move(env.object), &computed_digest, true);
        if (computed_id != own_id_text(self_member)) {
            fail(RecordV3ErrorCode::IdMismatch, "record id differs from the id its content gives");
        }
        if (computed_digest.empty() || entry.content_digest != computed_digest) {
            fail(RecordV3ErrorCode::IdMismatch,
                 "visible entry content_digest differs from the digest its content gives");
        }
        return;
    }
    if (populate_content_digest) {
        std::string computed_digest;
        const std::string computed_id = digest_from_prepared_object(
            data, *env.format, *env.table, std::move(env.object), &computed_digest, true);
        if (computed_id != own_id_text(self_member)) {
            fail(RecordV3ErrorCode::IdMismatch, "record id differs from the id its content gives");
        }
        if (!computed_digest.empty()) {
            entry.content_digest = std::move(computed_digest);
        }
        return;
    }
    require_content_gives(data, *env.format, *env.table, std::move(env.object), self_member);
    if (env.format->content_domain.empty() && env.table->omitted_count == 0) {
        entry.content_digest = own_id_text(self_member);
    }
}

// The visible entries of the lists, in order, as long as `visit` answers false; true when it answered true.
template <typename Visit>
bool any_visible(const std::vector<CheckedRunPtr>& runs, Visit&& visit) {
    for (const CheckedRunPtr& run : runs) {
        for (const VisibleEntry& entry : run->entries()) {
            if (visit(entry)) {
                return true;
            }
        }
    }
    return false;
}

// BadScope when the segment's sequence is 0 or a visible entry's sequence is not below it, or a run is null;
// DuplicateEntry when two visible entries share (format_code, own_id) from different segments or conflicting content.
void check_checked_scope(const SchemaData& data, const CheckedScope& scope) {
    if (scope.sequence == 0) {
        fail(RecordV3ErrorCode::BadScope, "segment sequence must be at least 1");
    }
    for (const CheckedRunPtr& run : scope.first_segment) {
        if (run == nullptr) {
            fail(RecordV3ErrorCode::BadScope, "first_segment holds a null run");
        }
        if (!run->entries().empty() && run->max_sequence() >= scope.sequence) {
            fail(RecordV3ErrorCode::BadScope, "first_segment entry sequence out of range");
        }
    }
    for (const CheckedRunPtr& run : scope.frame_prefix) {
        if (run == nullptr) {
            fail(RecordV3ErrorCode::BadScope, "frame_prefix holds a null run");
        }
        if (!run->entries().empty() && run->max_sequence() >= scope.sequence) {
            fail(RecordV3ErrorCode::BadScope, "frame_prefix entry sequence out of range");
        }
    }
    std::vector<const CheckedRun*> seen_runs;
    seen_runs.reserve(scope.first_segment.size() + scope.frame_prefix.size());
    const auto visit_run = [&](const CheckedRun* run) {
        if (std::find(seen_runs.begin(), seen_runs.end(), run) != seen_runs.end()) {
            return;
        }
        const auto& cur = run->entries();
        for (std::size_t i = 0; i < cur.size(); ++i) {
            for (std::size_t k = 0; k < i; ++k) {
                if (visible_entries_conflict(data, cur[k], cur[i])) {
                    fail(RecordV3ErrorCode::DuplicateEntry, "scope run holds conflicting entries for one own_id");
                }
            }
            for (const CheckedRun* prev : seen_runs) {
                for (const VisibleEntry& ve : prev->entries()) {
                    if (visible_entries_conflict(data, ve, cur[i])) {
                        fail(RecordV3ErrorCode::DuplicateEntry, "scope holds conflicting entries for one own_id");
                    }
                }
            }
        }
        seen_runs.push_back(run);
    };
    for (const CheckedRunPtr& run : scope.first_segment) {
        visit_run(run.get());
    }
    for (const CheckedRunPtr& run : scope.frame_prefix) {
        visit_run(run.get());
    }
}

std::uint64_t max_sequence_of(const std::vector<VisibleEntry>& entries) {
    std::uint64_t out = 0;
    for (const VisibleEntry& entry : entries) {
        out = std::max(out, entry.sequence);
    }
    return out;
}

std::size_t next_pow2_at_least(std::size_t n) noexcept {
    std::size_t cap = 8;
    while (cap < n) {
        cap <<= 1u;
    }
    return cap;
}

std::size_t hash_table_key(std::uint64_t key) noexcept {
    key ^= key >> 30u;
    key *= 0xbf58476d1ce4e5b9ULL;
    key ^= key >> 27u;
    key *= 0x94d049bb133111ebULL;
    key ^= key >> 31u;
    return static_cast<std::size_t>(key);
}

struct EncodeJsonOutcome {
    bool        has_descendant_blob = false;
    std::size_t max_rel_depth       = 0;
};

EncodeJsonOutcome encode_raw_json_at(std::string&              out,
                                       JsonNode                  value,
                                       std::size_t               depth,
                                       std::size_t               max_depth,
                                       std::uint64_t             container_version,
                                       SharedBlobStager*         stager,
                                       std::vector<std::string>* segment_digests) {
    const auto kind = value.kind();
    switch (kind) {
        case JsonNode::Kind::Null:
            cbor_append_null(out);
            return {};
        case JsonNode::Kind::Bool:
            cbor_append_bool(out, value.as_bool());
            return {};
        case JsonNode::Kind::Unsigned:
            cbor_append_uint(out, value.as_unsigned());
            return {};
        case JsonNode::Kind::Signed:
            cbor_append_int(out, value.as_signed());
            return {};
        case JsonNode::Kind::Real: {
            const double d = value.as_real();
            if (!std::isfinite(d)) {
                fail(RecordV3ErrorCode::UnsupportedFloat, "non-finite float in JSON value");
            }
            cbor_append_float64(out, d);
            return {};
        }
        case JsonNode::Kind::RawText:
            fail(RecordV3ErrorCode::TypeMismatch, "unsupported JSON value kind");
        case JsonNode::Kind::String:
        case JsonNode::Kind::Array:
        case JsonNode::Kind::Object:
            break;
    }

    if (kind != JsonNode::Kind::String && depth + 1 > max_depth) {
        fail(RecordV3ErrorCode::DepthExceeded,
             kind == JsonNode::Kind::Array ? "JSON array exceeds max_depth" : "JSON object exceeds max_depth");
    }

    const std::size_t threshold = (container_version >= 2 && stager != nullptr) ? stager->threshold_bytes() : 0;
    const bool        check_blob =
        (threshold > 0) &&
        (kind != JsonNode::Kind::String || value.as_string().size() + 9u >= threshold);
    SharedBlobWriteMemo* const memo = check_blob ? stager->write_memo() : nullptr;

    neograph::detail::ImmutableNodeIdentity imm_id;
    if (memo != nullptr && memo->budget_bytes() > 0) {
        imm_id = value.immutable_identity();
        if (imm_id) {
            if (std::optional<SharedBlobWriteMemo::Hit> hit = memo->find(imm_id, threshold)) {
                if (hit->max_rel_depth > max_depth || depth > max_depth - hit->max_rel_depth) {
                    fail(RecordV3ErrorCode::DepthExceeded, "memoized JSON value exceeds max_depth");
                }
                cbor_append_bytes(out, hit->digest);
                stager->stage(hit->digest, hit->raw_bytes_len, hit->max_rel_depth, hit->body);
                if (segment_digests != nullptr) {
                    segment_digests->push_back(std::move(hit->digest));
                }
                return EncodeJsonOutcome{true, static_cast<std::size_t>(hit->max_rel_depth)};
            }
        }
    }

    const std::size_t start              = out.size();
    bool              has_desc_blob      = false;
    std::size_t       local_max_rel_depth = (kind == JsonNode::Kind::String) ? 0u : 1u;

    if (kind == JsonNode::Kind::String) {
        const std::string_view s = value.as_string();
        try {
            neograph::detail::validate_utf8(s);
        } catch (...) {
            fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in JSON string");
        }
        cbor_append_text(out, s);
    } else if (kind == JsonNode::Kind::Array) {
        cbor_append_array_head(out, value.size());
        for (const JsonNode elem : value.elements()) {
            const EncodeJsonOutcome child =
                encode_raw_json_at(out, elem, depth + 1, max_depth, container_version, stager, segment_digests);
            has_desc_blob       = has_desc_blob || child.has_descendant_blob;
            local_max_rel_depth = std::max(local_max_rel_depth, 1u + child.max_rel_depth);
        }
    } else {
        const auto emit_members = [&](RawMember* begin, RawMember* end) {
            std::sort(begin, end, [](const RawMember& lhs, const RawMember& rhs) { return lhs.key < rhs.key; });
            cbor_append_map_head(out, static_cast<std::size_t>(end - begin));
            for (const RawMember* m = begin; m != end; ++m) {
                cbor_append_text(out, m->key);
                const EncodeJsonOutcome child = encode_raw_json_at(
                    out, m->val, depth + 1, max_depth, container_version, stager, segment_digests);
                has_desc_blob       = has_desc_blob || child.has_descendant_blob;
                local_max_rel_depth = std::max(local_max_rel_depth, 1u + child.max_rel_depth);
            }
        };
        const std::size_t member_count = value.size();
        if (member_count <= 16) {
            std::array<RawMember, 16> small;
            std::size_t               count = 0;
            bool                      overflowed = false;
            for (const auto m : value.members()) {
                const std::string_view key = m.name();
                try {
                    neograph::detail::validate_utf8(key);
                } catch (...) {
                    fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in JSON object key");
                }
                if (count == small.size()) {
                    std::vector<RawMember> members(small.begin(), small.end());
                    members.reserve(std::max<std::size_t>(member_count, count + 1));
                    members.push_back(RawMember{key, m.value()});
                    emit_members(members.data(), members.data() + members.size());
                    overflowed = true;
                    break;
                }
                small[count++] = RawMember{key, m.value()};
            }
            if (!overflowed) {
                emit_members(small.data(), small.data() + count);
            }
        } else {
            std::vector<RawMember> members;
            members.reserve(member_count);
            for (const auto m : value.members()) {
                const std::string_view key = m.name();
                try {
                    neograph::detail::validate_utf8(key);
                } catch (...) {
                    fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in JSON object key");
                }
                members.push_back(RawMember{key, m.value()});
            }
            emit_members(members.data(), members.data() + members.size());
        }
    }

    const std::size_t raw_len = out.size() - start;
    if (check_blob && !has_desc_blob && raw_len >= threshold) {
        auto        body   = std::make_shared<const std::string>(out.data() + start, raw_len);
        std::string digest = compute_shared_blob_digest(*body);
        out.resize(start);
        cbor_append_bytes(out, digest);
        if (memo != nullptr && imm_id) {
            memo->keep(imm_id, threshold,
                       SharedBlobWriteMemo::Hit{digest, raw_len, local_max_rel_depth, body});
        }
        stager->stage(digest, raw_len, local_max_rel_depth, std::move(body));
        if (segment_digests != nullptr) {
            segment_digests->push_back(std::move(digest));
        }
        return EncodeJsonOutcome{true, local_max_rel_depth};
    }

    return EncodeJsonOutcome{has_desc_blob, local_max_rel_depth};
}

// A real in a record's JSON slot is stored only as the real its canonical text spells: the writer parses that text, and
// a number spelled without a fraction or an exponent parses as an integer, which the writer stores as an integer. A real
// the text would turn into an integer (an integral value, or negative zero) is another encoding of the same record.
//
// A real with a fractional part is skipped without the round trip. That is an exact property, not a threshold: the text of
// a finite double reads back as that same double, so a text without a fraction or an exponent (the only spelling an integer
// takes) can only be the text of an integral double, and a double with a fractional part is always spelled with one of them.
void require_real_survives_canonical_text(double value) {
    if (value != std::trunc(value)) {
        return;
    }
    neograph::json again;
    try {
        again = neograph::detail::parse_json_strict(neograph::detail::canonical_json_bytes_unchecked(neograph::json(value)));
    } catch (const std::bad_alloc&) {
        throw;  // a shortage of memory is not a property of the stored bytes
    } catch (...) {
        fail(RecordV3ErrorCode::NotCanonical, "a real in a JSON slot has no canonical text");
    }
    if (!again.is_number_float()) {
        fail(RecordV3ErrorCode::NotCanonical, "a real in a JSON slot is spelled as an integer by the canonical text");
    }
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
thread_local JsonObjectDecodeWork g_json_object_decode_work{};
#endif

neograph::json decode_json_at(CborReader&                  reader,
                              std::size_t                  depth,
                              std::size_t                  max_depth,
                              bool                         record_slot,
                              const JsonBlobDecodeContext& ctx,
                              std::size_t*                 max_reached_depth) {
    if (max_reached_depth != nullptr) {
        *max_reached_depth = std::max(*max_reached_depth, depth);
    }
    const CborHead head = reader.peek_head();
    switch (head.major) {
        case 0: {
            const auto v = reader.read_uint();
            return neograph::json(static_cast<unsigned long long>(v));
        }
        case 1: {
            const auto v = reader.read_int();
            return neograph::json(static_cast<long long>(v));
        }
        case 2: {
            if (ctx.container_version < 2) {
                fail(RecordV3ErrorCode::TypeMismatch, "CBOR byte string is not valid in JSON value");
            }
            const std::string_view digest = reader.read_bytes();
            if (digest.size() != kOwnIdBytes) {
                fail(RecordV3ErrorCode::TypeMismatch, "shared blob reference byte string must be 32 bytes");
            }
            if (ctx.observed_digests != nullptr) {
                ctx.observed_digests->emplace_back(digest);
            }
            if (ctx.resolver == nullptr) {
                fail(RecordV3ErrorCode::MissingReference, "shared blob resolver is required to decode blob reference");
            }
            std::optional<ResolvedSharedBlob> resolved = ctx.resolver->resolve(digest, record_slot, ctx.bypass_cache);
            if (!resolved.has_value() || !resolved->frozen_json.has_value()) {
                fail(RecordV3ErrorCode::MissingReference, "missing shared blob referenced by JSON value");
            }
            if (resolved->max_rel_depth > max_depth || depth > max_depth - resolved->max_rel_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "shared blob nesting exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + static_cast<std::size_t>(resolved->max_rel_depth));
            }
            if (record_slot && !resolved->verified_slot) {
                verify_frozen_json_slot_reals(*resolved->frozen_json);
            }
            return *resolved->frozen_json;
        }
        case 3: {
            const std::string_view s = reader.read_text();
            try {
                neograph::detail::validate_utf8(s);
            } catch (...) {
                fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in CBOR text");
            }
            return neograph::json(s);
        }
        case 4: {
            if (depth + 1 > max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "CBOR array in JSON value exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + 1);
            }
            const std::uint64_t count = reader.read_array();
            neograph::json arr = neograph::json::array();
            for (std::uint64_t i = 0; i < count; ++i) {
                arr.push_back(decode_json_at(reader, depth + 1, max_depth, record_slot, ctx, max_reached_depth));
            }
            return arr;
        }
        case 5: {
            if (depth + 1 > max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "CBOR map in JSON value exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + 1);
            }
            const std::uint64_t count = reader.read_map();
            neograph::json obj = neograph::json::object();
            std::optional<std::string> prev_key;
            for (std::uint64_t i = 0; i < count; ++i) {
                const CborHead key_head = reader.peek_head();
                if (key_head.major != 3) {
                    fail(RecordV3ErrorCode::TypeMismatch, "CBOR map key in JSON value must be text");
                }
                const std::string_view key_sv = reader.read_text();
                try {
                    neograph::detail::validate_utf8(key_sv);
                } catch (...) {
                    fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in CBOR map key");
                }
#if defined(NEOGRAPH_PROGRAM_TESTING)
                if (prev_key.has_value()) {
                    ++g_json_object_decode_work.order_comparisons;
                }
#endif
                if (prev_key.has_value() && !(std::string_view(*prev_key) < key_sv)) {
                    fail(RecordV3ErrorCode::UnsortedMapKeys, "CBOR map keys must be strictly ascending");
                }
                prev_key = std::string(key_sv);
                // The keys are strictly ascending, so the object holds no member of this key: the member is appended,
                // without the search of the members before it that an insertion by key makes.
                JsonTree::append_member(
                    obj, *prev_key, decode_json_at(reader, depth + 1, max_depth, record_slot, ctx, max_reached_depth));
#if defined(NEOGRAPH_PROGRAM_TESTING)
                ++g_json_object_decode_work.members_inserted;
#endif
            }
            return obj;
        }
        case 7: {
            if (head.info == 20 || head.info == 21) {
                return neograph::json(reader.read_bool());
            }
            if (head.info == 22) {
                reader.read_null();
                return neograph::json(nullptr);
            }
            if (head.info == 27) {
                const double d = reader.read_float64();
                if (!std::isfinite(d)) {
                    fail(RecordV3ErrorCode::UnsupportedFloat, "non-finite float64 in JSON value");
                }
                if (record_slot) {
                    require_real_survives_canonical_text(d);
                }
                return neograph::json(d);
            }
            fail(RecordV3ErrorCode::TypeMismatch, "unsupported CBOR simple value in JSON value");
        }
        default:
            fail(RecordV3ErrorCode::TypeMismatch, "unsupported CBOR major type in JSON value");
    }
}

std::size_t checked_run_bytes(const std::vector<VisibleEntry>& entries) noexcept {
    std::size_t bytes = sizeof(CheckedRun) + entries.size() * sizeof(VisibleEntry);
    for (const VisibleEntry& entry : entries) {
        bytes += entry.own_id.size() * sizeof(std::string::value_type);
        bytes += entry.text.size() * sizeof(std::string::value_type);
        bytes += entry.content_digest.size() * sizeof(std::string::value_type);
    }
    return bytes;
}

bool scope_or_entries_have_shallow(const SchemaData& data, const std::vector<VisibleEntry>& entries) noexcept {
    for (const VisibleEntry& entry : entries) {
        const FieldTable* const table = find_table(data, entry.format_code, entry.storage_schema_version);
        if (table != nullptr && table->rule == HashRule::Shallow) {
            return true;
        }
    }
    return false;
}

bool segment_has_shallow(const SchemaData& data, const std::vector<SegmentEntry>& entries) noexcept {
    for (const SegmentEntry& entry : entries) {
        if (entry.format_code > std::numeric_limits<std::uint32_t>::max() ||
            entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
            continue;
        }
        const FieldTable* const table = find_table(data, static_cast<std::uint32_t>(entry.format_code),
                                                   static_cast<std::uint32_t>(entry.storage_schema_version));
        if (table != nullptr && table->rule == HashRule::Shallow) {
            return true;
        }
    }
    return false;
}

constexpr std::uint64_t kSwarByteOnes  = 0x0101010101010101ULL;
constexpr std::uint64_t kSwarByteHighs = 0x8080808080808080ULL;

inline bool swar_has_zero_byte(std::uint64_t word) noexcept {
    return ((word - kSwarByteOnes) & ~word & kSwarByteHighs) != 0;
}

inline std::size_t unescaped_json_string_prefix(const char* p, std::size_t n) noexcept {
    std::size_t count = 0;
#if defined(NEOGRAPH_V3_HAS_SSE2)
    const __m128i v_e0     = _mm_set1_epi8(static_cast<char>(0xE0));
    const __m128i v_zero   = _mm_setzero_si128();
    const __m128i v_quote  = _mm_set1_epi8('"');
    const __m128i v_bslash = _mm_set1_epi8('\\');
    while (n - count >= 32) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count + 16));
        const __m128i h0 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v0, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const __m128i h1 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v1, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v1, v_quote), _mm_cmpeq_epi8(v1, v_bslash)));
        if (_mm_movemask_epi8(_mm_or_si128(h0, h1)) != 0) {
            const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
            if (m0 != 0) {
                return count + static_cast<std::size_t>(std::countr_zero(m0));
            }
            const unsigned m1 = static_cast<unsigned>(_mm_movemask_epi8(h1));
            return count + 16 + static_cast<std::size_t>(std::countr_zero(m1));
        }
        count += 32;
    }
    if (n - count >= 16) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i h0 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v0, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
        if (m0 != 0) {
            return count + static_cast<std::size_t>(std::countr_zero(m0));
        }
        count += 16;
    }
#elif defined(NEOGRAPH_V3_HAS_NEON)
    const uint8x16_t v_20     = vdupq_n_u8(0x20u);
    const uint8x16_t v_quote  = vdupq_n_u8(static_cast<std::uint8_t>('"'));
    const uint8x16_t v_bslash = vdupq_n_u8(static_cast<std::uint8_t>('\\'));
    while (n - count >= 32) {
        const uint8x16_t v0 = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + count));
        const uint8x16_t v1 = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + count + 16));
        const uint8x16_t h0 = vorrq_u8(vcltq_u8(v0, v_20), vorrq_u8(vceqq_u8(v0, v_quote), vceqq_u8(v0, v_bslash)));
        const uint8x16_t h1 = vorrq_u8(vcltq_u8(v1, v_20), vorrq_u8(vceqq_u8(v1, v_quote), vceqq_u8(v1, v_bslash)));
        if (vmaxvq_u8(vorrq_u8(h0, h1)) != 0) {
            if (vmaxvq_u8(h0) == 0) {
                count += 16;
            }
            break;
        }
        count += 32;
    }
    while (n - count >= 16) {
        const uint8x16_t v0 = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + count));
        const uint8x16_t h0 = vorrq_u8(vcltq_u8(v0, v_20), vorrq_u8(vceqq_u8(v0, v_quote), vceqq_u8(v0, v_bslash)));
        if (vmaxvq_u8(h0) != 0) {
            break;
        }
        count += 16;
    }
#else
    while (n - count >= sizeof(std::uint64_t)) {
        std::uint64_t word = 0;
        std::memcpy(&word, p + count, sizeof(word));
        if (swar_has_zero_byte(word & 0xE0E0E0E0E0E0E0E0ULL) ||
            swar_has_zero_byte(word ^ 0x2222222222222222ULL) ||
            swar_has_zero_byte(word ^ 0x5C5C5C5C5C5C5C5CULL)) {
            break;
        }
        count += sizeof(word);
    }
#endif
    while (count < n) {
        const unsigned char c = static_cast<unsigned char>(p[count]);
        if (c < 0x20u || c == '"' || c == '\\') {
            break;
        }
        ++count;
    }
    return count;
}

bool skip_canonical_json_string(std::string_view text, std::size_t& pos) noexcept {
    const std::size_t n = text.size();
    const char* const p = text.data();
    if (pos >= n || p[pos] != '"') {
        return false;
    }
    ++pos;
    while (pos < n) {
        pos += unescaped_json_string_prefix(p + pos, n - pos);
        if (pos >= n) {
            return false;
        }
        const unsigned char c = static_cast<unsigned char>(p[pos++]);
        if (c == '"') {
            return true;
        }
        if (c != '\\' || pos >= n || static_cast<unsigned char>(p[pos]) < 0x20u) {
            return false;
        }
        ++pos;
    }
    return false;
}

bool parse_plain_json_key(std::string_view text, std::size_t& pos, std::string_view& key_out) noexcept {
    if (pos >= text.size() || text[pos] != '"') {
        return false;
    }
    const std::size_t start = ++pos;
    while (pos < text.size()) {
        const char c = text[pos];
        if (static_cast<unsigned char>(c) < 0x20u || c == '\\') {
            return false;
        }
        if (c == '"') {
            key_out = text.substr(start, pos - start);
            ++pos;
            return true;
        }
        ++pos;
    }
    return false;
}

bool skip_canonical_json_value(std::string_view text, std::size_t& pos) noexcept {
    if (pos >= text.size()) {
        return false;
    }
    const char first = text[pos];
    if (first == '"') {
        return skip_canonical_json_string(text, pos);
    }
    if (first == '{' || first == '[') {
        std::size_t depth = 1;
        ++pos;
        while (pos < text.size() && depth > 0) {
            const char c = text[pos];
            if (c == '"') {
                if (!skip_canonical_json_string(text, pos)) {
                    return false;
                }
                continue;
            }
            if (static_cast<unsigned char>(c) <= 0x20u) {
                return false;
            }
            if (c == '{' || c == '[') {
                ++depth;
            } else if (c == '}' || c == ']') {
                --depth;
            }
            ++pos;
        }
        return depth == 0;
    }
    const std::size_t start = pos;
    while (pos < text.size()) {
        const char c = text[pos];
        if (c == ',' || c == '}' || c == ']') {
            break;
        }
        if (static_cast<unsigned char>(c) <= 0x20u) {
            return false;
        }
        ++pos;
    }
    return pos > start;
}

}  // namespace

[[nodiscard]] inline std::uint64_t hash_schema_key(std::string_view key) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (const unsigned char ch : key) {
        h ^= ch;
        h *= 1099511628211ULL;
    }
    return h;
}

struct FieldListLookup {
    struct Slot {
        std::string_view name;
        std::uint64_t    hash        = 0;
        std::uint16_t    field_index = kNoIndex;
    };

    std::vector<Slot> slots;
    std::size_t       mask        = 0;
    std::size_t       tuple_count = 0;

    FieldListLookup(const SchemaData& data, std::span<const FieldDecl> fields, bool is_table) {
        if (!fields.empty()) {
            const std::size_t cap = next_pow2_at_least(fields.size() * 4);
            slots.resize(cap);
            mask = cap - 1;
        }
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const FieldDecl& f = fields[i];
            if (!is_table || !is_envelope_kind(type_of(data, f).kind)) {
                ++tuple_count;
            }
            const std::uint64_t h   = hash_schema_key(f.name);
            std::size_t         pos = static_cast<std::size_t>(h) & mask;
            while (slots[pos].field_index != kNoIndex) {
                if (slots[pos].hash == h && slots[pos].name == f.name) {
                    break;
                }
                pos = (pos + 1) & mask;
            }
            if (slots[pos].field_index == kNoIndex) {
                slots[pos] = Slot{f.name, h, static_cast<std::uint16_t>(i)};
            }
        }
    }

    [[nodiscard]] std::uint16_t find(std::string_view key) const noexcept {
        if (slots.empty()) {
            return kNoIndex;
        }
        const std::uint64_t h   = hash_schema_key(key);
        std::size_t         pos = static_cast<std::size_t>(h) & mask;
        while (slots[pos].field_index != kNoIndex) {
            if (slots[pos].hash == h && slots[pos].name == key) {
                return slots[pos].field_index;
            }
            pos = (pos + 1) & mask;
        }
        return kNoIndex;
    }
};

struct SchemaFieldLookups {
    static constexpr std::uint32_t kNoEntry = std::numeric_limits<std::uint32_t>::max();

    struct FormatSlot {
        std::string_view name;
        std::uint64_t    hash  = 0;
        std::uint32_t    index = kNoEntry;
    };

    struct TableSlot {
        std::uint64_t key   = 0;
        std::size_t   hash  = 0;
        std::uint32_t index = kNoEntry;
    };

    const SchemaData*            data = nullptr;
    std::vector<FormatSlot>      format_slots;
    std::size_t                  format_mask = 0;
    std::vector<TableSlot>       table_slots;
    std::size_t                  table_mask = 0;
    std::vector<FieldListLookup> table_lookups;
    std::vector<FieldListLookup> struct_lookups;
    std::vector<bool>            type_has_embedded;
    std::vector<bool>            struct_has_embedded;
    std::vector<bool>            table_has_embedded;
    bool                         uniform_version_member = false;
    std::string_view             common_version_member;

    [[nodiscard]] bool type_embeds(std::uint16_t type_idx) const noexcept {
        return type_idx < type_has_embedded.size() && type_has_embedded[type_idx];
    }

    [[nodiscard]] bool struct_embeds(std::uint16_t struct_idx) const noexcept {
        return struct_idx < struct_has_embedded.size() && struct_has_embedded[struct_idx];
    }

    [[nodiscard]] bool table_embeds(std::uint32_t table_idx) const noexcept {
        return table_idx < table_has_embedded.size() && table_has_embedded[table_idx];
    }

    explicit SchemaFieldLookups(const SchemaData& schema) : data(&schema) {
        if (!schema.formats.empty()) {
            const std::size_t cap  = next_pow2_at_least(schema.formats.size() * 4);
            format_slots.resize(cap);
            format_mask            = cap - 1;
            uniform_version_member = true;
            common_version_member  = schema.formats[0].version_member;
        }
        for (std::size_t i = 0; i < schema.formats.size(); ++i) {
            const FormatEntry& fmt = schema.formats[i];
            if (fmt.version_member != common_version_member) {
                uniform_version_member = false;
            }
            const std::uint64_t h   = hash_schema_key(fmt.format);
            std::size_t         pos = static_cast<std::size_t>(h) & format_mask;
            while (format_slots[pos].index != kNoEntry) {
                if (format_slots[pos].hash == h && format_slots[pos].name == fmt.format) {
                    break;
                }
                pos = (pos + 1) & format_mask;
            }
            if (format_slots[pos].index == kNoEntry) {
                format_slots[pos] = FormatSlot{fmt.format, h, static_cast<std::uint32_t>(i)};
            }
        }

        if (!schema.tables.empty()) {
            const std::size_t cap = next_pow2_at_least(schema.tables.size() * 4);
            table_slots.resize(cap);
            table_mask = cap - 1;
        }
        table_lookups.reserve(schema.tables.size());
        for (std::size_t i = 0; i < schema.tables.size(); ++i) {
            const FieldTable& t = schema.tables[i];
            table_lookups.emplace_back(schema, fields_of(schema, t), true);
            const std::uint64_t k   = (static_cast<std::uint64_t>(t.format_code) << 32u) | t.storage_schema_version;
            const std::size_t   h   = hash_table_key(k);
            std::size_t         pos = h & table_mask;
            while (table_slots[pos].index != kNoEntry) {
                if (table_slots[pos].hash == h && table_slots[pos].key == k) {
                    break;
                }
                pos = (pos + 1) & table_mask;
            }
            if (table_slots[pos].index == kNoEntry) {
                table_slots[pos] = TableSlot{k, h, static_cast<std::uint32_t>(i)};
            }
        }

        struct_lookups.reserve(schema.structs.size());
        for (std::size_t i = 0; i < schema.structs.size(); ++i) {
            struct_lookups.emplace_back(schema, fields_of(schema, schema.structs[i]), false);
        }

        type_has_embedded.assign(schema.types.size(), false);
        struct_has_embedded.assign(schema.structs.size(), false);
        table_has_embedded.assign(schema.tables.size(), false);
        for (std::size_t i = 0; i < schema.types.size(); ++i) {
            const FieldKind k = schema.types[i].kind;
            if (k == FieldKind::Embedded || k == FieldKind::EmbeddedText) {
                type_has_embedded[i] = true;
            }
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (std::size_t i = 0; i < schema.structs.size(); ++i) {
                if (struct_has_embedded[i]) {
                    continue;
                }
                for (const FieldDecl& f : fields_of(schema, schema.structs[i])) {
                    if (type_embeds(f.type)) {
                        struct_has_embedded[i] = true;
                        changed                = true;
                        break;
                    }
                }
            }
            for (std::size_t i = 0; i < schema.types.size(); ++i) {
                if (type_has_embedded[i]) {
                    continue;
                }
                const TypeNode& t = schema.types[i];
                if (t.kind == FieldKind::Struct && struct_embeds(t.struct_index)) {
                    type_has_embedded[i] = true;
                    changed              = true;
                } else if (t.kind == FieldKind::List && type_embeds(t.element_type)) {
                    type_has_embedded[i] = true;
                    changed              = true;
                }
            }
        }
        for (std::size_t i = 0; i < schema.tables.size(); ++i) {
            for (const FieldDecl& f : fields_of(schema, schema.tables[i])) {
                if (type_embeds(f.type)) {
                    table_has_embedded[i] = true;
                    break;
                }
            }
        }
    }

    [[nodiscard]] const FormatEntry* find_format(std::string_view name) const noexcept {
        if (format_slots.empty()) {
            return nullptr;
        }
        const std::uint64_t h   = hash_schema_key(name);
        std::size_t         pos = static_cast<std::size_t>(h) & format_mask;
        while (format_slots[pos].index != kNoEntry) {
            if (format_slots[pos].hash == h && format_slots[pos].name == name) {
                return &data->formats[format_slots[pos].index];
            }
            pos = (pos + 1) & format_mask;
        }
        return nullptr;
    }

    [[nodiscard]] std::uint32_t find_table_index(std::uint32_t format_code,
                                                 std::uint32_t storage_schema_version) const noexcept {
        if (table_slots.empty()) {
            return kNoEntry;
        }
        const std::uint64_t k   = (static_cast<std::uint64_t>(format_code) << 32u) | storage_schema_version;
        const std::size_t   h   = hash_table_key(k);
        std::size_t         pos = h & table_mask;
        while (table_slots[pos].index != kNoEntry) {
            if (table_slots[pos].hash == h && table_slots[pos].key == k) {
                return table_slots[pos].index;
            }
            pos = (pos + 1) & table_mask;
        }
        return kNoEntry;
    }
};

struct ResolvedFields {
    class SmallNodeVec {
    public:
        void assign(std::size_t n, JsonNode fill) {
            size_ = n;
            if (n <= kInlineCap) {
                overflow_.clear();
                std::fill_n(inline_.data(), n, fill);
            } else {
                overflow_.assign(n, fill);
            }
        }
        JsonNode& operator[](std::size_t i) noexcept { return size_ <= kInlineCap ? inline_[i] : overflow_[i]; }
        const JsonNode& operator[](std::size_t i) const noexcept {
            return size_ <= kInlineCap ? inline_[i] : overflow_[i];
        }
        [[nodiscard]] std::size_t size() const noexcept { return size_; }
        [[nodiscard]] bool        empty() const noexcept { return size_ == 0; }

    private:
        static constexpr std::size_t    kInlineCap = 24;
        std::array<JsonNode, kInlineCap> inline_{};
        std::vector<JsonNode>            overflow_;
        std::size_t                      size_ = 0;
    };

    SmallNodeVec values;
    bool         has_undeclared = false;
};

struct ResolvedRecord {
    const FormatEntry*                    format      = nullptr;
    const FieldTable*                     table       = nullptr;
    std::uint32_t                         table_index = 0;
    std::uint32_t                         version     = 0;
    JsonNode                              format_self_val;
    std::string_view                      stored_text;
    ResolvedFields                        fields;
    JsonNode                              root;  // the record's object in its document
    mutable std::array<char, kOwnIdBytes> cached_own_id{};
    mutable bool                          has_cached_own_id = false;
};

template <typename V>
class StablePtrMap {
public:
    [[nodiscard]] V* find(const void* key) noexcept {
        if (table_.empty()) {
            for (std::size_t i = 0; i < small_size_; ++i) {
                if (small_[i].first == key) {
                    return &storage_[small_[i].second];
                }
            }
            return nullptr;
        }
        const std::size_t mask = table_.size() - 1u;
        std::size_t       pos  = hash_ptr(key) & mask;
        while (table_[pos].idx != kEmpty) {
            if (table_[pos].key == key) {
                return &storage_[table_[pos].idx];
            }
            pos = (pos + 1u) & mask;
        }
        return nullptr;
    }

    [[nodiscard]] const V* find(const void* key) const noexcept {
        return const_cast<StablePtrMap*>(this)->find(key);
    }

    template <typename... Args>
    std::pair<V*, bool> emplace(const void* key, Args&&... args) {
        if (V* existing = find(key)) {
            return {existing, false};
        }
        const std::size_t idx = storage_.size();
        storage_.emplace_back(std::forward<Args>(args)...);
        try {
            insert_index(key, idx);
        } catch (...) {
            storage_.pop_back();
            throw;
        }
        return {&storage_.back(), true};
    }

    void clear() noexcept {
        table_.clear();
        small_size_ = 0;
        storage_.clear();
    }

private:
    static constexpr std::size_t kSmallCap = 16;
    static constexpr std::size_t kEmpty    = ~std::size_t{0};

    struct Slot {
        const void* key = nullptr;
        std::size_t idx = kEmpty;
    };

    static std::size_t hash_ptr(const void* key) noexcept {
        auto x = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(key));
        x ^= x >> 33u;
        x *= 0xff51afd7ed558ccdULL;
        x ^= x >> 33u;
        return static_cast<std::size_t>(x);
    }

    void rehash(std::size_t new_cap) {
        std::vector<Slot> next(new_cap);
        const std::size_t mask = new_cap - 1u;
        const auto        put  = [&](const void* key, std::size_t idx) noexcept {
            std::size_t pos = hash_ptr(key) & mask;
            while (next[pos].idx != kEmpty) {
                pos = (pos + 1u) & mask;
            }
            next[pos] = Slot{key, idx};
        };
        if (table_.empty()) {
            for (std::size_t i = 0; i < small_size_; ++i) {
                put(small_[i].first, small_[i].second);
            }
        } else {
            for (const Slot& s : table_) {
                if (s.idx != kEmpty) {
                    put(s.key, s.idx);
                }
            }
        }
        table_.swap(next);
    }

    void insert_index(const void* key, std::size_t idx) {
        if (table_.empty()) {
            if (small_size_ < kSmallCap) {
                small_[small_size_++] = {key, idx};
                return;
            }
            rehash(64);
        } else if ((storage_.size() + 1u) * 2u > table_.size()) {
            rehash(table_.size() * 2u);
        }
        const std::size_t mask = table_.size() - 1u;
        std::size_t       pos  = hash_ptr(key) & mask;
        while (table_[pos].idx != kEmpty) {
            pos = (pos + 1u) & mask;
        }
        table_[pos] = Slot{key, idx};
    }

    std::deque<V>                                               storage_;
    std::array<std::pair<const void*, std::size_t>, kSmallCap>  small_{};
    std::size_t                                                 small_size_ = 0;
    std::vector<Slot>                                           table_;
};

struct TreeWalkState {
    std::deque<std::string>      canonical_texts;
    StablePtrMap<ResolvedRecord> records;
    StablePtrMap<ResolvedFields> structs;
    StablePtrMap<std::size_t>    container_depths;
};

namespace {

const SchemaFieldLookups& default_schema_lookups() {
    static const SchemaFieldLookups kDefault(schema_data());
    return kDefault;
}

ResolvedFields resolve_fields_by_lookup(JsonNode raw, std::size_t field_count, const FieldListLookup& fl) {
    ResolvedFields out;
    out.values.assign(field_count, JsonNode{});
    for (const auto m : raw.members()) {
        const std::uint16_t fidx = fl.find(m.name());
        if (fidx == kNoIndex) {
            out.has_undeclared = true;
        } else if (!out.values[fidx]) {
            out.values[fidx] = m.value();
        }
    }
    return out;
}

ResolvedRecord populate_resolved_record_fields(const SchemaData&          data,
                                             const SchemaFieldLookups&  lookups,
                                             std::span<const RawMember> members,
                                             const FormatEntry&         fmt,
                                             std::uint32_t              version,
                                             std::uint32_t              table_idx,
                                             std::string_view           stored_text,
                                             JsonNode                   root) {
    const FieldTable&      table = data.tables[table_idx];
    const FieldListLookup& fl    = lookups.table_lookups[table_idx];
    const auto             decls = fields_of(data, table);

    ResolvedRecord rec;
    rec.format      = &fmt;
    rec.table       = &table;
    rec.table_index = table_idx;
    rec.version     = version;
    rec.stored_text = stored_text;
    rec.root        = root;
    rec.fields.values.assign(decls.size(), JsonNode{});

    for (const RawMember& m : members) {
        if ((fmt.own_id || !fmt.self_member.empty()) && !rec.format_self_val &&
            m.key == fmt.self_member) {
            rec.format_self_val = m.val;
        }
        const std::uint16_t fidx = fl.find(m.key);
        if (fidx == kNoIndex) {
            rec.fields.has_undeclared = true;
        } else if (!rec.fields.values[fidx]) {
            rec.fields.values[fidx] = m.val;
        }
    }
    return rec;
}

std::string_view resolve_cached_own_id_bytes(const ResolvedRecord& rec, const char* missing_msg,
                                             const char* type_msg) {
    if (!rec.has_cached_own_id) {
        const JsonNode v = rec.format_self_val;
        if (!v || v.is_null()) {
            fail(RecordV3ErrorCode::PresenceMismatch, missing_msg);
        }
        if (!v.is_string()) {
            fail(RecordV3ErrorCode::TypeMismatch, type_msg);
        }
        if (!decode_own_id_bytes(raw_str_view(v), rec.cached_own_id.data())) {
            fail(RecordV3ErrorCode::BadDigest, "value is not a sha256 identity");
        }
        rec.has_cached_own_id = true;
    }
    return std::string_view(rec.cached_own_id.data(), kOwnIdBytes);
}

std::optional<ResolvedRecord> try_resolve_record_for_spans(const SchemaData&         data,
                                                           const SchemaFieldLookups& lookups,
                                                           JsonNode                  raw) noexcept {
    if (!raw.is_object()) {
        return std::nullopt;
    }
    ScannedRecordMembers scanned;
    for (const auto m : raw.members()) {
        const std::string_view key = m.name();
        const JsonNode         val = m.value();
        if (!scanned.format_val && key == data.format_member) {
            scanned.format_val = val;
        } else if (lookups.uniform_version_member && !scanned.common_version_val &&
                   key == lookups.common_version_member) {
            scanned.common_version_val = val;
        }
        scanned.members.push(key, val);
    }
    if (!scanned.format_val.is_string()) {
        return std::nullopt;
    }
    const FormatEntry* const fmt = lookups.find_format(raw_str_view(scanned.format_val));
    if (fmt == nullptr) {
        return std::nullopt;
    }
    JsonNode version_val = scanned.common_version_val;
    if (!lookups.uniform_version_member) {
        for (const RawMember& m : scanned.members.span()) {
            if (m.key == fmt->version_member) {
                version_val = m.val;
                break;
            }
        }
    }
    if (!version_val.is_unsigned()) {
        return std::nullopt;
    }
    const std::uint64_t version_u64 = version_val.as_unsigned();
    if (version_u64 > std::numeric_limits<std::uint32_t>::max()) {
        return std::nullopt;
    }
    const auto          version   = static_cast<std::uint32_t>(version_u64);
    const std::uint32_t table_idx = lookups.find_table_index(fmt->code, version);
    if (table_idx == SchemaFieldLookups::kNoEntry) {
        return std::nullopt;
    }
    return populate_resolved_record_fields(
        data, lookups, scanned.members.span(), *fmt, version, table_idx, {}, raw);
}

bool extract_embedded_spans_in_value(const SchemaData& data, const SchemaFieldLookups& lookups,
                                     TreeWalkState& state, std::size_t max_depth,
                                     std::string_view text, std::size_t& pos, JsonNode value,
                                     const TypeNode& type, std::size_t depth);

bool extract_embedded_spans_in_object(const SchemaData& data, const SchemaFieldLookups& lookups,
                                      TreeWalkState& state, std::size_t max_depth,
                                      std::string_view text, std::size_t& pos,
                                      const ResolvedFields& resolved, std::span<const FieldDecl> fields,
                                      const FieldListLookup& field_lookup, std::size_t depth) {
    if (depth > max_depth || pos >= text.size() || text[pos] != '{') {
        return false;
    }
    ++pos;
    if (pos < text.size() && text[pos] == '}') {
        ++pos;
        return true;
    }
    std::string_view prev_key;
    bool             have_prev = false;
    while (pos < text.size()) {
        std::string_view key;
        if (!parse_plain_json_key(text, pos, key)) {
            return false;
        }
        if (have_prev && key <= prev_key) {
            return false;
        }
        prev_key  = key;
        have_prev = true;
        if (pos >= text.size() || text[pos] != ':') {
            return false;
        }
        ++pos;

        const std::uint16_t fidx    = field_lookup.find(key);
        bool                handled = false;
        if (fidx != kNoIndex && lookups.type_embeds(fields[fidx].type)) {
            const FieldDecl& f   = fields[fidx];
            const TypeNode&  t   = type_of(data, f);
            const JsonNode   val = resolved.values[fidx];
            if (!is_envelope_kind(t.kind) && val && !val.is_null() &&
                !(f.presence == Presence::EmptyMeansNone && val.is_string() && val.size() == 0)) {
                if (!extract_embedded_spans_in_value(
                        data, lookups, state, max_depth, text, pos, val, t, depth + 1)) {
                    return false;
                }
                handled = true;
            }
        }
        if (!handled && !skip_canonical_json_value(text, pos)) {
            return false;
        }

        if (pos >= text.size()) {
            return false;
        }
        if (text[pos] == ',') {
            ++pos;
            continue;
        }
        if (text[pos] == '}') {
            ++pos;
            return true;
        }
        return false;
    }
    return false;
}

bool extract_embedded_spans_in_value(const SchemaData& data, const SchemaFieldLookups& lookups,
                                     TreeWalkState& state, std::size_t max_depth,
                                     std::string_view text, std::size_t& pos, JsonNode value,
                                     const TypeNode& type, std::size_t depth) {
    if (depth > max_depth) {
        return false;
    }
    switch (type.kind) {
        case FieldKind::Struct: {
            if (!value.is_object() || !lookups.struct_embeds(type.struct_index)) {
                return skip_canonical_json_value(text, pos);
            }
            const StructDecl& st   = struct_of(data, type);
            const auto        flds = fields_of(data, st);
            auto [ptr, inserted]   = state.structs.emplace(value.identity());
            if (inserted) {
                *ptr = resolve_fields_by_lookup(value, flds.size(), lookups.struct_lookups[type.struct_index]);
            }
            return extract_embedded_spans_in_object(
                data, lookups, state, max_depth, text, pos, *ptr, flds,
                lookups.struct_lookups[type.struct_index], depth);
        }
        case FieldKind::List: {
            if (!value.is_array() || !lookups.type_embeds(type.element_type)) {
                return skip_canonical_json_value(text, pos);
            }
            if (pos >= text.size() || text[pos] != '[') {
                return false;
            }
            ++pos;
            const std::size_t expected_count = value.size();
            if (expected_count == 0) {
                if (pos >= text.size() || text[pos] != ']') {
                    return false;
                }
                ++pos;
                return true;
            }
            const TypeNode& elem_type = element_of(data, type);
            std::size_t     idx       = 0;
            for (const JsonNode item : value.elements()) {
                if (idx > 0) {
                    if (pos >= text.size() || text[pos] != ',') {
                        return false;
                    }
                    ++pos;
                }
                const bool ok =
                    item.is_null()
                        ? skip_canonical_json_value(text, pos)
                        : extract_embedded_spans_in_value(
                              data, lookups, state, max_depth, text, pos, item, elem_type, depth + 1);
                if (!ok) {
                    return false;
                }
                ++idx;
            }
            if (idx != expected_count || pos >= text.size() || text[pos] != ']') {
                return false;
            }
            ++pos;
            return true;
        }
        case FieldKind::Embedded: {
            if (!value.is_object()) {
                return skip_canonical_json_value(text, pos);
            }
            const std::size_t             start = pos;
            std::optional<ResolvedRecord> rec   = try_resolve_record_for_spans(data, lookups, value);
            if (!rec.has_value()) {
                return skip_canonical_json_value(text, pos);
            }
            if (!lookups.table_embeds(rec->table_index)) {
                if (!skip_canonical_json_value(text, pos)) {
                    return false;
                }
                rec->stored_text = text.substr(start, pos - start);
                state.records.emplace(value.identity(), std::move(*rec));
                return true;
            }
            if (!extract_embedded_spans_in_object(
                    data, lookups, state, max_depth, text, pos, rec->fields, fields_of(data, *rec->table),
                    lookups.table_lookups[rec->table_index], depth)) {
                return false;
            }
            rec->stored_text = text.substr(start, pos - start);
            state.records.emplace(value.identity(), std::move(*rec));
            return true;
        }
        default:
            return skip_canonical_json_value(text, pos);
    }
}

ResolvedRecord build_resolved_record_from_members(const SchemaData&          data,
                                                  const SchemaFieldLookups&  lookups,
                                                  std::span<const RawMember> members,
                                                  const FormatEntry&         fmt,
                                                  JsonNode                   known_version_val,
                                                  bool                       have_known_version,
                                                  std::string_view           stored_text,
                                                  JsonNode                   root) {
    JsonNode version_val = known_version_val;
    if (!have_known_version) {
        for (const RawMember& m : members) {
            if (m.key == fmt.version_member) {
                version_val = m.val;
                break;
            }
        }
    }
    if (!version_val.is_unsigned()) {
        fail(RecordV3ErrorCode::BadRecordText, "record must have an unsigned version member");
    }
    const std::uint64_t version_u64 = version_val.as_unsigned();
    if (version_u64 > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownTable, "record version exceeds uint32");
    }
    const auto          version   = static_cast<std::uint32_t>(version_u64);
    const std::uint32_t table_idx = lookups.find_table_index(fmt.code, version);
    if (table_idx == SchemaFieldLookups::kNoEntry) {
        fail(RecordV3ErrorCode::UnknownTable, "no field table for the record's format and version");
    }
    return populate_resolved_record_fields(
        data, lookups, members, fmt, version, table_idx, stored_text, root);
}

}  // namespace

struct SharedBlobWriteMemo::Impl {
    struct Key {
        std::uint64_t imm_id          = 0;
        const void*   node_ptr        = nullptr;
        std::size_t   threshold_bytes = 0;
        auto operator<=>(const Key&) const = default;
    };
    struct Node {
        Key         key;
        Hit         hit;
        std::size_t bytes = 0;
    };
    using Order = std::list<Node>;

    explicit Impl(std::size_t b) : budget(b) {}

    const std::size_t               budget;
    mutable std::mutex              mutex;
    Order                           order;
    std::map<Key, Order::iterator>  by_key;
    std::size_t                     bytes = 0;
};

SharedBlobWriteMemo::SharedBlobWriteMemo(std::size_t budget_bytes) : impl_(std::make_unique<Impl>(budget_bytes)) {}
SharedBlobWriteMemo::~SharedBlobWriteMemo() = default;

std::size_t SharedBlobWriteMemo::budget_bytes() const noexcept { return impl_->budget; }

std::optional<SharedBlobWriteMemo::Hit> SharedBlobWriteMemo::find(const neograph::detail::ImmutableNodeIdentity& id,
                                                                   std::size_t threshold_bytes) const {
    if (!id || impl_->budget == 0) {
        return std::nullopt;
    }
    const Impl::Key key{id.imm_id, id.node_ptr, threshold_bytes};
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->by_key.find(key);
    if (it == impl_->by_key.end()) {
        return std::nullopt;
    }
    impl_->order.splice(impl_->order.begin(), impl_->order, it->second);
    return it->second->hit;
}

void SharedBlobWriteMemo::keep(const neograph::detail::ImmutableNodeIdentity& id, std::size_t threshold_bytes,
                               Hit hit) {
    if (!id || impl_->budget == 0) {
        return;
    }
    const std::size_t charge = (hit.body ? hit.body->size() : 0u) + 128u;
    if (charge > impl_->budget) {
        return;
    }
    const Impl::Key  key{id.imm_id, id.node_ptr, threshold_bytes};
    Impl::Order      evicted;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto existing = impl_->by_key.find(key);
        if (existing != impl_->by_key.end()) {
            impl_->order.splice(impl_->order.begin(), impl_->order, existing->second);
            return;
        }
        while (impl_->bytes + charge > impl_->budget && !impl_->order.empty()) {
            auto last = std::prev(impl_->order.end());
            impl_->bytes -= last->bytes;
            impl_->by_key.erase(last->key);
            evicted.splice(evicted.end(), impl_->order, last);
        }
        impl_->order.push_front(Impl::Node{key, std::move(hit), charge});
        impl_->by_key.emplace(key, impl_->order.begin());
        impl_->bytes += charge;
    }
}

void SharedBlobWriteMemo::clear() {
    Impl::Order evicted;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        evicted.swap(impl_->order);
        impl_->by_key.clear();
        impl_->bytes = 0;
    }
}

void SharedBlobStager::stage(std::string digest, std::uint64_t raw_bytes_len, std::uint64_t max_rel_depth,
                             std::shared_ptr<const std::string> body) {
    if (digest.size() != kOwnIdBytes) {
        fail(RecordV3ErrorCode::BadDigest, "staged shared blob digest must be 32 bytes");
    }
    auto it = by_digest_.find(digest);
    if (it != by_digest_.end()) {
        return;
    }
    StagedSharedBlob row;
    row.digest        = digest;
    row.codec         = 0;
    row.raw_bytes_len = raw_bytes_len;
    row.max_rel_depth = max_rel_depth;
    row.body          = std::move(body);
    by_digest_.emplace(std::move(digest), std::move(row));
}

std::vector<StagedSharedBlob> SharedBlobStager::take_staged_blobs(
    const std::vector<std::vector<std::string>>& surviving_segment_digests) {
    std::unordered_set<std::string> surviving;
    for (const auto& seg_digests : surviving_segment_digests) {
        for (const auto& d : seg_digests) {
            surviving.insert(d);
        }
    }
    std::vector<StagedSharedBlob> out;
    out.reserve(std::min(surviving.size(), by_digest_.size()));
    for (const auto& d : surviving) {
        const auto it = by_digest_.find(d);
        if (it != by_digest_.end()) {
            out.push_back(std::move(it->second));
        }
    }
    by_digest_.clear();
    std::sort(out.begin(), out.end(),
              [](const StagedSharedBlob& a, const StagedSharedBlob& b) { return a.digest < b.digest; });
    return out;
}

std::vector<StagedSharedBlob> SharedBlobStager::take_all_staged_blobs() {
    std::vector<StagedSharedBlob> out;
    out.reserve(by_digest_.size());
    for (auto& [digest, row] : by_digest_) {
        out.push_back(std::move(row));
    }
    by_digest_.clear();
    std::sort(out.begin(), out.end(),
              [](const StagedSharedBlob& a, const StagedSharedBlob& b) { return a.digest < b.digest; });
    return out;
}

std::string compute_shared_blob_digest(std::string_view raw_cbor) {
    neograph::detail::Sha256Stream hasher;
    hasher.update(kSharedBlobDigestDomain);
    hasher.update(raw_cbor);
    const auto digest = hasher.finish();
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

void verify_frozen_json_slot_reals(const neograph::json& value) {
    std::vector<JsonNode> stack;
    stack.push_back(JsonTree::root(value));
    while (!stack.empty()) {
        const JsonNode cur = stack.back();
        stack.pop_back();
        switch (cur.kind()) {
            case JsonNode::Kind::Real:
                require_real_survives_canonical_text(cur.as_real());
                break;
            case JsonNode::Kind::Array:
                for (const JsonNode elem : cur.elements()) {
                    stack.push_back(elem);
                }
                break;
            case JsonNode::Kind::Object:
                for (const auto m : cur.members()) {
                    stack.push_back(m.value());
                }
                break;
            default:
                break;
        }
    }
}

ResolvedSharedBlob verify_and_decode_shared_blob(std::string_view digest_32,
                                                 std::uint64_t    codec,
                                                 std::uint64_t    raw_bytes_len,
                                                 std::uint64_t    max_rel_depth,
                                                 std::string_view body,
                                                 std::size_t      max_depth,
                                                 bool             record_slot) {
    if (digest_32.size() != kOwnIdBytes) {
        fail(RecordV3ErrorCode::BadDigest, "shared blob digest length must be 32 bytes");
    }
    if (codec != 0) {
        fail(RecordV3ErrorCode::UnknownCodec, "shared blob codec must be 0");
    }
    if (raw_bytes_len == 0 || body.size() != raw_bytes_len) {
        fail(RecordV3ErrorCode::BodyLengthMismatch, "shared blob body length disagrees with raw_bytes_len");
    }
    if (compute_shared_blob_digest(body) != digest_32) {
        fail(RecordV3ErrorCode::CorruptBody, "shared blob digest mismatch");
    }
    CborReader     reader(body);
    const CborHead root_head = reader.peek_head();
    if (root_head.major != 3 && root_head.major != 4 && root_head.major != 5) {
        fail(RecordV3ErrorCode::TypeMismatch, "shared blob root item must be CBOR text, array, or map");
    }
    const std::size_t decode_limit = std::min<std::size_t>(
        neograph::detail::MAX_JSON_DEPTH, max_depth > 0 ? max_depth : neograph::detail::MAX_JSON_DEPTH);
    const JsonBlobDecodeContext inner_ctx{1, nullptr, true, nullptr};
    std::size_t                 measured_rel_depth = 0;
    neograph::json decoded = decode_json_at(reader, 0, decode_limit, record_slot, inner_ctx, &measured_rel_depth);
    if (!reader.at_end()) {
        fail(RecordV3ErrorCode::TrailingBytes, "trailing bytes after shared blob body");
    }
    if (measured_rel_depth != max_rel_depth) {
        fail(RecordV3ErrorCode::CorruptBody, "shared blob max_rel_depth disagrees with body depth");
    }
    JsonTree::freeze_immutable(decoded);
    ResolvedSharedBlob out;
    out.raw_cbor      = std::make_shared<const std::string>(body);
    out.codec         = codec;
    out.raw_bytes_len = raw_bytes_len;
    out.max_rel_depth = max_rel_depth;
    out.frozen_json   = std::move(decoded);
    out.verified_slot = record_slot;
    return out;
}

void encode_json_value(std::string& out, const neograph::json& value, std::size_t max_depth) {
    encode_json_value(out, value, max_depth, 1, nullptr, nullptr);
}

void encode_json_value(std::string& out, const neograph::json& value, std::size_t max_depth,
                       std::uint64_t container_version, SharedBlobStager* stager,
                       std::vector<std::string>* segment_digests) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)encode_raw_json_at(out, JsonTree::root(value), 0, max_depth, container_version, stager, segment_digests);
}

neograph::json decode_json_value(CborReader& reader, std::size_t max_depth) {
    return decode_json_value(reader, max_depth, JsonBlobDecodeContext{1, nullptr, false, nullptr});
}

neograph::json decode_json_value(CborReader& reader, std::size_t max_depth, const JsonBlobDecodeContext& ctx) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    return decode_json_at(reader, 0, max_depth, false, ctx, nullptr);
}

neograph::json decode_json_slot_value(CborReader& reader, std::size_t max_depth) {
    return decode_json_slot_value(reader, max_depth, JsonBlobDecodeContext{1, nullptr, false, nullptr});
}

neograph::json decode_json_slot_value(CborReader& reader, std::size_t max_depth, const JsonBlobDecodeContext& ctx) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    return decode_json_at(reader, 0, max_depth, true, ctx, nullptr);
}

#if defined(NEOGRAPH_PROGRAM_TESTING)
JsonObjectDecodeWork json_object_decode_work() noexcept {
    return g_json_object_decode_work;
}

void reset_json_object_decode_work() noexcept {
    g_json_object_decode_work = {};
}
#endif

std::string own_id_bytes(std::string_view sha256_identity) {
    std::string out(kOwnIdBytes, '\0');
    if (!decode_own_id_bytes(sha256_identity, out.data())) {
        fail(RecordV3ErrorCode::BadDigest, "value is not a sha256 identity");
    }
    return out;
}

std::string own_id_text(std::string_view own_id) {
    if (own_id.size() != kOwnIdBytes) {
        fail(RecordV3ErrorCode::BadOwnId, "own_id must be exactly kOwnIdBytes bytes");
    }
    static constexpr char kHex[] = "0123456789abcdef";
    std::string           out(kSha256Prefix.size() + kOwnIdBytes * 2u, '\0');
    std::memcpy(out.data(), kSha256Prefix.data(), kSha256Prefix.size());
    char* const dst = out.data() + kSha256Prefix.size();
    for (std::size_t i = 0; i < kOwnIdBytes; ++i) {
        const auto b   = static_cast<std::uint8_t>(own_id[i]);
        dst[i * 2u]    = kHex[(b >> 4u) & 0x0fu];
        dst[i * 2u + 1u] = kHex[b & 0x0fu];
    }
    return out;
}

ContainerRules container_rules(std::uint64_t max_body_bytes, std::size_t max_depth) {
    return container_rules(max_body_bytes, max_depth,
                           static_cast<std::uint64_t>(schema_data().configuration.decoder_max_restart_frame_k));
}

ContainerRules container_rules(std::uint64_t max_body_bytes, std::size_t max_depth, std::uint64_t max_restart_frame_k) {
    const SchemaData& data = schema_data();
    ContainerRules rules;
    rules.container_versions.reserve(data.container_versions.size());
    for (const std::uint32_t v : data.container_versions) {
        rules.container_versions.push_back(v);
    }
    rules.codecs.reserve(data.codecs.size());
    for (const CodecEntry& c : data.codecs) {
        const CodecConstruction construction =
            (c.construction == DeclaredCodec::StreamedZstd) ? CodecConstruction::StreamedZstd : CodecConstruction::None;
        const BuildCapability capability = build_capability(construction);
        rules.codecs.push_back(CodecDeclaration{c.id, construction, capability.encodes, capability.decodes});
    }
    rules.field_table_versions.push_back(data.field_table_version);
    rules.write_field_table_version = data.field_table_version;
    rules.write_container_version = data.write_container_version;
    rules.max_body_bytes = max_body_bytes;
    rules.max_depth = max_depth;
    rules.max_restart_frame_k = max_restart_frame_k;
    return rules;
}

std::string compute_own_id(std::string_view stored_text) {
    return compute_own_id(schema_data(), stored_text);
}

std::string compute_own_id(const SchemaData& data, std::string_view stored_text) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    ParsedEnvelope env = parse_and_check_envelope(data, stored_text, false);
    return own_id_of(data, *env.format, *env.table, std::move(env.object));
}

void verify_own_id(std::string_view stored_text, const SegmentEntry& entry) {
    verify_own_id(schema_data(), stored_text, entry);
}

void verify_own_id(const SchemaData& data, std::string_view stored_text, const SegmentEntry& entry) {
    require_entry_own_id(compute_own_id(data, stored_text), entry);
}

CheckedRunPtr CheckedRun::check(const SchemaData& data, std::vector<VisibleEntry> entries, CheckCounter* counter) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    const bool populate_content_digest = scope_or_entries_have_shallow(data, entries);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        check_visible_entry(data, entries[i], populate_content_digest, counter);
        if (!entries[i].own_id.empty()) {
            for (std::size_t k = 0; k < i; ++k) {
                if (entries[k].format_code == entries[i].format_code && entries[k].own_id == entries[i].own_id) {
                    fail(RecordV3ErrorCode::DuplicateEntry, "duplicate own_id in checked run");
                }
            }
        }
    }
    const std::uint64_t max_sequence = max_sequence_of(entries);
    const std::size_t   byte_size = checked_run_bytes(entries);
    return CheckedRunPtr(new CheckedRun(std::move(entries), max_sequence, byte_size));
}

namespace {

// The content digest an entry gives: the one it carries, else the one its text gives; empty when it carries neither or
// its format has no content digest (members left out of the id and no content domain declared).
std::string comparable_content_digest(const SchemaData& data, const VisibleEntry& entry) {
    if (!entry.content_digest.empty() || entry.text.empty()) {
        return entry.content_digest;
    }
    const FormatEntry* const fmt   = find_format_code(data, entry.format_code);
    const FieldTable* const  table = find_table(data, entry.format_code, entry.storage_schema_version);
    if (fmt == nullptr || table == nullptr || !fmt->own_id || table->self_id == SelfIdInHash::NoOwnId ||
        (fmt->content_domain.empty() && table->omitted_count > 0)) {
        return {};
    }
    return compute_content_digest_from_text(data, entry.text);
}

}  // namespace

bool visible_entries_conflict(const SchemaData& data, const VisibleEntry& lhs, const VisibleEntry& rhs) {
    if (lhs.own_id.empty() || lhs.format_code != rhs.format_code || lhs.own_id != rhs.own_id) {
        return false;
    }
    if (lhs.sequence != rhs.sequence) {
        return true;
    }
    if (!lhs.content_digest.empty() && !rhs.content_digest.empty() && lhs.content_digest != rhs.content_digest) {
        return true;
    }
    if (!lhs.text.empty() && !rhs.text.empty()) {
        return lhs.text != rhs.text;
    }
    // One of them has no text: compare on the digests both can give, the missing one computed from the text.
    const std::string lhs_digest = comparable_content_digest(data, lhs);
    const std::string rhs_digest = comparable_content_digest(data, rhs);
    return !lhs_digest.empty() && !rhs_digest.empty() && lhs_digest != rhs_digest;
}

void check_segment_scope_uniqueness(const SchemaData& data, const CheckedScope& scope,
                                    const std::vector<SegmentEntry>& entries) {
    for (std::size_t i = 0; i < entries.size(); ++i) {
        // An entry without an own id cannot be named by a reference and is not looked at, whatever its format says.
        if (!entries[i].own_id.has_value()) {
            continue;
        }
        const std::uint32_t entry_fmt = narrow_format_code(entries[i].format_code);
        if (find_format_code(data, entry_fmt) == nullptr) {
            fail(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
        }
        for (std::size_t k = 0; k < i; ++k) {
            if (entries[k].own_id.has_value() && entries[k].format_code == entries[i].format_code &&
                *entries[k].own_id == *entries[i].own_id) {
                fail(RecordV3ErrorCode::DuplicateEntry, "segment holds duplicate own_id entries");
            }
        }
        const auto in_scope = [&](const VisibleEntry& ve) {
            return ve.format_code == entry_fmt && ve.own_id == *entries[i].own_id;
        };
        if (any_visible(scope.frame_prefix, in_scope) || any_visible(scope.first_segment, in_scope)) {
            fail(RecordV3ErrorCode::DuplicateEntry, "segment repeats an own_id already visible in stream scope");
        }
    }
}

StreamScope flatten(const CheckedScope& scope) {
    StreamScope out;
    out.kind = scope.kind;
    out.sequence = scope.sequence;
    for (const CheckedRunPtr& run : scope.first_segment) {
        out.first_segment.insert(out.first_segment.end(), run->entries().begin(), run->entries().end());
    }
    for (const CheckedRunPtr& run : scope.frame_prefix) {
        out.frame_prefix.insert(out.frame_prefix.end(), run->entries().begin(), run->entries().end());
    }
    return out;
}

CheckedScope check_scope_entries(const SchemaData& data, StreamScope scope, CheckCounter* counter) {
    if (scope.sequence == 0) {
        fail(RecordV3ErrorCode::BadScope, "segment sequence must be at least 1");
    }
    for (const auto& entry : scope.first_segment) {
        if (entry.sequence >= scope.sequence) {
            fail(RecordV3ErrorCode::BadScope, "first_segment entry sequence out of range");
        }
    }
    for (const auto& entry : scope.frame_prefix) {
        if (entry.sequence >= scope.sequence) {
            fail(RecordV3ErrorCode::BadScope, "frame_prefix entry sequence out of range");
        }
    }
    CheckedScope out;
    out.kind = scope.kind;
    out.sequence = scope.sequence;
    if (!scope.first_segment.empty()) {
        out.first_segment.push_back(CheckedRun::check(data, std::move(scope.first_segment), counter));
    }
    if (!scope.frame_prefix.empty()) {
        out.frame_prefix.push_back(CheckedRun::check(data, std::move(scope.frame_prefix), counter));
    }
    return out;
}

std::optional<VisibleEntry> make_visible_entry(std::uint64_t sequence, const SegmentEntry& entry,
                                               std::optional<std::string> text_without_peer) {
    if (!entry.own_id.has_value() || !text_without_peer.has_value()) {
        return std::nullopt;
    }
    if (entry.format_code > std::numeric_limits<std::uint32_t>::max() ||
        entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownFormat, "format code or version exceeds uint32");
    }
    return VisibleEntry{sequence, static_cast<std::uint32_t>(entry.format_code),
                        static_cast<std::uint32_t>(entry.storage_schema_version), *entry.own_id,
                        std::move(*text_without_peer)};
}

TransactionEncoder::TransactionEncoder(RecordLimits limits) : TransactionEncoder(limits, schema_data()) {}

TransactionEncoder::TransactionEncoder(RecordLimits limits, const SchemaData& data) : limits_(limits), data_(&data) {
    if (&data == &schema_data()) {
        lookups_ = &default_schema_lookups();
    } else {
        custom_lookups_ = std::make_shared<SchemaFieldLookups>(data);
        lookups_        = custom_lookups_.get();
    }
}

std::size_t TransactionEncoder::add_segment(StreamScope scope) {
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "encoder entries have already been taken");
    }
    return add_segment(check_scope_entries(*data_, std::move(scope), counter_));
}

std::size_t TransactionEncoder::add_segment(CheckedScope scope) {
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "encoder entries have already been taken");
    }
    check_checked_scope(*data_, scope);
    const std::size_t idx = segments_.size();
    segments_.push_back(SegmentState{std::move(scope), std::nullopt, {}, {}, {}});
    return idx;
}

std::size_t TransactionEncoder::segment_count() const noexcept {
    return segments_.size();
}

const StreamScope& TransactionEncoder::scope(std::size_t segment) const {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    const SegmentState& seg = segments_[segment];
    if (!seg.flat.has_value()) {
        seg.flat = flatten(seg.scope);
    }
    return *seg.flat;
}

const CheckedScope& TransactionEncoder::checked_scope(std::size_t segment) const {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    return segments_[segment].scope;
}

CheckedRunPtr TransactionEncoder::visible_run(std::size_t segment) const {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    const SegmentState&       seg = segments_[segment];
    bool                      has_shallow = false;
    for (const EncodedEntry& held : seg.entries) {
        if (held.entry.format_code > std::numeric_limits<std::uint32_t>::max() ||
            held.entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
            continue;
        }
        const FieldTable* const table = find_table(*data_, static_cast<std::uint32_t>(held.entry.format_code),
                                                   static_cast<std::uint32_t>(held.entry.storage_schema_version));
        if (table != nullptr && table->rule == HashRule::Shallow) {
            has_shallow = true;
            break;
        }
    }
    std::vector<VisibleEntry> visible;
    for (const EncodedEntry& held : seg.entries) {
        auto entry = visible_entry_of(seg.scope.sequence, held.entry, [&]() -> std::optional<std::string> {
            if (held.reaches_tag) {
                return std::nullopt;
            }
            return held.text;
        });
        if (entry.has_value()) {
            if (has_shallow) {
                entry->content_digest = ensure_encoded_content_digest(held);
            } else {
                const FormatEntry* const fmt = find_format_code(*data_, entry->format_code);
                const FieldTable* const  table =
                    find_table(*data_, entry->format_code, entry->storage_schema_version);
                if (fmt != nullptr && table != nullptr && fmt->own_id && fmt->content_domain.empty() &&
                    table->omitted_count == 0) {
                    entry->content_digest = own_id_text(entry->own_id);
                }
            }
            entry->json_depth = held.json_depth;
            visible.push_back(std::move(*entry));
        }
    }
    const std::uint64_t max_sequence = max_sequence_of(visible);
    const std::size_t   byte_size = checked_run_bytes(visible);
    return CheckedRunPtr(new CheckedRun(std::move(visible), max_sequence, byte_size));
}

const std::vector<std::size_t>& TransactionEncoder::peers(std::size_t segment) const {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    return segments_[segment].peers;
}

TransactionEncoder::Mark TransactionEncoder::mark() const {
    Mark m;
    m.entries.reserve(segments_.size());
    m.peers.reserve(segments_.size());
    m.blob_digests.reserve(segments_.size());
    for (const auto& seg : segments_) {
        m.entries.push_back(seg.entries.size());
        m.peers.push_back(seg.peers.size());
        m.blob_digests.push_back(seg.blob_digests.size());
    }
    m.vouched_calls = vouched_calls_;
    m.text_calls    = text_calls_;
    return m;
}

void TransactionEncoder::rollback(const Mark& m) noexcept {
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        // A segment the call itself added (a router may) is kept, empty.
        truncate(segments_[s], s < m.entries.size() ? m.entries[s] : 0, s < m.peers.size() ? m.peers[s] : 0,
                 s < m.blob_digests.size() ? m.blob_digests[s] : 0);
    }
    vouched_calls_ = m.vouched_calls;
    text_calls_    = m.text_calls;
}

void TransactionEncoder::truncate(SegmentState& seg, std::size_t entries, std::size_t peers,
                                  std::size_t blob_digests) noexcept {
    seg.entries.erase(seg.entries.begin() + static_cast<std::ptrdiff_t>(entries), seg.entries.end());
    seg.peers.erase(seg.peers.begin() + static_cast<std::ptrdiff_t>(peers), seg.peers.end());
    seg.blob_digests.erase(seg.blob_digests.begin() + static_cast<std::ptrdiff_t>(blob_digests),
                           seg.blob_digests.end());
    seg.entries_index.clear();
    seg.entries_indexed_count = 0;
}

namespace {

std::uint64_t hash_own_id(std::string_view id) noexcept {
    if (id.size() >= 16) {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        std::memcpy(&a, id.data(), sizeof(a));
        std::memcpy(&b, id.data() + id.size() - sizeof(b), sizeof(b));
        std::uint64_t h = a ^ (b * 0x9e3779b97f4a7c15ULL);
        h ^= h >> 30u;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27u;
        return h;
    }
    std::uint64_t h = 14695981039346656037ULL;
    for (const unsigned char c : id) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

}  // namespace

void TransactionEncoder::rebuild_entries_index(const SegmentState& seg) const {
    if (seg.entries.size() < kHashIndexThreshold) {
        seg.entries_index.clear();
        seg.entries_indexed_count = 0;
        return;
    }
    const std::size_t cap  = next_pow2_at_least(std::max<std::size_t>(32, seg.entries.size() * 2));
    const std::size_t mask = cap - 1;
    seg.entries_index.assign(cap, EntryIdSlot{});
    seg.entries_indexed_count = 0;
    for (std::size_t i = 0; i < seg.entries.size(); ++i) {
        if (!seg.entries[i].entry.own_id.has_value()) continue;
        const std::uint64_t h   = hash_own_id(*seg.entries[i].entry.own_id);
        std::size_t         pos = static_cast<std::size_t>(h) & mask;
        while (seg.entries_index[pos].idx != kEmptyEntryIdx) {
            pos = (pos + 1) & mask;
        }
        seg.entries_index[pos] = EntryIdSlot{h, i};
        ++seg.entries_indexed_count;
    }
}

bool TransactionEncoder::ensure_entries_index(const SegmentState& seg) const {
    if (seg.entries.size() < kHashIndexThreshold) {
        return false;
    }
    if (seg.entries_index.empty()) {
        rebuild_entries_index(seg);
    }
    return !seg.entries_index.empty();
}

void TransactionEncoder::index_new_entry(SegmentState& seg, std::size_t idx) const {
    if (seg.entries.size() < kHashIndexThreshold) {
        return;
    }
    if (seg.entries_index.empty()) {
        rebuild_entries_index(seg);
        return;
    }
    if (!seg.entries[idx].entry.own_id.has_value()) {
        return;
    }
    if ((seg.entries_indexed_count + 1) * 2 > seg.entries_index.size()) {
        rebuild_entries_index(seg);
        return;
    }
    const std::size_t   mask = seg.entries_index.size() - 1;
    const std::uint64_t h    = hash_own_id(*seg.entries[idx].entry.own_id);
    std::size_t         pos  = static_cast<std::size_t>(h) & mask;
    while (seg.entries_index[pos].idx != kEmptyEntryIdx) {
        pos = (pos + 1) & mask;
    }
    seg.entries_index[pos] = EntryIdSlot{h, idx};
    ++seg.entries_indexed_count;
}

bool TransactionEncoder::ensure_scope_index(const SegmentState& seg) const {
    if (seg.scope_indexed) {
        return !seg.scope_index.empty();
    }
    std::size_t total = 0;
    for (const CheckedRunPtr& run : seg.scope.frame_prefix) {
        total += run->entries().size();
    }
    for (const CheckedRunPtr& run : seg.scope.first_segment) {
        total += run->entries().size();
    }
    seg.scope_indexed = true;
    if (total < kHashIndexThreshold) {
        return false;
    }
    const std::size_t cap  = next_pow2_at_least(std::max<std::size_t>(32, total * 2));
    const std::size_t mask = cap - 1;
    seg.scope_index.assign(cap, VisibleIdSlot{});
    const auto insert_runs = [&](const std::vector<CheckedRunPtr>& runs, bool from_first) {
        for (const CheckedRunPtr& run : runs) {
            for (const VisibleEntry& ve : run->entries()) {
                const std::uint64_t h   = hash_own_id(ve.own_id);
                std::size_t         pos = static_cast<std::size_t>(h) & mask;
                while (seg.scope_index[pos].ptr != nullptr) {
                    pos = (pos + 1) & mask;
                }
                seg.scope_index[pos] = VisibleIdSlot{h, &ve, from_first};
            }
        }
    };
    insert_runs(seg.scope.frame_prefix, false);
    insert_runs(seg.scope.first_segment, true);
    return true;
}

std::vector<std::vector<SegmentEntry>> TransactionEncoder::finish() const {
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    std::vector<std::vector<SegmentEntry>> out;
    out.reserve(segments_.size());
    for (const auto& seg : segments_) {
        std::vector<SegmentEntry> entries;
        entries.reserve(seg.entries.size());
        for (const auto& e : seg.entries) {
            entries.push_back(e.entry);
        }
        out.push_back(std::move(entries));
    }
    return out;
}

std::vector<std::vector<SegmentEntry>> TransactionEncoder::take_entries() {
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    std::vector<std::vector<SegmentEntry>> out(segments_.size());
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        const auto& src = segments_[s].entries;
        auto&       dst = out[s];
        dst.reserve(src.size());
        for (const auto& e : src) {
            dst.push_back(SegmentEntry{
                e.entry.format_code,
                e.entry.storage_schema_version,
                e.entry.own_id,
                {},
            });
        }
    }
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        auto& src = segments_[s].entries;
        auto& dst = out[s];
        for (std::size_t i = 0; i < src.size(); ++i) {
            dst[i].tuple = std::move(src[i].entry.tuple);
            src[i].entry.tuple.clear();
        }
    }
    entries_taken_ = true;
    return out;
}

std::vector<std::vector<std::string>> TransactionEncoder::take_segment_blob_digests() {
    std::vector<std::vector<std::string>> out(segments_.size());
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        auto& src = segments_[s].blob_digests;
        std::sort(src.begin(), src.end());
        src.erase(std::unique(src.begin(), src.end()), src.end());
        out[s] = std::move(src);
        src.clear();
    }
    return out;
}

EntryRef TransactionEncoder::add_record(std::size_t segment, std::string_view stored_text) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    // A record changes only its own segment: the entries it restates and the peers its tags name.
    SegmentState&     seg                 = segments_[segment];
    const std::size_t entries_before      = seg.entries.size();
    const std::size_t peers_before        = seg.peers.size();
    const std::size_t blob_digests_before = seg.blob_digests.size();
    try {
        const EntryRef ref = add_record_impl(segment, stored_text, false);
        ++text_calls_;
        return ref;
    } catch (...) {
        truncate(seg, entries_before, peers_before, blob_digests_before);
        throw;
    }
}

EntryRef TransactionEncoder::add_record(std::size_t segment, const VouchedText& vouched) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    // A record changes only its own segment: the entries it restates and the peers its tags name.
    SegmentState&     seg                 = segments_[segment];
    const std::size_t entries_before      = seg.entries.size();
    const std::size_t peers_before        = seg.peers.size();
    const std::size_t blob_digests_before = seg.blob_digests.size();
    try {
        std::optional<neograph::json> local_parsed;
        const neograph::json*         parsed_ptr = vouched.parsed();
        if (parsed_ptr == nullptr) {
            local_parsed = parse_record_text(vouched.text(), kVouchedPolicy);
            parsed_ptr   = &*local_parsed;
        }
        const neograph::json& parsed = *parsed_ptr;
        const ResolvedRecord  rec    = resolve_record(JsonTree::root(parsed), vouched.text());
        const EntryRef        ref    = add_resolved_record(segment, parsed, rec, false, kVouchedPolicy, nullptr);
        ++vouched_calls_;
        return ref;
    } catch (...) {
        truncate(seg, entries_before, peers_before, blob_digests_before);
        throw;
    }
}

EntryRef TransactionEncoder::add_vouched_parsed_record(std::size_t segment, const neograph::json& doc_owner,
                                                       JsonNode parsed_node, std::string_view canonical_text) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    SegmentState&     seg                 = segments_[segment];
    const std::size_t entries_before      = seg.entries.size();
    const std::size_t peers_before        = seg.peers.size();
    const std::size_t blob_digests_before = seg.blob_digests.size();
    try {
        const ResolvedRecord rec = resolve_record(parsed_node, canonical_text);
        const EntryRef       ref = add_resolved_record(segment, doc_owner, rec, false, kVouchedPolicy, nullptr);
        ++vouched_calls_;
        return ref;
    } catch (...) {
        truncate(seg, entries_before, peers_before, blob_digests_before);
        throw;
    }
}

neograph::json TransactionEncoder::parse_record_text(std::string_view stored_text, EntryPolicy policy) const {
    if (policy.check_canonical) {
        return parse_strict_and_optionally_check_canonical(stored_text, true);
    }
    try {
        return neograph::program::detail::parse_vouched_json_v3_layer(stored_text);
    } catch (...) {
        fail(RecordV3ErrorCode::BadRecordText, "vouched record text exceeds JSON limits or is not strict JSON");
    }
}

ResolvedRecord TransactionEncoder::resolve_record(JsonNode raw, std::string_view stored_text) const {
    ScannedRecordMembers scanned;
    scan_record_members(*data_, raw, lookups_->uniform_version_member, lookups_->common_version_member, scanned);
    const FormatEntry* const fmt = lookups_->find_format(raw_str_view(scanned.format_val));
    if (fmt == nullptr) {
        fail(RecordV3ErrorCode::UnknownFormat, "unregistered record format");
    }
    return build_resolved_record_from_members(
        *data_, *lookups_, scanned.members.span(), *fmt, scanned.common_version_val, lookups_->uniform_version_member,
        stored_text, raw);
}

ResolvedFields TransactionEncoder::resolve_struct(JsonNode raw, std::uint16_t struct_index) const {
    const StructDecl& st = data_->structs[struct_index];
    return resolve_fields_by_lookup(
        raw, fields_of(*data_, st).size(), lookups_->struct_lookups[struct_index]);
}

EntryRef TransactionEncoder::add_record_impl(std::size_t segment, std::string_view stored_text, bool is_restated) {
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    neograph::json       parsed = parse_record_text(stored_text, kTextPolicy);
    const ResolvedRecord rec    = resolve_record(JsonTree::root(parsed), stored_text);
    return add_resolved_record(segment, parsed, rec, is_restated, kTextPolicy, &parsed);
}

EntryRef TransactionEncoder::add_resolved_record(std::size_t segment, const neograph::json& doc_owner,
                                                 const ResolvedRecord& rec, bool is_restated, EntryPolicy policy,
                                                 neograph::json* mutable_for_hash) {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    // Measured first: the id check below consumes the document the record lives in.
    const std::size_t json_depth = json_container_depth_impl(
        rec.root, tree_state_ != nullptr ? &tree_state_->container_depths : nullptr);
    // Whether this entry reaches a tagged reference is gathered by the references it encodes, and handed to the entry
    // that restated it by note_reach.
    bool reaches = false;
    struct ReachSlot {
        bool*& slot;
        bool*  outer;
        ~ReachSlot() { slot = outer; }
    } reach_slot{reach_, reach_};
    reach_ = &reaches;

    if (!is_restated && rec.format->owning_stream != segments_[segment].scope.kind) {
        fail(RecordV3ErrorCode::WrongStream, "record format owning_stream differs from segment scope kind");
    }

    const auto                 fields = fields_of(*data_, *rec.table);
    std::optional<std::string> own_id;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const TypeNode& t   = type_of(*data_, fields[i]);
        const JsonNode  val = rec.fields.values[i];
        if (t.kind == FieldKind::Format) {
            if (!val || val.is_null()) {
                fail(RecordV3ErrorCode::PresenceMismatch, "missing format field");
            }
            if (!val.is_string() || raw_str_view(val) != rec.format->format) {
                fail(RecordV3ErrorCode::TypeMismatch, "format field does not match table format");
            }
        } else if (t.kind == FieldKind::SelfId) {
            if (rec.has_cached_own_id && val.is_valid() && rec.format_self_val.is_valid() &&
                val.identity() == rec.format_self_val.identity()) {
                own_id.emplace(rec.cached_own_id.data(), kOwnIdBytes);
            } else {
                own_id = raw_self_member_bytes(val, "missing SelfId field", "SelfId field must be a string");
            }
        }
    }

    if (own_id.has_value()) {
        const auto&         seg = segments_[segment];
        const std::uint64_t h   = hash_own_id(*own_id);
        if (ensure_entries_index(seg)) {
            const std::size_t mask = seg.entries_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(h) & mask;
            while (seg.entries_index[pos].idx != kEmptyEntryIdx) {
                if (seg.entries_index[pos].hash == h) {
                    const auto& existing = seg.entries[seg.entries_index[pos].idx];
                    if (existing.entry.format_code == rec.format->code && existing.entry.own_id == *own_id) {
                        fail(RecordV3ErrorCode::DuplicateEntry, "duplicate entry in segment");
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            for (const auto& existing : seg.entries) {
                if (existing.entry.format_code == rec.format->code && existing.entry.own_id == *own_id) {
                    fail(RecordV3ErrorCode::DuplicateEntry, "duplicate entry in segment");
                }
            }
        }
        if (ensure_scope_index(seg)) {
            const std::size_t mask = seg.scope_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(h) & mask;
            while (seg.scope_index[pos].ptr != nullptr) {
                if (seg.scope_index[pos].hash == h) {
                    const VisibleEntry& ve = *seg.scope_index[pos].ptr;
                    if (ve.format_code == rec.format->code && ve.own_id == *own_id) {
                        fail(RecordV3ErrorCode::DuplicateEntry,
                             seg.scope_index[pos].from_first ? "duplicate entry in first_segment"
                                                             : "duplicate entry in frame_prefix");
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            if (any_visible(seg.scope.frame_prefix, [&](const VisibleEntry& ve) {
                    return ve.format_code == rec.format->code && ve.own_id == *own_id;
                })) {
                fail(RecordV3ErrorCode::DuplicateEntry, "duplicate entry in frame_prefix");
            }
            if (any_visible(seg.scope.first_segment, [&](const VisibleEntry& ve) {
                    return ve.format_code == rec.format->code && ve.own_id == *own_id;
                })) {
                fail(RecordV3ErrorCode::DuplicateEntry, "duplicate entry in first_segment");
            }
        }
    }

    std::string tuple;
    tuple.reserve(std::min<std::size_t>(rec.stored_text.size() + 64U, 16384U));
    encode_fields(tuple, segment, doc_owner, rec.fields, fields,
                  lookups_->table_lookups[rec.table_index].tuple_count, true, 0, policy);

    // The fields are encoded first, so a record that is also wrong in a field is refused for that field before own-id
    // verification. Vouched records already had their id verified by the typed layer, while the SelfId-field guard
    // applies to both paths.
    if (rec.table->self_id != SelfIdInHash::NoOwnId) {
        if (!own_id.has_value()) {
            fail(RecordV3ErrorCode::BadOwnId, "table has an own id, but the record has no SelfId field");
        }
        if (policy.recompute_own_id) {
            require_content_gives(*data_, *rec.format, *rec.table, std::move(*mutable_for_hash), *own_id);
        }
    }

    auto&             entries = segments_[segment].entries;
    const std::size_t idx     = entries.size();
    entries.push_back(EncodedEntry{
        SegmentEntry{rec.format->code, rec.version, std::move(own_id), std::move(tuple)},
        std::string(rec.stored_text),
        reaches,
        {},
        json_depth,
    });
    index_new_entry(segments_[segment], idx);
    if (tree_state_ != nullptr) {
        tree_state_->container_depths.emplace(rec.root.identity(), json_depth);
    }
    return EntryRef{segment, idx};
}

void TransactionEncoder::encode_fields(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                                       const ResolvedFields& resolved, std::span<const FieldDecl> fields,
                                       std::size_t tuple_count, bool is_table, std::size_t depth, EntryPolicy policy) {
    if (resolved.has_undeclared) {
        fail(RecordV3ErrorCode::UndeclaredMember, "undeclared JSON object member");
    }
    if (depth + 1 > limits_.max_depth) {
        fail(RecordV3ErrorCode::DepthExceeded, "tuple or struct nesting exceeds max_depth");
    }
    cbor_append_array_head(out, tuple_count);

    for (std::size_t i = 0; i < fields.size(); ++i) {
        const FieldDecl& f = fields[i];
        const TypeNode&  t = type_of(*data_, f);
        if (is_table && is_envelope_kind(t.kind)) {
            continue;
        }
        const JsonNode val     = resolved.values[i];
        const bool     present = val.is_valid();
        if (f.requires_field != kNoIndex) {
            const bool sib_present = resolved.values[f.requires_field].is_valid();
            if (present != sib_present) {
                fail(RecordV3ErrorCode::PresenceMismatch, "field presence differs from requires_field sibling");
            }
            if (!present) {
                cbor_append_null(out);
                continue;
            }
        }

        switch (f.presence) {
            case Presence::Required: {
                if (!present) {
                    fail(RecordV3ErrorCode::PresenceMismatch, "required member is absent");
                }
                if (val.is_null() && t.kind != FieldKind::Json) {
                    fail(RecordV3ErrorCode::PresenceMismatch, "required member is null");
                }
                encode_value(out, segment, doc_owner, val, t, f.name, depth + 1, policy);
                break;
            }
            case Presence::Nullable: {
                if (!present) {
                    fail(RecordV3ErrorCode::PresenceMismatch, "nullable member is absent");
                }
                if (val.is_null()) {
                    cbor_append_null(out);
                } else {
                    encode_value(out, segment, doc_owner, val, t, f.name, depth + 1, policy);
                }
                break;
            }
            case Presence::AbsentUnlessSet: {
                if (!present) {
                    cbor_append_null(out);
                } else {
                    if (val.is_null()) {
                        fail(RecordV3ErrorCode::PresenceMismatch, "absent-unless-set member is null");
                    }
                    encode_value(out, segment, doc_owner, val, t, f.name, depth + 1, policy);
                }
                break;
            }
            case Presence::EmptyMeansNone: {
                if (!present) {
                    fail(RecordV3ErrorCode::PresenceMismatch, "empty-means-none member is absent");
                }
                if (val.is_null()) {
                    fail(RecordV3ErrorCode::PresenceMismatch, "empty-means-none member is null");
                }
                if (!val.is_string()) {
                    fail(RecordV3ErrorCode::TypeMismatch, "empty-means-none member must be a string");
                }
                if (val.size() == 0) {
                    cbor_append_null(out);
                } else {
                    encode_value(out, segment, doc_owner, val, t, f.name, depth + 1, policy);
                }
                break;
            }
        }
    }
}

void TransactionEncoder::encode_value(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                                      JsonNode value, const TypeNode& type, std::string_view field_name,
                                      std::size_t depth, EntryPolicy policy) {
    switch (type.kind) {
        case FieldKind::Bool: {
            if (!value.is_bool()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected boolean value");
            }
            cbor_append_bool(out, value.as_bool());
            return;
        }
        case FieldKind::Text: {
            if (!value.is_string()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected string value for Text field");
            }
            const std::string_view s = raw_str_view(value);
            try {
                neograph::detail::validate_utf8(s);
            } catch (...) {
                fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in Text field");
            }
            cbor_append_text(out, s);
            return;
        }
        case FieldKind::Token: {
            if (!value.is_string()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected string value for Token field");
            }
            const std::string_view s = raw_str_view(value);
            try {
                neograph::detail::validate_utf8(s);
            } catch (...) {
                fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in Token field");
            }
            try {
                neograph::detail::validate_token(s, field_name);
            } catch (...) {
                fail(RecordV3ErrorCode::BadToken, "invalid token value");
            }
            cbor_append_text(out, s);
            return;
        }
        case FieldKind::Digest:
        case FieldKind::Link: {
            if (!value.is_string()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected string value for Digest/Link field");
            }
            const std::string raw = own_id_bytes(raw_str_view(value));
            cbor_append_bytes(out, raw);
            return;
        }
        case FieldKind::UInt: {
            if (!value.is_unsigned() && !value.is_signed()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected integer value for UInt field");
            }
            std::uint64_t u = 0;
            if (value.is_unsigned()) {
                u = value.as_unsigned();
            } else {
                const long long s = value.as_signed();
                if (s < 0) {
                    fail(RecordV3ErrorCode::IntegerOutOfRange, "negative value for UInt field");
                }
                u = static_cast<std::uint64_t>(s);
            }
            if (type.int_bits == 32 && u > std::numeric_limits<std::uint32_t>::max()) {
                fail(RecordV3ErrorCode::IntegerOutOfRange, "value exceeds uint32");
            }
            cbor_append_uint(out, u);
            return;
        }
        case FieldKind::Int: {
            if (!value.is_unsigned() && !value.is_signed()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected integer value for Int field");
            }
            std::int64_t s = 0;
            if (value.is_unsigned()) {
                const std::uint64_t u = value.as_unsigned();
                if (u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                    fail(RecordV3ErrorCode::IntegerOutOfRange, "unsigned value exceeds int64");
                }
                s = static_cast<std::int64_t>(u);
            } else {
                s = value.as_signed();
            }
            if (type.int_bits == 32 &&
                (s < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()) ||
                 s > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))) {
                fail(RecordV3ErrorCode::IntegerOutOfRange, "value exceeds int32");
            }
            cbor_append_int(out, s);
            return;
        }
        case FieldKind::Struct: {
            if (!value.is_object()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON object for Struct field");
            }
            const StructDecl& st = struct_of(*data_, type);
            if (tree_state_ != nullptr) {
                if (const ResolvedFields* cached = tree_state_->structs.find(value.identity())) {
                    encode_fields(out, segment, doc_owner, *cached, fields_of(*data_, st),
                                  lookups_->struct_lookups[type.struct_index].tuple_count, false, depth, policy);
                    return;
                }
            }
            const ResolvedFields resolved = resolve_struct(value, type.struct_index);
            encode_fields(out, segment, doc_owner, resolved, fields_of(*data_, st),
                          lookups_->struct_lookups[type.struct_index].tuple_count, false, depth, policy);
            return;
        }
        case FieldKind::List: {
            if (!value.is_array()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON array for List field");
            }
            if (depth + 1 > limits_.max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "List nesting exceeds max_depth");
            }
            const TypeNode& elem_type = element_of(*data_, type);
            cbor_append_array_head(out, value.size());
            for (const JsonNode elem : value.elements()) {
                if (elem.is_null() && elem_type.kind != FieldKind::Json) {
                    fail(RecordV3ErrorCode::TypeMismatch, "null element in non-Json List");
                }
                encode_value(out, segment, doc_owner, elem, elem_type, field_name, depth + 1, policy);
            }
            return;
        }
        case FieldKind::Json: {
            const std::size_t rem_depth = (depth <= limits_.max_depth) ? (limits_.max_depth - depth) : 0;
            (void)encode_raw_json_at(out, value, 0, rem_depth, container_version_, blob_stager_,
                                     &segments_[segment].blob_digests);
            return;
        }
        case FieldKind::Embedded: {
            if (!value.is_object()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON object for Embedded field");
            }
            encode_reference(out, segment, doc_owner, value, std::nullopt, type, depth, policy);
            return;
        }
        case FieldKind::EmbeddedText: {
            if (!value.is_string()) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected JSON string for EmbeddedText field");
            }
            const std::string_view text        = raw_str_view(value);
            const neograph::json   parsed      = parse_record_text(text, kTextPolicy);
            const JsonNode         parsed_root = JsonTree::root(parsed);
            if (!parsed_root.is_object()) {
                fail(RecordV3ErrorCode::BadRecordText, "EmbeddedText JSON must be an object");
            }
            encode_reference(out, segment, parsed, parsed_root, text, type, depth, kTextPolicy);
            return;
        }
        case FieldKind::Format:
        case FieldKind::Version:
        case FieldKind::SelfId:
            break;
    }
}

bool TransactionEncoder::encode_existing_reference(std::string& out, std::size_t segment,
                                                   std::span<const std::uint32_t> allowed,
                                                   const FormatEntry& target_fmt, std::string_view target_own_id,
                                                   std::string_view target_canonical, std::size_t depth) {
    // Same-id reuse checks (own_id, content_digest) and stored canonical text when present: a record whose hash.omit
    // names a non-envelope field can share own_id across distinct contents, so reuse requires matching content digests.
    std::optional<std::string> cached_target_digest;
    const auto                 target_digest = [&]() -> const std::string& {
        if (!cached_target_digest.has_value()) {
            cached_target_digest = content_digest_of_text(target_fmt, target_canonical);
        }
        return *cached_target_digest;
    };
    const auto check_match = [&](std::string_view held_digest, std::string_view candidate_text) {
        if (!candidate_text.empty()) {
            if (candidate_text != target_canonical) {
                fail(RecordV3ErrorCode::ReferenceMismatch, "candidate text differs from embedded record");
            }
            return;
        }
        if (held_digest.empty() || held_digest != target_digest()) {
            fail(RecordV3ErrorCode::ReferenceMismatch, "candidate content digest differs from embedded record");
        }
    };

    const std::uint64_t target_hash = hash_own_id(target_own_id);

    // Steps 1-3: own stream (entries already added to this segment, frame_prefix, first_segment).
    {
        const auto& own_seg = segments_[segment];
        if (ensure_entries_index(own_seg)) {
            const std::size_t mask = own_seg.entries_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(target_hash) & mask;
            while (own_seg.entries_index[pos].idx != kEmptyEntryIdx) {
                if (own_seg.entries_index[pos].hash == target_hash) {
                    const auto& e = own_seg.entries[own_seg.entries_index[pos].idx];
                    if (format_in_targets(static_cast<std::uint32_t>(e.entry.format_code), allowed) &&
                        e.entry.own_id == target_own_id) {
                        check_match(e.content_digest, e.text);
                        note_reach(e.reaches_tag);
                        cbor_append_bytes(out, target_own_id);
                        return true;
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            for (const auto& e : own_seg.entries) {
                if (format_in_targets(static_cast<std::uint32_t>(e.entry.format_code), allowed) &&
                    e.entry.own_id == target_own_id) {
                    check_match(e.content_digest, e.text);
                    note_reach(e.reaches_tag);
                    cbor_append_bytes(out, target_own_id);
                    return true;
                }
            }
        }
        if (ensure_scope_index(own_seg)) {
            const std::size_t mask = own_seg.scope_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(target_hash) & mask;
            while (own_seg.scope_index[pos].ptr != nullptr) {
                if (own_seg.scope_index[pos].hash == target_hash) {
                    const VisibleEntry& ve = *own_seg.scope_index[pos].ptr;
                    if (format_in_targets(ve.format_code, allowed) && ve.own_id == target_own_id) {
                        check_match(ve.content_digest, ve.text);
                        cbor_append_bytes(out, target_own_id);
                        return true;
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            const auto named_by_scope = [&](const VisibleEntry& ve) {
                if (format_in_targets(ve.format_code, allowed) && ve.own_id == target_own_id) {
                    check_match(ve.content_digest, ve.text);
                    return true;
                }
                return false;
            };
            if (any_visible(own_seg.scope.frame_prefix, named_by_scope) ||
                any_visible(own_seg.scope.first_segment, named_by_scope)) {
                cbor_append_bytes(out, target_own_id);
                return true;
            }
        }
    }

    // Step 4: the own entries of the other segments of the transaction that are of the stream owning the target's format,
    // in add_segment order. A segment's frame prefix and first segment belong to earlier transactions and are not named
    // from here, and a copy that another stream restated is not named either.
    struct TaggedCandidate {
        std::size_t      segment = 0;
        std::string_view digest;
        std::string_view text;
    };
    std::vector<TaggedCandidate> matches;
    for (std::size_t s = 0; s < segments_.size(); ++s) {
        if (s == segment || segments_[s].scope.kind != target_fmt.owning_stream) {
            continue;
        }
        const auto& peer_seg = segments_[s];
        if (ensure_entries_index(peer_seg)) {
            const std::size_t mask = peer_seg.entries_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(target_hash) & mask;
            while (peer_seg.entries_index[pos].idx != kEmptyEntryIdx) {
                if (peer_seg.entries_index[pos].hash == target_hash) {
                    const auto& e = peer_seg.entries[peer_seg.entries_index[pos].idx];
                    if (format_in_targets(static_cast<std::uint32_t>(e.entry.format_code), allowed) &&
                        e.entry.own_id == target_own_id) {
                        matches.push_back(TaggedCandidate{s, e.content_digest, e.text});
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            for (const auto& e : peer_seg.entries) {
                if (format_in_targets(static_cast<std::uint32_t>(e.entry.format_code), allowed) &&
                    e.entry.own_id == target_own_id) {
                    matches.push_back(TaggedCandidate{s, e.content_digest, e.text});
                }
            }
        }
    }

    if (matches.size() > 1) {
        fail(RecordV3ErrorCode::AmbiguousReference, "multiple candidates in other segments");
    }
    if (matches.size() == 1) {
        check_match(matches[0].digest, matches[0].text);
        const auto& named = segments_[matches[0].segment];
        const auto* sk    = find_stream_kind(*data_, named.scope.kind);
        auto&       peers = segments_[segment].peers;
        if (std::find(peers.begin(), peers.end(), matches[0].segment) == peers.end()) {
            peers.push_back(matches[0].segment);
        }
        if (depth + 1 > limits_.max_depth) {
            fail(RecordV3ErrorCode::DepthExceeded, "tagged reference exceeds max_depth");
        }
        note_reach(true);
        cbor_append_array_head(out, 3);
        cbor_append_uint(out, sk->code);
        cbor_append_uint(out, named.scope.sequence);
        cbor_append_bytes(out, target_own_id);
        return true;
    }
    return false;
}

void TransactionEncoder::encode_reference(std::string& out, std::size_t segment, const neograph::json& doc_owner,
                                          JsonNode target_val,
                                          std::optional<std::string_view> prechecked_canonical, const TypeNode& type,
                                          std::size_t depth, EntryPolicy policy) {
    const auto allowed = targets_of(*data_, type);

    if (tree_state_ != nullptr && !prechecked_canonical.has_value()) {
        if (const ResolvedRecord* target_rec = tree_state_->records.find(target_val.identity())) {
            const FormatEntry* const target_fmt = target_rec->format;
            if (!format_in_targets(target_fmt->code, allowed)) {
                fail(RecordV3ErrorCode::WrongTargetFormat, "embedded record format is not in declared target list");
            }
            const std::string_view target_own_id = resolve_cached_own_id_bytes(
                *target_rec, "embedded record has no id", "embedded record id must be a string");
            if (encode_existing_reference(
                    out, segment, allowed, *target_fmt, target_own_id, target_rec->stored_text, depth)) {
                return;
            }
            if (target_fmt->reference_only) {
                const EntryRef restated = policy.recompute_own_id
                                              ? add_record_impl(segment, target_rec->stored_text, true)
                                              : add_resolved_record(segment, doc_owner, *target_rec, true, policy, nullptr);
                note_reach(segments_[segment].entries[restated.index].reaches_tag);
                cbor_append_bytes(out, target_own_id);
                return;
            }
            fail(RecordV3ErrorCode::MissingReference, "referenced history record is not visible");
        }
    }

    std::string      canonical_owned;
    std::string_view canonical_sv;
    if (prechecked_canonical.has_value()) {
        canonical_sv = *prechecked_canonical;
    } else {
        canonical_owned = canonicalize_embedded_object(doc_owner, target_val, policy.validate_embedded_limits);
        canonical_sv    = canonical_owned;
    }

    ScannedRecordMembers scanned;
    scan_record_members(*data_, target_val, lookups_->uniform_version_member, lookups_->common_version_member, scanned);
    const FormatEntry* const target_fmt = lookups_->find_format(raw_str_view(scanned.format_val));
    if (target_fmt == nullptr) {
        fail(RecordV3ErrorCode::UnknownFormat, "unregistered record format");
    }
    if (!format_in_targets(target_fmt->code, allowed)) {
        fail(RecordV3ErrorCode::WrongTargetFormat, "embedded record format is not in declared target list");
    }
    JsonNode self_val;
    for (const RawMember& m : scanned.members.span()) {
        if (m.key == target_fmt->self_member) {
            self_val = m.val;
            break;
        }
    }
    const std::string target_own_id =
        raw_self_member_bytes(self_val, "embedded record has no id", "embedded record id must be a string");
    if (encode_existing_reference(out, segment, allowed, *target_fmt, target_own_id, canonical_sv, depth)) {
        return;
    }
    if (target_fmt->reference_only) {
        EntryRef restated{};
        if (policy.recompute_own_id) {
            restated = add_record_impl(segment, canonical_sv, true);
        } else {
            const ResolvedRecord restated_rec = build_resolved_record_from_members(
                *data_, *lookups_, scanned.members.span(), *target_fmt, scanned.common_version_val,
                lookups_->uniform_version_member, canonical_sv, target_val);
            restated = add_resolved_record(segment, doc_owner, restated_rec, true, policy, nullptr);
        }
        note_reach(segments_[segment].entries[restated.index].reaches_tag);
        cbor_append_bytes(out, target_own_id);
        return;
    }
    fail(RecordV3ErrorCode::MissingReference, "referenced history record is not visible");
}

void TransactionEncoder::visit_embedded_in_fields(const neograph::json& doc_owner, const ResolvedFields& resolved,
                                                  std::span<const FieldDecl> fields,
                                                  const SegmentRouter& segment_of_kind, EntryPolicy policy) {
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const FieldDecl& f = fields[i];
        if (!lookups_->type_embeds(f.type)) {
            continue;
        }
        const TypeNode& t = type_of(*data_, f);
        if (is_envelope_kind(t.kind)) {
            continue;
        }
        const JsonNode val = resolved.values[i];
        if (!val || val.is_null()) {
            continue;
        }
        if (f.presence == Presence::EmptyMeansNone && val.is_string() && val.size() == 0) {
            continue;
        }
        visit_embedded_in_value(doc_owner, val, t, segment_of_kind, policy);
    }
}

void TransactionEncoder::place_embedded_record(const neograph::json& doc_owner, const ResolvedRecord& rec,
                                               const SegmentRouter& segment_of_kind, EntryPolicy policy) {
    if (lookups_->table_embeds(rec.table_index)) {
        visit_embedded_in_fields(doc_owner, rec.fields, fields_of(*data_, *rec.table), segment_of_kind, policy);
    }

    // The record is reused by the format's declared own id, not by the look of the value.
    if (rec.format->own_id) {
        const std::string_view own_id = resolve_cached_own_id_bytes(
            rec, "missing SelfId field", "SelfId field must be a string");
        if (holds_identical(*rec.format, own_id, rec.stored_text)) {
            return;
        }
    }

    const std::optional<std::size_t> seg_idx = segment_of_kind(rec.format->owning_stream);
    if (!seg_idx.has_value()) {
        // No one unique segment holds the stream's records here: a reference-only record is restated where it is
        // referenced; any other record has no place.
        if (rec.format->reference_only) {
            return;
        }
        fail(RecordV3ErrorCode::NoSegmentForStream, "the transaction has no unique segment for the record's stream");
    }
    if (*seg_idx >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment_of_kind returned out-of-range segment");
    }
    if (policy.recompute_own_id) {
        (void)add_record_impl(*seg_idx, rec.stored_text, false);
    } else {
        (void)add_resolved_record(*seg_idx, doc_owner, rec, false, policy, nullptr);
    }
}

void TransactionEncoder::visit_embedded_in_value(const neograph::json& doc_owner, JsonNode value,
                                                 const TypeNode& type, const SegmentRouter& segment_of_kind,
                                                 EntryPolicy policy) {
    switch (type.kind) {
        case FieldKind::Struct: {
            if (value.is_object() && lookups_->struct_embeds(type.struct_index)) {
                (void)struct_of(*data_, type);
                ResolvedFields        local_fields;
                const ResolvedFields* fields_ptr = nullptr;
                if (tree_state_ != nullptr) {
                    if (const ResolvedFields* existing = tree_state_->structs.find(value.identity())) {
                        fields_ptr = existing;
                    } else {
                        fields_ptr = tree_state_->structs
                                         .emplace(value.identity(), resolve_struct(value, type.struct_index))
                                         .first;
                    }
                } else {
                    local_fields = resolve_struct(value, type.struct_index);
                    fields_ptr   = &local_fields;
                }
                visit_embedded_in_fields(
                    doc_owner, *fields_ptr, fields_of(*data_, struct_of(*data_, type)), segment_of_kind, policy);
            }
            break;
        }
        case FieldKind::List: {
            if (value.is_array() && lookups_->type_embeds(type.element_type)) {
                const TypeNode& elem = element_of(*data_, type);
                for (const JsonNode item : value.elements()) {
                    visit_embedded_in_value(doc_owner, item, elem, segment_of_kind, policy);
                }
            }
            break;
        }
        case FieldKind::Embedded: {
            if (value.is_object()) {
                if (policy.validate_embedded_limits) {
                    std::string canonical = canonicalize_embedded_object(doc_owner, value, true);
                    add_embedded_subtree(canonical, segment_of_kind);
                    break;
                }
                if (tree_state_ != nullptr) {
                    if (const ResolvedRecord* existing = tree_state_->records.find(value.identity());
                        existing != nullptr && !existing->stored_text.empty()) {
                        place_embedded_record(doc_owner, *existing, segment_of_kind, policy);
                        break;
                    }
                }
                std::string           canonical = canonicalize_embedded_object(doc_owner, value, false);
                std::string_view      canonical_sv;
                ResolvedRecord        local_rec;
                const ResolvedRecord* child_ptr = nullptr;
                if (tree_state_ != nullptr) {
                    tree_state_->canonical_texts.push_back(std::move(canonical));
                    canonical_sv = tree_state_->canonical_texts.back();
                    child_ptr =
                        tree_state_->records.emplace(value.identity(), resolve_record(value, canonical_sv)).first;
                } else {
                    canonical_sv = canonical;
                    local_rec    = resolve_record(value, canonical_sv);
                    child_ptr    = &local_rec;
                }
                place_embedded_record(doc_owner, *child_ptr, segment_of_kind, policy);
            }
            break;
        }
        case FieldKind::EmbeddedText: {
            if (value.is_string()) {
                add_embedded_subtree(raw_str_view(value), segment_of_kind);
            }
            break;
        }
        default:
            break;
    }
}

std::string TransactionEncoder::content_digest_of_text(const FormatEntry& format, std::string_view text) const {
    (void)format;
    return compute_content_digest_from_text(*data_, text);
}

std::string TransactionEncoder::ensure_encoded_content_digest(const EncodedEntry& entry) const {
    if (!entry.content_digest.empty()) {
        return entry.content_digest;
    }
    if (entry.entry.format_code > std::numeric_limits<std::uint32_t>::max() ||
        entry.entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
        return {};
    }
    const FormatEntry* const fmt = find_format_code(*data_, static_cast<std::uint32_t>(entry.entry.format_code));
    const FieldTable* const  table =
        find_table(*data_, static_cast<std::uint32_t>(entry.entry.format_code),
                   static_cast<std::uint32_t>(entry.entry.storage_schema_version));
    if (fmt == nullptr || table == nullptr || !fmt->own_id || !entry.entry.own_id.has_value()) {
        return {};
    }
    if (fmt->content_domain.empty() && table->omitted_count == 0) {
        entry.content_digest = own_id_text(*entry.entry.own_id);
    } else if (!fmt->content_domain.empty() && !entry.text.empty()) {
        entry.content_digest = compute_content_digest_from_text(*data_, entry.text);
    }
    return entry.content_digest;
}

std::string TransactionEncoder::ensure_visible_content_digest(const VisibleEntry& entry) const {
    if (!entry.content_digest.empty()) {
        return entry.content_digest;
    }
    const FormatEntry* const fmt   = find_format_code(*data_, entry.format_code);
    const FieldTable* const  table = find_table(*data_, entry.format_code, entry.storage_schema_version);
    if (fmt == nullptr || table == nullptr || !fmt->own_id || entry.own_id.empty()) {
        return {};
    }
    if (fmt->content_domain.empty() && table->omitted_count == 0) {
        return own_id_text(entry.own_id);
    }
    if (!fmt->content_domain.empty() && !entry.text.empty()) {
        return compute_content_digest_from_text(*data_, entry.text);
    }
    return {};
}

bool TransactionEncoder::holds_identical(const FormatEntry& format, std::string_view own_id,
                                         std::string_view text) const {
    std::optional<std::string> cached_target_digest;
    const auto                 target_digest = [&]() -> const std::string& {
        if (!cached_target_digest.has_value()) {
            cached_target_digest = content_digest_of_text(format, text);
        }
        return *cached_target_digest;
    };
    const auto same = [&](std::uint32_t code, std::string_view id, std::string_view held_digest,
                          std::string_view held_text) {
        if (code != format.code || id != own_id) {
            return false;
        }
        if (!held_text.empty()) {
            if (held_text != text) {
                fail(RecordV3ErrorCode::DuplicateEntry, "a record of the same id and another text is already held");
            }
            return true;
        }
        if (held_digest.empty() || held_digest != target_digest()) {
            fail(RecordV3ErrorCode::DuplicateEntry,
                 "a record of the same id and another content digest is already held");
        }
        return true;
    };
    const std::uint64_t own_hash = hash_own_id(own_id);
    for (const auto& seg : segments_) {
        if (seg.scope.kind != format.owning_stream) {
            continue;
        }
        if (ensure_entries_index(seg)) {
            const std::size_t mask = seg.entries_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(own_hash) & mask;
            while (seg.entries_index[pos].idx != kEmptyEntryIdx) {
                if (seg.entries_index[pos].hash == own_hash) {
                    const auto& e = seg.entries[seg.entries_index[pos].idx];
                    if (e.entry.own_id.has_value() && same(e.entry.format_code, *e.entry.own_id, e.content_digest, e.text)) {
                        return true;
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            for (const auto& e : seg.entries) {
                if (e.entry.own_id.has_value() && same(e.entry.format_code, *e.entry.own_id, e.content_digest, e.text)) {
                    return true;
                }
            }
        }
        if (ensure_scope_index(seg)) {
            const std::size_t mask = seg.scope_index.size() - 1;
            std::size_t       pos  = static_cast<std::size_t>(own_hash) & mask;
            while (seg.scope_index[pos].ptr != nullptr) {
                if (seg.scope_index[pos].hash == own_hash) {
                    const VisibleEntry& ve = *seg.scope_index[pos].ptr;
                    if (same(ve.format_code, ve.own_id, ve.content_digest, ve.text)) {
                        return true;
                    }
                }
                pos = (pos + 1) & mask;
            }
        } else {
            const auto held_in_scope = [&](const VisibleEntry& ve) {
                return same(ve.format_code, ve.own_id, ve.content_digest, ve.text);
            };
            if (any_visible(seg.scope.frame_prefix, held_in_scope) || any_visible(seg.scope.first_segment, held_in_scope)) {
                return true;
            }
        }
    }
    return false;
}

void TransactionEncoder::add_embedded_subtree(std::string_view stored_text, const SegmentRouter& segment_of_kind) {
    const neograph::json parsed = parse_record_text(stored_text, kTextPolicy);
    const ResolvedRecord rec    = resolve_record(JsonTree::root(parsed), stored_text);
    place_embedded_record(parsed, rec, segment_of_kind, kTextPolicy);
}

EntryRef TransactionEncoder::add_record_tree(std::size_t segment, std::string_view stored_text,
                                             const SegmentRouter& segment_of_kind) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    const Mark before = mark();
    try {
        const neograph::json parsed   = parse_record_text(stored_text, kTextPolicy);
        const ResolvedRecord root_rec = resolve_record(JsonTree::root(parsed), stored_text);
        if (lookups_->table_embeds(root_rec.table_index)) {
            visit_embedded_in_fields(parsed, root_rec.fields, fields_of(*data_, *root_rec.table),
                                     segment_of_kind, kTextPolicy);
        }
        const EntryRef ref = add_record_impl(segment, stored_text, false);
        ++text_calls_;
        return ref;
    } catch (...) {
        rollback(before);
        throw;
    }
}

EntryRef TransactionEncoder::add_record_tree(std::size_t segment, const VouchedText& vouched,
                                             const SegmentRouter& segment_of_kind) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    if (entries_taken_) {
        fail(RecordV3ErrorCode::BadScope, "transaction entries already taken");
    }
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    const Mark    before = mark();
    TreeWalkState tree_state;
    struct TreeStateSlot {
        TreeWalkState*& slot;
        TreeWalkState*  outer;
        ~TreeStateSlot() { slot = outer; }
    } tree_state_slot{tree_state_, tree_state_};
    tree_state_ = &tree_state;
    try {
        std::optional<neograph::json> local_parsed;
        const neograph::json*         parsed_ptr = vouched.parsed();
        if (parsed_ptr == nullptr) {
            local_parsed = parse_record_text(vouched.text(), kVouchedPolicy);
            parsed_ptr   = &*local_parsed;
        }
        const neograph::json& parsed   = *parsed_ptr;
        const ResolvedRecord  root_rec = resolve_record(JsonTree::root(parsed), vouched.text());
        if (lookups_->table_embeds(root_rec.table_index)) {
            if (vouched.has_canonical_slices()) {
                std::size_t            pos       = 0;
                const std::string_view root_text = vouched.text();
                if (!extract_embedded_spans_in_object(
                        *data_, *lookups_, tree_state, limits_.max_depth, root_text, pos, root_rec.fields,
                        fields_of(*data_, *root_rec.table), lookups_->table_lookups[root_rec.table_index], 0) ||
                    pos != root_text.size()) {
                    tree_state.records.clear();
                    tree_state.structs.clear();
                }
            }
            visit_embedded_in_fields(parsed, root_rec.fields, fields_of(*data_, *root_rec.table),
                                     segment_of_kind, kVouchedPolicy);
        }
        const EntryRef ref = add_resolved_record(segment, parsed, root_rec, false, kVouchedPolicy, nullptr);
        ++vouched_calls_;
        return ref;
    } catch (...) {
        rollback(before);
        throw;
    }
}

TransactionDecoder::TransactionDecoder(RecordLimits limits) : TransactionDecoder(limits, schema_data()) {}

namespace {

// The most bytes a decoder holds for the values of the entries it rebuilt: the declared decoder_max_body_bytes, the
// largest body a decoder takes; a setting not above 0 holds no value.
std::size_t value_memo_bound_of(const Configuration& configuration) noexcept {
    if (configuration.decoder_max_body_bytes <= 0) {
        return 0;
    }
    const auto declared = static_cast<std::uint64_t>(configuration.decoder_max_body_bytes);
    return declared > std::numeric_limits<std::size_t>::max() ? std::numeric_limits<std::size_t>::max()
                                                               : static_cast<std::size_t>(declared);
}

}  // namespace

std::size_t document_bytes(const neograph::json& value) noexcept {
    return JsonTree::allocated_bytes(value);
}

namespace {

std::size_t inline_string_capacity() noexcept {
    static const std::size_t capacity = std::string().capacity();
    return capacity;
}

}  // namespace

std::size_t string_heap_bytes(const std::string& text) noexcept {
    return text.capacity() > inline_string_capacity() ? text.capacity() + 1 : 0;
}

std::size_t string_heap_floor(std::size_t length) noexcept {
    return length > inline_string_capacity() ? length + 1 : 0;
}

TransactionDecoder::TransactionDecoder(RecordLimits limits, const SchemaData& data)
    : limits_(limits), data_(&data), value_memo_bound_(value_memo_bound_of(data.configuration)) {}

std::size_t TransactionDecoder::add_segment(StreamScope scope, std::vector<SegmentEntry> entries,
                                            std::vector<std::size_t> peers, std::uint64_t container_version) {
    return add_segment(check_scope_entries(*data_, std::move(scope), counter_), std::move(entries), std::move(peers),
                       container_version);
}

std::size_t TransactionDecoder::add_segment(CheckedScope scope, std::vector<SegmentEntry> entries,
                                            std::vector<std::size_t> peers, std::uint64_t container_version) {
    check_checked_scope(*data_, scope);
    const std::size_t idx = segments_.size();
    for (std::size_t k = 0; k < peers.size(); ++k) {
        if (peers[k] == idx) {
            fail(RecordV3ErrorCode::BadScope, "a segment is not its own peer");
        }
        if (std::find(peers.begin(), peers.begin() + static_cast<std::ptrdiff_t>(k), peers[k]) !=
            peers.begin() + static_cast<std::ptrdiff_t>(k)) {
            fail(RecordV3ErrorCode::BadScope, "peer listed twice");
        }
    }
    const std::size_t       peer_count = peers.size();
    std::vector<EntryState> entry_states;
    entry_states.reserve(entries.size());
    for (SegmentEntry& entry : entries) {
        entry_states.emplace_back(std::move(entry));
    }
    segments_.push_back(SegmentState{
        std::move(scope),
        std::move(entry_states),
        std::move(peers),
        std::vector<bool>(peer_count, false),
        {},
        {},
        container_version,
        nullptr,
    });
    return idx;
}

void TransactionDecoder::set_observed_blob_digests(std::size_t segment, std::vector<std::string>* out) {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    segments_[segment].observed_blob_digests = out;
}

JsonBlobDecodeContext TransactionDecoder::blob_decode_context(std::size_t segment) const {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    const SegmentState& seg = segments_[segment];
    return JsonBlobDecodeContext{seg.container_version, blob_resolver_, blob_bypass_cache_,
                                 seg.observed_blob_digests};
}

void TransactionDecoder::rebuild_segment_verify_peers(std::size_t segment) {
    if (segment >= segments_.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment index out of range");
    }
    for (std::size_t i = 0; i < segments_[segment].entries.size(); ++i) {
        (void)rebuild_ref(segment, i);
    }
    for (std::size_t k = 0; k < segments_[segment].peers.size(); ++k) {
        if (segments_[segment].peers[k] >= segments_.size()) {
            fail(RecordV3ErrorCode::BadScope, "listed peer segment is not added");
        }
        if (!segments_[segment].peer_named[k]) {
            fail(RecordV3ErrorCode::UnusedPeer, "a listed peer is named by no tag of the segment");
        }
    }
}

std::vector<std::string> TransactionDecoder::rebuild_segment(std::size_t segment) {
    rebuild_segment_verify_peers(segment);
    std::vector<std::string> texts;
    texts.reserve(segments_[segment].entries.size());
    for (std::size_t i = 0; i < segments_[segment].entries.size(); ++i) {
        texts.push_back(segments_[segment].entries[i].rebuilt);
    }
    return texts;
}

const std::string& TransactionDecoder::rebuild_ref(std::size_t segment, std::size_t index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    return rebuild_at(segment, index, 0, nullptr);
}

std::string TransactionDecoder::rebuild(std::size_t segment, std::size_t index) {
    return rebuild_ref(segment, index);
}

struct TransactionDecoder::DecodedValue {
    enum class Kind : std::uint8_t { Null, EmptyString, Bool, Int64, UInt64, String, Json, Struct, List, Reference };

    Kind                           kind       = Kind::Null;
    bool                           bool_val   = false;
    std::int64_t                   int_val    = 0;
    std::uint64_t                  uint_val   = 0;
    std::string                    str_val;
    neograph::json                 json_val;
    std::size_t                    extra_depth = 0;
    std::unique_ptr<DecodedObject> struct_val;
    std::vector<DecodedValue>      list_val;
    const TypeNode*                ref_type   = nullptr;
    std::size_t                    ref_offset = 0;
    std::size_t                    ref_size   = 0;
};

struct TransactionDecoder::DecodedObject {
    enum class MemberKind : std::uint8_t { EnvelopeFormat, EnvelopeVersion, EnvelopeSelfId, Value };
    struct Member {
        std::string_view name;
        MemberKind       kind     = MemberKind::Value;
        Presence         presence = Presence::Required;
        DecodedValue     value;
    };

    std::vector<Member> members;
};

struct TransactionDecoder::DecodedEntry {
    const FormatEntry*         fmt           = nullptr;
    const FieldTable*          table         = nullptr;
    std::uint64_t              table_version = 0;
    std::optional<std::string> own_id_str;
    DecodedObject              root;
};

TransactionDecoder::DecodedObject TransactionDecoder::parse_entry_object(CborReader& reader,
                                                                           std::span<const FieldDecl> fields,
                                                                           bool is_table, std::size_t rel_depth,
                                                                           const JsonBlobDecodeContext& blob_ctx) {
    if (!is_table && reader.peek_head().major != 4) {
        fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR array for Struct");
    }
    if (rel_depth + 1 > limits_.max_depth) {
        fail(RecordV3ErrorCode::DepthExceeded, "tuple or struct nesting exceeds max_depth");
    }

    std::size_t expected_count = 0;
    for (const FieldDecl& f : fields) {
        if (is_table && is_envelope_kind(type_of(*data_, f).kind)) {
            continue;
        }
        ++expected_count;
    }

    const std::uint64_t actual_count = reader.read_array();
    if (actual_count != expected_count) {
        fail(RecordV3ErrorCode::TupleLengthMismatch, "tuple or struct length differs from declared field count");
    }

    std::vector<std::optional<DecodedObject::Member>> slots(fields.size());
    std::vector<bool>                                 item_is_none(fields.size(), false);

    for (std::size_t i = 0; i < fields.size(); ++i) {
        const FieldDecl& f = fields[i];
        const TypeNode&  t = type_of(*data_, f);

        if (is_table && is_envelope_kind(t.kind)) {
            DecodedObject::MemberKind mk = DecodedObject::MemberKind::EnvelopeFormat;
            if (t.kind == FieldKind::Version) {
                mk = DecodedObject::MemberKind::EnvelopeVersion;
            } else if (t.kind == FieldKind::SelfId) {
                mk = DecodedObject::MemberKind::EnvelopeSelfId;
            }
            slots[i] = DecodedObject::Member{f.name, mk, f.presence, DecodedValue{}};
            continue;
        }

        const bool has_requires       = (f.requires_field != kNoIndex);
        const bool null_is_json_value = (!has_requires && f.presence == Presence::Required && t.kind == FieldKind::Json);

        if (!null_is_json_value && reader.next_is_null()) {
            reader.read_null();
            item_is_none[i] = true;
            if (!has_requires) {
                switch (f.presence) {
                    case Presence::Required:
                        fail(RecordV3ErrorCode::PresenceMismatch, "required field cannot be null");
                    case Presence::Nullable: {
                        DecodedValue v;
                        v.kind   = DecodedValue::Kind::Null;
                        slots[i] = DecodedObject::Member{f.name, DecodedObject::MemberKind::Value, f.presence,
                                                         std::move(v)};
                        break;
                    }
                    case Presence::AbsentUnlessSet:
                        break;
                    case Presence::EmptyMeansNone: {
                        DecodedValue v;
                        v.kind   = DecodedValue::Kind::EmptyString;
                        slots[i] = DecodedObject::Member{f.name, DecodedObject::MemberKind::Value, f.presence,
                                                         std::move(v)};
                        break;
                    }
                }
            }
            continue;
        }

        DecodedValue decoded = parse_entry_value(reader, t, f.name, rel_depth + 1, blob_ctx);
        if (f.presence == Presence::EmptyMeansNone && decoded.kind == DecodedValue::Kind::String &&
            decoded.str_val.empty()) {
            fail(RecordV3ErrorCode::PresenceMismatch, "empty-means-none field encoded as empty string instead of null");
        }
        slots[i] = DecodedObject::Member{f.name, DecodedObject::MemberKind::Value, f.presence, std::move(decoded)};
    }

    for (std::size_t i = 0; i < fields.size(); ++i) {
        const FieldDecl& f = fields[i];
        if (f.requires_field == kNoIndex) {
            continue;
        }
        const bool sib_present = slots[f.requires_field].has_value();
        if (!sib_present) {
            if (!item_is_none[i]) {
                fail(RecordV3ErrorCode::PresenceMismatch, "field is present when requires_field sibling is absent");
            }
        } else if (item_is_none[i]) {
            switch (f.presence) {
                case Presence::Required:
                case Presence::AbsentUnlessSet:
                    fail(RecordV3ErrorCode::PresenceMismatch, "required field is none when sibling is present");
                case Presence::Nullable: {
                    DecodedValue v;
                    v.kind   = DecodedValue::Kind::Null;
                    slots[i] = DecodedObject::Member{f.name, DecodedObject::MemberKind::Value, f.presence,
                                                     std::move(v)};
                    break;
                }
                case Presence::EmptyMeansNone: {
                    DecodedValue v;
                    v.kind   = DecodedValue::Kind::EmptyString;
                    slots[i] = DecodedObject::Member{f.name, DecodedObject::MemberKind::Value, f.presence,
                                                     std::move(v)};
                    break;
                }
            }
        }
    }

    DecodedObject obj;
    obj.members.reserve(fields.size());
    for (std::optional<DecodedObject::Member>& slot : slots) {
        if (slot.has_value()) {
            obj.members.push_back(std::move(*slot));
        }
    }
    return obj;
}

TransactionDecoder::DecodedValue TransactionDecoder::parse_entry_value(CborReader& reader, const TypeNode& type,
                                                                         std::string_view field_name,
                                                                         std::size_t rel_depth,
                                                                         const JsonBlobDecodeContext& blob_ctx) {
    DecodedValue val;
    switch (type.kind) {
        case FieldKind::Bool: {
            const CborHead h = reader.peek_head();
            if (h.major != 7 || (h.info != 20 && h.info != 21)) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR bool");
            }
            val.kind     = DecodedValue::Kind::Bool;
            val.bool_val = reader.read_bool();
            return val;
        }
        case FieldKind::Text: {
            const CborHead h = reader.peek_head();
            if (h.major != 3) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR text for Text field");
            }
            const std::string_view s = reader.read_text();
            try {
                neograph::detail::validate_utf8(s);
            } catch (...) {
                fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in Text field");
            }
            val.kind    = DecodedValue::Kind::String;
            val.str_val = std::string(s);
            return val;
        }
        case FieldKind::Token: {
            const CborHead h = reader.peek_head();
            if (h.major != 3) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR text for Token field");
            }
            const std::string_view s = reader.read_text();
            try {
                neograph::detail::validate_utf8(s);
            } catch (...) {
                fail(RecordV3ErrorCode::BadUtf8, "invalid UTF-8 in Token field");
            }
            try {
                neograph::detail::validate_token(s, field_name);
            } catch (...) {
                fail(RecordV3ErrorCode::BadToken, "invalid token in Token field");
            }
            val.kind    = DecodedValue::Kind::String;
            val.str_val = std::string(s);
            return val;
        }
        case FieldKind::Digest:
        case FieldKind::Link: {
            const CborHead h = reader.peek_head();
            if (h.major != 2) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR bytes for Digest/Link field");
            }
            const std::string_view raw = reader.read_bytes();
            if (raw.size() != kOwnIdBytes) {
                fail(RecordV3ErrorCode::BadDigest, "Digest/Link bytes length is not kOwnIdBytes");
            }
            val.kind    = DecodedValue::Kind::String;
            val.str_val = own_id_text(raw);
            return val;
        }
        case FieldKind::UInt: {
            const CborHead h = reader.peek_head();
            if (h.major == 1) {
                (void)reader.read_head();
                fail(RecordV3ErrorCode::IntegerOutOfRange, "negative CBOR integer in UInt field");
            }
            if (h.major != 0) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR uint for UInt field");
            }
            const std::uint64_t u = reader.read_uint();
            if (type.int_bits == 32 && u > std::numeric_limits<std::uint32_t>::max()) {
                fail(RecordV3ErrorCode::IntegerOutOfRange, "CBOR uint exceeds uint32");
            }
            val.kind     = DecodedValue::Kind::UInt64;
            val.uint_val = u;
            return val;
        }
        case FieldKind::Int: {
            const CborHead h = reader.peek_head();
            if (h.major != 0 && h.major != 1) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR integer for Int field");
            }
            const std::int64_t s = reader.read_int();
            if (type.int_bits == 32 &&
                (s < static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::min()) ||
                 s > static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()))) {
                fail(RecordV3ErrorCode::IntegerOutOfRange, "CBOR integer exceeds int32");
            }
            if (h.major == 0) {
                val.kind     = DecodedValue::Kind::UInt64;
                val.uint_val = static_cast<std::uint64_t>(s);
                return val;
            }
            val.kind    = DecodedValue::Kind::Int64;
            val.int_val = s;
            return val;
        }
        case FieldKind::Struct: {
            const StructDecl& st = struct_of(*data_, type);
            val.kind             = DecodedValue::Kind::Struct;
            val.struct_val       = std::make_unique<DecodedObject>(
                parse_entry_object(reader, fields_of(*data_, st), false, rel_depth, blob_ctx));
            return val;
        }
        case FieldKind::List: {
            const CborHead h = reader.peek_head();
            if (h.major != 4) {
                fail(RecordV3ErrorCode::TypeMismatch, "expected CBOR array for List field");
            }
            if (rel_depth + 1 > limits_.max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "List nesting exceeds max_depth");
            }
            const TypeNode&     elem_type = element_of(*data_, type);
            const std::uint64_t count     = reader.read_array();
            val.kind                      = DecodedValue::Kind::List;
            val.list_val.reserve(static_cast<std::size_t>(count));
            for (std::uint64_t i = 0; i < count; ++i) {
                if (elem_type.kind != FieldKind::Json && reader.next_is_null()) {
                    fail(RecordV3ErrorCode::TypeMismatch, "null element in non-Json List");
                }
                val.list_val.push_back(parse_entry_value(reader, elem_type, field_name, rel_depth + 1, blob_ctx));
            }
            return val;
        }
        case FieldKind::Json: {
            const std::size_t rem_depth = (rel_depth <= limits_.max_depth) ? (limits_.max_depth - rel_depth) : 0;
            neograph::json    decoded   = decode_json_slot_value(reader, rem_depth, blob_ctx);
            val.extra_depth             = json_container_depth(JsonTree::root(decoded));
            val.kind                    = DecodedValue::Kind::Json;
            val.json_val                = std::move(decoded);
            return val;
        }
        case FieldKind::Embedded:
        case FieldKind::EmbeddedText: {
            const std::size_t start = reader.offset();
            const CborHead    h     = reader.peek_head();
            if (h.major == 2) {
                const std::string_view ref_id = reader.read_bytes();
                if (ref_id.size() != kOwnIdBytes) {
                    fail(RecordV3ErrorCode::BadReference, "own-stream reference bytes must have length kOwnIdBytes");
                }
            } else if (h.major == 4) {
                const std::uint64_t arr_len = reader.read_array();
                if (arr_len != 3) {
                    fail(RecordV3ErrorCode::BadReference, "tagged reference array must have 3 elements");
                }
                if (reader.peek_head().major != 0) {
                    fail(RecordV3ErrorCode::BadReference, "tagged reference stream kind code must be uint");
                }
                const std::uint64_t sk_code_u64 = reader.read_uint();
                if (reader.peek_head().major != 0) {
                    fail(RecordV3ErrorCode::BadReference, "tagged reference sequence must be uint");
                }
                const std::uint64_t tag_seq = reader.read_uint();
                if (reader.peek_head().major != 2) {
                    fail(RecordV3ErrorCode::BadReference, "tagged reference own_id must be bytes");
                }
                const std::string_view ref_id = reader.read_bytes();
                if (ref_id.size() != kOwnIdBytes) {
                    fail(RecordV3ErrorCode::BadReference, "tagged reference own_id must have length kOwnIdBytes");
                }
                if (sk_code_u64 > std::numeric_limits<std::uint32_t>::max()) {
                    fail(RecordV3ErrorCode::BadReference, "unknown stream kind code in reference");
                }
                const auto* sk = find_stream_kind_code(*data_, static_cast<std::uint32_t>(sk_code_u64));
                if (sk == nullptr || tag_seq == 0) {
                    fail(RecordV3ErrorCode::BadReference, "invalid stream kind code or sequence in reference");
                }
            } else {
                fail(RecordV3ErrorCode::BadReference, "invalid CBOR item in reference slot");
            }
            val.kind       = DecodedValue::Kind::Reference;
            val.ref_type   = &type;
            val.ref_offset = start;
            val.ref_size   = reader.offset() - start;
            return val;
        }
        case FieldKind::Format:
        case FieldKind::Version:
        case FieldKind::SelfId:
            break;
    }
    fail(RecordV3ErrorCode::TypeMismatch, "unexpected field kind");
}

const TransactionDecoder::DecodedEntry& TransactionDecoder::ensure_decoded_entry(std::size_t segment,
                                                                                 std::size_t index) {
    if (segment >= segments_.size() || index >= segments_[segment].entries.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment or entry index out of range");
    }
    EntryState& state = segments_[segment].entries[index];
    if (state.decoded != nullptr) {
        return *state.decoded;
    }

    const SegmentEntry& entry = state.entry;
    if (entry.format_code > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownFormat, "format_code exceeds uint32");
    }
    const auto* fmt = find_format_code(*data_, static_cast<std::uint32_t>(entry.format_code));
    if (fmt == nullptr) {
        fail(RecordV3ErrorCode::UnknownFormat, "unregistered format_code");
    }
    // A record of a stream belongs in a segment of that stream; only a reference-only record is restated in another.
    if (!fmt->reference_only && fmt->owning_stream != segments_[segment].scope.kind) {
        fail(RecordV3ErrorCode::WrongStream, "record format owning_stream differs from segment scope kind");
    }
    if (entry.storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
        fail(RecordV3ErrorCode::UnknownTable, "storage_schema_version exceeds uint32");
    }
    const auto* table = find_table(*data_, fmt->code, static_cast<std::uint32_t>(entry.storage_schema_version));
    if (table == nullptr) {
        fail(RecordV3ErrorCode::UnknownTable, "no field table for format_code and storage_schema_version");
    }

    const auto fields = fields_of(*data_, *table);
    const bool has_self_id = std::any_of(fields.begin(), fields.end(), [&](const FieldDecl& f) {
        return type_of(*data_, f).kind == FieldKind::SelfId;
    });
    std::optional<std::string> own_id_str;
    if (has_self_id) {
        if (!entry.own_id.has_value()) {
            fail(RecordV3ErrorCode::BadOwnId, "table has SelfId field, but entry has no own_id");
        }
        own_id_str = own_id_text(*entry.own_id);
    } else if (entry.own_id.has_value()) {
        fail(RecordV3ErrorCode::BadOwnId, "table has no SelfId field, but entry carries own_id");
    }

    note_entry_decode();
    CborReader    reader(entry.tuple);
    DecodedObject root = parse_entry_object(reader, fields, true, 0, blob_decode_context(segment));
    if (!reader.at_end()) {
        fail(RecordV3ErrorCode::TrailingBytes, "trailing bytes after tuple");
    }

    state.decoded = std::make_shared<const DecodedEntry>(
        DecodedEntry{fmt, table, entry.storage_schema_version, std::move(own_id_str), std::move(root)});
    return *state.decoded;
}

const std::string& TransactionDecoder::rebuild_at(std::size_t segment, std::size_t index, std::size_t depth,
                                                  std::size_t* max_reached_depth) {
    if (segment >= segments_.size() || index >= segments_[segment].entries.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment or entry index out of range");
    }
    auto&       seg   = segments_[segment];
    EntryState& state = seg.entries[index];
    if (state.rebuild_state == RebuildState::Built) {
        if (depth + state.rebuilt_depth > limits_.max_depth) {
            fail(RecordV3ErrorCode::DepthExceeded, "referenced entry exceeds max_depth");
        }
        if (max_reached_depth != nullptr) {
            *max_reached_depth = std::max(*max_reached_depth, depth + state.rebuilt_depth);
        }
        return state.rebuilt;
    }
    if (state.rebuild_state == RebuildState::InProgress) {
        fail(RecordV3ErrorCode::ReferenceCycle, "reference cycle while rebuilding entry");
    }

    const DecodedEntry& doc = ensure_decoded_entry(segment, index);

    state.rebuild_state = RebuildState::InProgress;
    struct StateGuard {
        RebuildState& state;
        bool          committed = false;
        ~StateGuard() {
            if (!committed) {
                state = RebuildState::Unbuilt;
            }
        }
    } guard{state.rebuild_state};

    // The peers this entry's tags name are collected here and marked named only when the entry is rebuilt: an entry that
    // fails, or a reference resolved outside a rebuild, names none. A rebuild of another entry that this one reaches
    // collects into a frame of its own.
    std::vector<std::size_t> named;
    struct FrameGuard {
        std::vector<std::size_t>*& slot;
        std::vector<std::size_t>*  outer;
        ~FrameGuard() { slot = outer; }
    } frame{named_, named_};
    named_ = &named;

    std::vector<std::pair<std::size_t, std::size_t>> children;
    struct ChildrenFrameGuard {
        std::vector<std::pair<std::size_t, std::size_t>>*& slot;
        std::vector<std::pair<std::size_t, std::size_t>>*  outer;
        ~ChildrenFrameGuard() { slot = outer; }
    } children_frame{rebuilt_children_, rebuilt_children_};
    rebuilt_children_ = &children;

    std::size_t    local_max_depth = depth;
    neograph::json obj = evaluate_decoded_object(doc.root, state.entry.tuple, doc.fmt, doc.table_version, segment,
                                                 index, doc.own_id_str, depth, DecodeMode::Expanded, &local_max_depth);

    std::string text = canonical_bytes_checked(obj);
    for (const std::size_t position : named) {
        seg.peer_named[position] = true;
    }
    state.rebuilt          = std::move(text);
    // The value is held beside its text while what the decoder holds stays within its bound. A value that would pass it
    // is not held: the entry's own-id check and the records that embed it then parse its text, which gives the same
    // value (the text is the value's canonical bytes).
    const std::size_t value_bytes = document_bytes(obj);
    if (value_bytes <= value_memo_bound_ - value_memo_bytes_) {
        value_memo_bytes_  += value_bytes;
        state.rebuilt_value = std::move(obj);
        state.value_held    = true;
    } else {
        ++value_memo_fallbacks_;
    }
    state.rebuilt_children = std::move(children);
    state.rebuilt_depth    = (local_max_depth >= depth) ? (local_max_depth - depth) : 0;
    if (max_reached_depth != nullptr) {
        *max_reached_depth = std::max(*max_reached_depth, local_max_depth);
    }
    state.rebuild_state = RebuildState::Built;
    guard.committed     = true;
    return state.rebuilt;
}

std::optional<std::string> TransactionDecoder::rebuild_without_tags(std::size_t segment, std::size_t index) {
    bool  met = false;
    bool* const outer = tag_met_;
    struct Restore {
        bool*& slot;
        bool*  outer;
        ~Restore() { slot = outer; }
    } restore{tag_met_, outer};
    tag_met_ = &met;
    try {
        std::string text = rebuild(segment, index);
        if (met) {
            return std::nullopt;
        }
        return text;
    } catch (const RecordV3Error&) {
        if (met) {
            return std::nullopt;
        }
        throw;
    }
}

void TransactionDecoder::verify_rebuilt_subtree(std::size_t segment, std::size_t index) {
    EntryState& state = segments_[segment].entries[index];
    if (state.rebuilt_verified) {
        return;
    }
    const SegmentEntry& e        = state.entry;
    const std::uint32_t fmt_code = narrow_format_code(e.format_code);
    const FieldTable* const table =
        (e.storage_schema_version <= std::numeric_limits<std::uint32_t>::max())
            ? find_table(*data_, fmt_code, static_cast<std::uint32_t>(e.storage_schema_version))
            : nullptr;
    if (table != nullptr && table->rule == HashRule::Shallow) {
        verify_entry(segment, index);
    } else {
        if (state.value_held) {
            verify_own_id_of_rebuilt_value(*data_, state.rebuilt_value, e);
        } else {
            verify_own_id(*data_, state.rebuilt, e);
        }
        const auto children = state.rebuilt_children;
        for (const auto& [child_seg, child_idx] : children) {
            verify_rebuilt_subtree(child_seg, child_idx);
        }
    }
    segments_[segment].entries[index].rebuilt_verified = true;
}

const std::string& TransactionDecoder::rebuild_and_verify_ref(std::size_t segment, std::size_t index) {
    const std::string& text = rebuild_ref(segment, index);
    verify_rebuilt_subtree(segment, index);
    return text;
}

std::string TransactionDecoder::rebuild_and_verify(std::size_t segment, std::size_t index) {
    return rebuild_and_verify_ref(segment, index);
}

void TransactionDecoder::verify_entry(std::size_t segment, std::size_t index) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    (void)verify_and_digest_entry(segment, index, false);
}

void TransactionDecoder::store_expanded_direct_text(EntryState& state, const DirectExpansion& expanded) {
    if (expanded.oversized || expanded.bytes > neograph::detail::MAX_JSON_BYTES ||
        expanded.height == 0 || expanded.height > neograph::detail::MAX_JSON_DEPTH) {
        state.direct_text_oversized = true;
        state.direct_text.clear();
        state.direct_json_bytes  = 0;
        state.direct_json_height = 0;
        return;
    }
    state.direct_text            = canonical_bytes_checked(expanded.value);
    state.direct_container_depth = json_container_depth(JsonTree::root(expanded.value));
    state.direct_depth          = state.verified_depth;
    state.direct_text_oversized = false;
    state.direct_json_bytes     = expanded.bytes;
    state.direct_json_height    = expanded.height;
}

std::string TransactionDecoder::verify_and_digest_entry(std::size_t segment, std::size_t index,
                                                        bool need_content_digest, std::size_t depth,
                                                        std::size_t* max_reached_depth, bool collect_direct) {
    if (segment >= segments_.size() || index >= segments_[segment].entries.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment or entry index out of range");
    }
    EntryState& state = segments_[segment].entries[index];
    if (collect_direct && tag_met_ != nullptr && state.direct_state == DirectState::ReachesTag) {
        *tag_met_ = true;
        fail(RecordV3ErrorCode::MissingReference, "tagged reference met while checking visible entry");
    }

    const EntryVerifyState was_state = state.verify_state;
    if (was_state == EntryVerifyState::Checking) {
        fail(RecordV3ErrorCode::ReferenceCycle, "reference cycle while verifying entry");
    }

    const DecodedEntry& doc = ensure_decoded_entry(segment, index);
    if (was_state == EntryVerifyState::Verified) {
        if (depth + state.verified_depth > limits_.max_depth) {
            fail(RecordV3ErrorCode::DepthExceeded, "verified entry exceeds max_depth");
        }
        if (max_reached_depth != nullptr) {
            *max_reached_depth = std::max(*max_reached_depth, depth + state.verified_depth);
        }
        const bool have_direct = (!collect_direct || state.direct_state == DirectState::Built);
        const bool have_digest =
            !need_content_digest || doc.table->self_id == SelfIdInHash::NoOwnId ||
            (doc.fmt->content_domain.empty() && doc.table->omitted_count > 0) ||
            !state.content_digest.empty();
        if (have_direct && have_digest) {
            if (!need_content_digest || doc.table->self_id == SelfIdInHash::NoOwnId) {
                return {};
            }
            return state.content_digest;
        }
    }

    const bool was_tag_met = (tag_met_ != nullptr) ? *tag_met_ : false;
    state.verify_state     = EntryVerifyState::Checking;
    struct VerifyStateGuard {
        EntryVerifyState& slot;
        EntryVerifyState  previous;
        DirectState&      direct_slot;
        bool              mark_tag;
        const bool*       tag_met;
        bool              was_tag_met;
        bool              committed = false;
        ~VerifyStateGuard() {
            if (!committed) {
                slot = previous;
                if (mark_tag && tag_met != nullptr && !was_tag_met && *tag_met) {
                    direct_slot = DirectState::ReachesTag;
                }
            }
        }
    } state_guard{state.verify_state, was_state, state.direct_state, collect_direct, tag_met_, was_tag_met};

    // Never mutate an outer rebuild's named_ peer list while verifying references.
    struct NamedFrameGuard {
        std::vector<std::size_t>*& slot;
        std::vector<std::size_t>*  outer;
        ~NamedFrameGuard() { slot = outer; }
    } named_guard{named_, named_};
    named_ = nullptr;

    std::optional<std::string> self_in_hash;
    if (doc.table->self_id == SelfIdInHash::EmptyString) {
        self_in_hash = std::string();
    }

    const DecodeMode mode =
        (doc.table->rule == HashRule::Shallow) ? DecodeMode::ShallowPreimage : DecodeMode::ExpandedDirect;
    DirectExpansion  expanded;
    DirectExpansion* expanded_ptr =
        (collect_direct && doc.table->rule == HashRule::Shallow && state.direct_state != DirectState::Built)
            ? &expanded
            : nullptr;
    std::size_t    local_max_depth = depth;
    neograph::json obj = evaluate_decoded_object(
        doc.root, state.entry.tuple, doc.fmt, doc.table_version, segment, index, self_in_hash, depth, mode,
        &local_max_depth, expanded_ptr, doc.own_id_str, collect_direct);

    state.verified_depth = (local_max_depth >= depth) ? (local_max_depth - depth) : 0;
    if (max_reached_depth != nullptr) {
        *max_reached_depth = std::max(*max_reached_depth, local_max_depth);
    }

    bool built_direct_now = false;
    if (doc.table->rule != HashRule::Shallow && state.direct_state != DirectState::Built) {
        const JsonNode obj_mut_root = JsonTree::mutable_root(obj);
        if (doc.own_id_str.has_value()) {
            JsonTree::put_string(obj, obj_mut_root, doc.fmt->self_member, *doc.own_id_str);
        }
        state.direct_text            = canonical_bytes_checked(obj);
        const JsonNode obj_root      = JsonTree::root(obj);
        state.direct_container_depth = json_container_depth(obj_root);
        const JsonValueMeasure m     = measure_json_value_limits(obj_root, 1, neograph::detail::MAX_JSON_BYTES);
        state.direct_depth          = state.verified_depth;
        state.direct_text_oversized = false;
        state.direct_json_bytes     = m.bytes;
        state.direct_json_height    = m.height;
        built_direct_now            = true;
        apply_self_id_in_hash(*doc.fmt, *doc.table, obj, obj_mut_root);
    } else if (collect_direct && doc.table->rule == HashRule::Shallow && state.direct_state != DirectState::Built) {
        store_expanded_direct_text(state, expanded);
        built_direct_now = true;
    }

    if (doc.table->self_id != SelfIdInHash::NoOwnId) {
        if (!doc.fmt->content_domain.empty()) {
            if (state.content_digest.empty()) {
                const std::string content_bytes = canonical_bytes_checked(obj);
                state.content_digest =
                    neograph::program::detail::sha256_identity(doc.fmt->preamble, doc.fmt->content_domain,
                                                               content_bytes);
            }
            if (was_state != EntryVerifyState::Verified) {
                const JsonNode raw = JsonTree::mutable_root(obj);
                for (const std::string_view member : omitted_of(*data_, *doc.table)) {
                    (void)JsonTree::erase_member(raw, member);
                }
                const std::string id_bytes = canonical_bytes_checked(obj);
                const std::string computed_id =
                    neograph::program::detail::sha256_identity(doc.fmt->preamble, doc.table->domain, id_bytes);
                if (computed_id != *doc.own_id_str) {
                    fail(RecordV3ErrorCode::IdMismatch, "entry own_id differs from tuple content");
                }
            }
        } else if (was_state != EntryVerifyState::Verified ||
                   (doc.table->omitted_count == 0 && state.content_digest.empty())) {
            const JsonNode raw = JsonTree::mutable_root(obj);
            for (const std::string_view member : omitted_of(*data_, *doc.table)) {
                (void)JsonTree::erase_member(raw, member);
            }
            const std::string id_bytes = canonical_bytes_checked(obj);
            const std::string computed_id =
                neograph::program::detail::sha256_identity(doc.fmt->preamble, doc.table->domain, id_bytes);
            if (was_state != EntryVerifyState::Verified && computed_id != *doc.own_id_str) {
                fail(RecordV3ErrorCode::IdMismatch, "entry own_id differs from tuple content");
            }
            if (doc.table->omitted_count == 0 && state.content_digest.empty()) {
                state.content_digest = computed_id;
            }
        }
    }

    if (built_direct_now) {
        state.direct_state = DirectState::Built;
    }
    state.verify_state    = EntryVerifyState::Verified;
    state_guard.committed = true;
    if (!need_content_digest || doc.table->self_id == SelfIdInHash::NoOwnId) {
        return {};
    }
    return state.content_digest;
}

neograph::json TransactionDecoder::decode_entry_object_direct(std::size_t segment, std::size_t index,
                                                                std::size_t depth, std::size_t* max_reached_depth) {
    if (segment >= segments_.size() || index >= segments_[segment].entries.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment or entry index out of range");
    }
    EntryState& state = segments_[segment].entries[index];
    if (tag_met_ != nullptr && state.direct_state == DirectState::ReachesTag) {
        *tag_met_ = true;
        fail(RecordV3ErrorCode::MissingReference, "tagged reference met while checking visible entry");
    }
    if (state.direct_state == DirectState::InProgress) {
        fail(RecordV3ErrorCode::ReferenceCycle, "reference cycle while decoding entry");
    }
    if (state.direct_state == DirectState::Built) {
        if (depth + state.direct_depth > limits_.max_depth) {
            fail(RecordV3ErrorCode::DepthExceeded, "referenced entry exceeds max_depth");
        }
        if (max_reached_depth != nullptr) {
            *max_reached_depth = std::max(*max_reached_depth, depth + state.direct_depth);
        }
        if (state.direct_text_oversized) {
            fail(RecordV3ErrorCode::BadRecordText, "embedded record exceeds maximum canonical JSON size");
        }
        return neograph::program::detail::parse_vouched_json_v3_layer(state.direct_text);
    }
    if (state.rebuild_state == RebuildState::InProgress) {
        fail(RecordV3ErrorCode::ReferenceCycle, "reference cycle while decoding entry");
    }

    const DecodedEntry& doc = ensure_decoded_entry(segment, index);

    const bool         was_tag_met = (tag_met_ != nullptr) ? *tag_met_ : false;
    const RebuildState prev_state  = state.rebuild_state;
    const DirectState  prev_direct = state.direct_state;
    state.rebuild_state            = RebuildState::InProgress;
    state.direct_state             = DirectState::InProgress;
    struct StateRestore {
        RebuildState& slot;
        RebuildState  previous;
        DirectState&  direct_slot;
        DirectState   direct_prev;
        const bool*   tag_met;
        bool          was_tag_met;
        bool          committed = false;
        ~StateRestore() {
            slot = previous;
            if (!committed) {
                if (tag_met != nullptr && !was_tag_met && *tag_met) {
                    direct_slot = DirectState::ReachesTag;
                } else {
                    direct_slot = direct_prev;
                }
            }
        }
    } restore{state.rebuild_state, prev_state, state.direct_state, prev_direct, tag_met_, was_tag_met};

    std::size_t    local_max_depth = depth;
    neograph::json obj = evaluate_decoded_object(
        doc.root, state.entry.tuple, doc.fmt, doc.table_version, segment, index, doc.own_id_str, depth,
        DecodeMode::ExpandedDirect, &local_max_depth);
    state.direct_text            = canonical_bytes_checked(obj);
    const JsonNode obj_root      = JsonTree::root(obj);
    state.direct_container_depth = json_container_depth(obj_root);
    const JsonValueMeasure m     = measure_json_value_limits(obj_root, 1, neograph::detail::MAX_JSON_BYTES);
    state.direct_depth          = (local_max_depth >= depth) ? (local_max_depth - depth) : 0;
    state.direct_text_oversized = false;
    state.direct_json_bytes     = m.bytes;
    state.direct_json_height    = m.height;
    state.direct_state          = DirectState::Built;
    restore.committed           = true;
    if (max_reached_depth != nullptr) {
        *max_reached_depth = std::max(*max_reached_depth, local_max_depth);
    }
    return obj;
}

CheckedRunPtr check_segment_visible_run(const SchemaData& data, const CheckedScope& scope,
                                        const std::vector<SegmentEntry>& entries, RecordLimits limits,
                                        CheckCounter* counter, CheckCounter* decode_counter,
                                        std::uint64_t container_version, SharedBlobResolver* blob_resolver,
                                        bool bypass_blob_cache) {
    if (!segment_has_shallow(data, entries)) {
        TransactionDecoder        decoder(limits, data);
        decoder.count_decodes(decode_counter);
        decoder.set_shared_blob_resolver(blob_resolver, bypass_blob_cache);
        const std::size_t         segment = decoder.add_segment(scope, entries, {}, container_version);
        std::vector<VisibleEntry> visible;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (entries[i].own_id.has_value()) {
                (void)narrow_format_code(entries[i].format_code);
            }
            auto v = visible_entry_of(scope.sequence, entries[i],
                                      [&] { return decoder.rebuild_without_tags(segment, i); });
            if (v.has_value()) {
                visible.push_back(std::move(*v));
            }
        }
        return CheckedRun::check(data, std::move(visible), counter);
    }

    check_segment_scope_uniqueness(data, scope, entries);
    TransactionDecoder decoder(limits, data);
    decoder.count_decodes(decode_counter);
    decoder.set_shared_blob_resolver(blob_resolver, bypass_blob_cache);
    const std::size_t  segment = decoder.add_segment(scope, entries, {}, container_version);

    std::vector<VisibleEntry> visible;
    visible.reserve(entries.size());
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (!entries[i].own_id.has_value()) {
            continue;
        }
        (void)narrow_format_code(entries[i].format_code);
        if (entries[i].format_code > std::numeric_limits<std::uint32_t>::max()) {
            fail(RecordV3ErrorCode::UnknownFormat, "format code exceeds uint32");
        }
        if (entries[i].storage_schema_version > std::numeric_limits<std::uint32_t>::max()) {
            fail(RecordV3ErrorCode::UnknownTable, "storage_schema_version exceeds uint32");
        }
        bool        met   = false;
        bool* const outer = decoder.tag_met_;
        struct RestoreTagMet {
            bool*& slot;
            bool*  outer;
            ~RestoreTagMet() { slot = outer; }
        } restore_tag{decoder.tag_met_, outer};
        decoder.tag_met_ = &met;
        try {
            const std::string cd = decoder.verify_and_digest_entry(segment, i, true, 0, nullptr, true);
            if (!met) {
                // A visible entry holds its text: an entry whose expansion is too large for a text refuses the segment.
                if (decoder.segments_[segment].entries[i].direct_text_oversized) {
                    fail(RecordV3ErrorCode::BadRecordText, "embedded record exceeds maximum canonical JSON size");
                }
                if (counter != nullptr) {
                    counter->fetch_add(1, std::memory_order_relaxed);
                }
                visible.push_back(VisibleEntry{
                    scope.sequence, static_cast<std::uint32_t>(entries[i].format_code),
                    static_cast<std::uint32_t>(entries[i].storage_schema_version), *entries[i].own_id,
                    decoder.segments_[segment].entries[i].direct_text, cd,
                    decoder.segments_[segment].entries[i].direct_container_depth});
            } else {
                decoder.segments_[segment].entries[i].direct_state = TransactionDecoder::DirectState::ReachesTag;
            }
        } catch (const RecordV3Error&) {
            if (!met) {
                throw;
            }
            decoder.segments_[segment].entries[i].direct_state = TransactionDecoder::DirectState::ReachesTag;
        }
    }
    const std::uint64_t max_sequence = max_sequence_of(visible);
    const std::size_t   byte_size    = checked_run_bytes(visible);
    return CheckedRunPtr(new CheckedRun(std::move(visible), max_sequence, byte_size));
}

const SegmentEntry& TransactionDecoder::entry(std::size_t segment, std::size_t index) const {
    if (segment >= segments_.size() || index >= segments_[segment].entries.size()) {
        fail(RecordV3ErrorCode::BadScope, "segment or entry index out of range");
    }
    return segments_[segment].entries[index].entry;
}

neograph::json TransactionDecoder::evaluate_decoded_object(
    const DecodedObject& parsed_obj, std::string_view tuple_bytes, const FormatEntry* table_format,
    std::uint64_t table_version, std::size_t segment, std::size_t index, const std::optional<std::string>& own_id_str,
    std::size_t depth, DecodeMode mode, std::size_t* max_reached_depth, DirectExpansion* expanded,
    const std::optional<std::string>& direct_own_id, bool collect_direct) {
    if (depth + 1 > limits_.max_depth) {
        fail(RecordV3ErrorCode::DepthExceeded, "tuple or struct nesting exceeds max_depth");
    }
    if (max_reached_depth != nullptr) {
        *max_reached_depth = std::max(*max_reached_depth, depth + 1);
    }

    neograph::json obj = neograph::json::object();
    neograph::json exp_obj;
    std::size_t    exp_obj_bytes  = kJsonBracesBytes;
    std::size_t    exp_obj_height = 1;
    std::size_t    exp_budget     = 0;
    bool           exp_first      = true;
    if (expanded != nullptr && !expanded->oversized) {
        exp_budget = expanded->budget_used;
        if (expanded->json_depth > neograph::detail::MAX_JSON_DEPTH ||
            !add_json_bytes_within_limit(exp_budget, kJsonBracesBytes, neograph::detail::MAX_JSON_BYTES)) {
            expanded->oversized = true;
        } else {
            exp_obj = neograph::json::object();
        }
    }
    const auto exp_member_header = [&](std::string_view k) -> std::optional<std::size_t> {
        const std::size_t sep = exp_first ? 0 : kJsonCommaBytes;
        const std::size_t rem = neograph::detail::MAX_JSON_BYTES - exp_budget;
        if (sep > rem || kJsonColonBytes > rem - sep) {
            expanded->oversized = true;
            return std::nullopt;
        }
        const auto kb = escaped_json_string_limit_bytes(k, rem - sep - kJsonColonBytes);
        if (!kb.has_value()) {
            expanded->oversized = true;
            return std::nullopt;
        }
        return sep + *kb + kJsonColonBytes;
    };
    const auto exp_add_value = [&](std::string_view k, std::size_t header_bytes, std::size_t val_bytes,
                                   std::size_t val_height, neograph::json val) {
        if (val_height == 0 || expanded->json_depth + val_height > neograph::detail::MAX_JSON_DEPTH ||
            header_bytes > neograph::detail::MAX_JSON_BYTES - exp_budget ||
            val_bytes > neograph::detail::MAX_JSON_BYTES - exp_budget - header_bytes) {
            expanded->oversized = true;
            return;
        }
        exp_obj_bytes           += header_bytes + val_bytes;
        exp_budget              += header_bytes + val_bytes;
        exp_obj_height           = std::max(exp_obj_height, 1 + val_height);
        exp_first                = false;
        exp_obj[std::string(k)]  = std::move(val);
    };
    const auto exp_add_scalar_string = [&](std::string_view k, std::string_view s) {
        const auto hb = exp_member_header(k);
        if (!hb.has_value()) {
            return;
        }
        const auto vb = escaped_json_string_limit_bytes(s, neograph::detail::MAX_JSON_BYTES - (exp_budget + *hb));
        if (!vb.has_value()) {
            expanded->oversized = true;
            return;
        }
        exp_add_value(k, *hb, *vb, 1, neograph::json(s));
    };
    const auto exp_add_null = [&](std::string_view k) {
        const auto hb = exp_member_header(k);
        if (!hb.has_value()) {
            return;
        }
        if (kJsonNullBytes > neograph::detail::MAX_JSON_BYTES - (exp_budget + *hb)) {
            expanded->oversized = true;
            return;
        }
        exp_add_value(k, *hb, kJsonNullBytes, 1, neograph::json(nullptr));
    };
    const auto exp_add_uint = [&](std::string_view k, unsigned long long v) {
        const auto hb = exp_member_header(k);
        if (!hb.has_value()) {
            return;
        }
        if (kJsonNumberBudgetBytes > neograph::detail::MAX_JSON_BYTES - (exp_budget + *hb)) {
            expanded->oversized = true;
            return;
        }
        exp_add_value(k, *hb, kJsonNumberBudgetBytes, 1, neograph::json(v));
    };

    for (const DecodedObject::Member& m : parsed_obj.members) {
        const std::string key(m.name);
        switch (m.kind) {
            case DecodedObject::MemberKind::EnvelopeFormat:
                obj[key] = std::string_view(table_format->format);
                if (expanded != nullptr && !expanded->oversized) {
                    exp_add_scalar_string(m.name, table_format->format);
                }
                continue;
            case DecodedObject::MemberKind::EnvelopeVersion:
                obj[key] = neograph::json(static_cast<unsigned long long>(table_version));
                if (expanded != nullptr && !expanded->oversized) {
                    exp_add_uint(m.name, static_cast<unsigned long long>(table_version));
                }
                continue;
            case DecodedObject::MemberKind::EnvelopeSelfId:
                if (own_id_str.has_value()) {
                    obj[key] = *own_id_str;
                }
                if (expanded != nullptr && !expanded->oversized && direct_own_id.has_value()) {
                    exp_add_scalar_string(m.name, *direct_own_id);
                }
                continue;
            case DecodedObject::MemberKind::Value:
                break;
        }

        if (m.value.kind == DecodedValue::Kind::Null) {
            obj[key] = neograph::json(nullptr);
            if (expanded != nullptr && !expanded->oversized) {
                exp_add_null(m.name);
            }
            continue;
        }
        if (m.value.kind == DecodedValue::Kind::EmptyString) {
            obj[key] = neograph::json("");
            if (expanded != nullptr && !expanded->oversized) {
                exp_add_scalar_string(m.name, "");
            }
            continue;
        }

        DirectExpansion            field_exp;
        DirectExpansion*           field_exp_ptr = nullptr;
        std::optional<std::size_t> header_bytes;
        if (expanded != nullptr && !expanded->oversized) {
            header_bytes = exp_member_header(m.name);
            if (header_bytes.has_value()) {
                if (expanded->json_depth + 1 > neograph::detail::MAX_JSON_DEPTH) {
                    expanded->oversized = true;
                } else {
                    field_exp.budget_used = exp_budget + *header_bytes;
                    field_exp.json_depth  = expanded->json_depth + 1;
                    field_exp_ptr         = &field_exp;
                }
            }
        }
        neograph::json decoded = evaluate_decoded_value(m.value, tuple_bytes, segment, index, depth + 1, mode,
                                                        max_reached_depth, field_exp_ptr, collect_direct);
        if (m.presence == Presence::EmptyMeansNone && decoded.is_string() && decoded.get<std::string_view>().empty()) {
            fail(RecordV3ErrorCode::PresenceMismatch, "empty-means-none field encoded as empty string instead of null");
        }
        obj[key] = std::move(decoded);
        if (field_exp_ptr != nullptr) {
            if (field_exp.oversized) {
                expanded->oversized = true;
            } else {
                exp_add_value(m.name, *header_bytes, field_exp.bytes, field_exp.height, std::move(field_exp.value));
            }
        }
    }

    if (expanded != nullptr && !expanded->oversized) {
        expanded->bytes  = exp_obj_bytes;
        expanded->height = exp_obj_height;
        expanded->value  = std::move(exp_obj);
    }
    return obj;
}

neograph::json TransactionDecoder::evaluate_decoded_value(
    const DecodedValue& parsed_val, std::string_view tuple_bytes, std::size_t segment, std::size_t index,
    std::size_t depth, DecodeMode mode, std::size_t* max_reached_depth, DirectExpansion* expanded,
    bool collect_direct) {
    const auto set_scalar_expansion = [&](std::size_t val_bytes, auto&& make_val) {
        if (expanded == nullptr || expanded->oversized) {
            return;
        }
        if (expanded->json_depth > neograph::detail::MAX_JSON_DEPTH ||
            val_bytes > neograph::detail::MAX_JSON_BYTES - expanded->budget_used) {
            expanded->oversized = true;
            return;
        }
        expanded->bytes  = val_bytes;
        expanded->height = 1;
        expanded->value  = make_val();
    };
    const auto set_string_expansion = [&](std::string_view sv) {
        if (expanded == nullptr || expanded->oversized) {
            return;
        }
        const auto sb = escaped_json_string_limit_bytes(sv, neograph::detail::MAX_JSON_BYTES - expanded->budget_used);
        if (expanded->json_depth > neograph::detail::MAX_JSON_DEPTH || !sb.has_value()) {
            expanded->oversized = true;
            return;
        }
        expanded->bytes  = *sb;
        expanded->height = 1;
        expanded->value  = neograph::json(sv);
    };
    const auto set_measured_expansion = [&](const neograph::json& decoded) {
        if (expanded == nullptr || expanded->oversized) {
            return;
        }
        const std::size_t rem_budget = neograph::detail::MAX_JSON_BYTES - expanded->budget_used;
        const JsonNode    root       = JsonTree::root(decoded);
        const JsonValueMeasure m     = measure_json_value_limits(root, expanded->json_depth, rem_budget);
        if (!m.fits) {
            expanded->oversized = true;
            return;
        }
        expanded->bytes  = m.bytes;
        expanded->height = m.height;
        expanded->value  = JsonTree::view(decoded, root);
    };
    switch (parsed_val.kind) {
        case DecodedValue::Kind::Bool:
            set_scalar_expansion(parsed_val.bool_val ? kJsonTrueBytes : kJsonFalseBytes,
                                 [&] { return neograph::json(parsed_val.bool_val); });
            return neograph::json(parsed_val.bool_val);
        case DecodedValue::Kind::String:
            set_string_expansion(parsed_val.str_val);
            return neograph::json(std::string_view(parsed_val.str_val));
        case DecodedValue::Kind::UInt64: {
            const auto ull = static_cast<unsigned long long>(parsed_val.uint_val);
            set_scalar_expansion(kJsonNumberBudgetBytes, [&] { return neograph::json(ull); });
            return neograph::json(ull);
        }
        case DecodedValue::Kind::Int64: {
            const auto ll = static_cast<long long>(parsed_val.int_val);
            set_scalar_expansion(kJsonNumberBudgetBytes, [&] { return neograph::json(ll); });
            return neograph::json(ll);
        }
        case DecodedValue::Kind::Struct:
            return evaluate_decoded_object(*parsed_val.struct_val, tuple_bytes, nullptr, 0, segment, index,
                                           std::nullopt, depth, mode, max_reached_depth, expanded, std::nullopt,
                                           collect_direct);
        case DecodedValue::Kind::List: {
            if (depth + 1 > limits_.max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "List nesting exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + 1);
            }
            neograph::json arr = neograph::json::array();
            neograph::json exp_arr;
            std::size_t    exp_arr_bytes  = kJsonBracketsBytes;
            std::size_t    exp_arr_height = 1;
            std::size_t    exp_budget     = 0;
            if (expanded != nullptr && !expanded->oversized) {
                exp_budget = expanded->budget_used;
                if (expanded->json_depth > neograph::detail::MAX_JSON_DEPTH ||
                    !add_json_bytes_within_limit(exp_budget, kJsonBracketsBytes, neograph::detail::MAX_JSON_BYTES)) {
                    expanded->oversized = true;
                } else {
                    exp_arr = neograph::json::array();
                }
            }
            for (std::size_t i = 0; i < parsed_val.list_val.size(); ++i) {
                const std::size_t sep_bytes = (i == 0) ? 0 : kJsonCommaBytes;
                DirectExpansion   elem_exp;
                DirectExpansion*  elem_exp_ptr = nullptr;
                if (expanded != nullptr && !expanded->oversized) {
                    if (!add_json_bytes_within_limit(exp_budget, sep_bytes, neograph::detail::MAX_JSON_BYTES) ||
                        expanded->json_depth + 1 > neograph::detail::MAX_JSON_DEPTH) {
                        expanded->oversized = true;
                    } else {
                        elem_exp.budget_used = exp_budget;
                        elem_exp.json_depth  = expanded->json_depth + 1;
                        elem_exp_ptr         = &elem_exp;
                    }
                }
                arr.push_back(evaluate_decoded_value(parsed_val.list_val[i], tuple_bytes, segment, index, depth + 1,
                                                     mode, max_reached_depth, elem_exp_ptr, collect_direct));
                if (elem_exp_ptr != nullptr) {
                    if (elem_exp.oversized || elem_exp.height == 0 ||
                        expanded->json_depth + elem_exp.height > neograph::detail::MAX_JSON_DEPTH ||
                        elem_exp.bytes > neograph::detail::MAX_JSON_BYTES - exp_budget) {
                        expanded->oversized = true;
                    } else {
                        exp_arr_bytes  += sep_bytes + elem_exp.bytes;
                        exp_budget     += elem_exp.bytes;
                        exp_arr_height  = std::max(exp_arr_height, 1 + elem_exp.height);
                        exp_arr.push_back(std::move(elem_exp.value));
                    }
                }
            }
            if (expanded != nullptr && !expanded->oversized) {
                expanded->bytes  = exp_arr_bytes;
                expanded->height = exp_arr_height;
                expanded->value  = std::move(exp_arr);
            }
            return arr;
        }
        case DecodedValue::Kind::Json: {
            if (depth + parsed_val.extra_depth > limits_.max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "CBOR JSON value exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + parsed_val.extra_depth);
            }
            neograph::json viewed =
                JsonTree::view(parsed_val.json_val, JsonTree::root(parsed_val.json_val));
            set_measured_expansion(viewed);
            return viewed;
        }
        case DecodedValue::Kind::Reference: {
            CborReader ref_reader(tuple_bytes.substr(parsed_val.ref_offset, parsed_val.ref_size));
            if (mode == DecodeMode::ShallowPreimage && parsed_val.ref_type->kind == FieldKind::Embedded) {
                std::optional<std::size_t> peer_position;
                const ResolvedReference winner = resolve_reference_at(
                    ref_reader, segment, index, *parsed_val.ref_type, peer_position,
                    DigestRequest::RequiredForShallow, depth, max_reached_depth, collect_direct);
                if (winner.content_digest.empty()) {
                    fail(RecordV3ErrorCode::BadScope, "shallow reference target has no content digest");
                }
                if (expanded != nullptr && !expanded->oversized) {
                    const std::size_t rem_budget = neograph::detail::MAX_JSON_BYTES - expanded->budget_used;
                    if (winner.in_transaction) {
                        const EntryState& wstate = segments_[winner.segment].entries[winner.index];
                        if (wstate.direct_state != DirectState::Built || wstate.direct_text_oversized ||
                            wstate.direct_json_height == 0 || expanded->json_depth > neograph::detail::MAX_JSON_DEPTH ||
                            (expanded->json_depth - 1) + wstate.direct_json_height > neograph::detail::MAX_JSON_DEPTH ||
                            wstate.direct_json_bytes > rem_budget) {
                            expanded->oversized = true;
                        } else {
                            expanded->bytes  = wstate.direct_json_bytes;
                            expanded->height = wstate.direct_json_height;
                            expanded->value  = neograph::program::detail::parse_vouched_json_v3_layer(wstate.direct_text);
                        }
                    } else if (winner.text.empty() || expanded->json_depth > neograph::detail::MAX_JSON_DEPTH ||
                               winner.text.size() > rem_budget) {
                        expanded->oversized = true;
                    } else {
                        neograph::json         parsed = neograph::program::detail::parse_vouched_json_v3_layer(winner.text);
                        const JsonValueMeasure m =
                            measure_json_value_limits(JsonTree::root(parsed), expanded->json_depth, rem_budget);
                        if (!m.fits) {
                            expanded->oversized = true;
                        } else {
                            expanded->bytes  = m.bytes;
                            expanded->height = m.height;
                            expanded->value  = std::move(parsed);
                        }
                    }
                }
                return neograph::json(winner.content_digest);
            }
            if (mode == DecodeMode::ExpandedDirect && parsed_val.ref_type->kind == FieldKind::Embedded) {
                std::optional<std::size_t> peer_position;
                const ResolvedReference winner = resolve_reference_at(
                    ref_reader, segment, index, *parsed_val.ref_type, peer_position, DigestRequest::VerifyOnly, depth,
                    max_reached_depth, collect_direct);
                if (winner.in_transaction) {
                    return decode_entry_object_direct(winner.segment, winner.index, depth, max_reached_depth);
                }
                neograph::json parsed;
                try {
                    parsed = neograph::program::detail::parse_json_strict_v3_layer(winner.text);
                } catch (...) {
                    fail(RecordV3ErrorCode::BadRecordText, "target text of Embedded reference is not strict JSON");
                }
                const std::size_t scope_depth = json_container_depth(JsonTree::root(parsed));
                if (depth + scope_depth > limits_.max_depth) {
                    fail(RecordV3ErrorCode::DepthExceeded, "scope reference exceeds max_depth");
                }
                if (max_reached_depth != nullptr) {
                    *max_reached_depth = std::max(*max_reached_depth, depth + scope_depth);
                }
                return parsed;
            }
            const DigestRequest ref_request =
                (mode != DecodeMode::Expanded) ? DigestRequest::VerifyOnly : DigestRequest::None;
            neograph::json decoded = decode_reference(ref_reader, segment, index, *parsed_val.ref_type, depth,
                                                      max_reached_depth, ref_request);
            set_measured_expansion(decoded);
            return decoded;
        }
        case DecodedValue::Kind::Null:
            return neograph::json(nullptr);
        case DecodedValue::Kind::EmptyString:
            return neograph::json("");
    }
    fail(RecordV3ErrorCode::TypeMismatch, "unexpected field kind");
}

std::string TransactionDecoder::visible_content_digest(std::size_t segment, const VisibleEntry& ve) {
    if (!ve.content_digest.empty()) {
        return ve.content_digest;
    }
    const FormatEntry* const fmt   = find_format_code(*data_, ve.format_code);
    const FieldTable* const  table = find_table(*data_, ve.format_code, ve.storage_schema_version);
    if (fmt == nullptr || table == nullptr || !fmt->own_id || ve.own_id.empty()) {
        return {};
    }
    if (fmt->content_domain.empty() && table->omitted_count == 0) {
        return own_id_text(ve.own_id);
    }
    if (!fmt->content_domain.empty() && !ve.text.empty()) {
        std::string key;
        key.reserve(sizeof(std::uint32_t) + ve.own_id.size());
        const auto code = ve.format_code;
        key.append(reinterpret_cast<const char*>(&code), sizeof(code));
        key.append(ve.own_id);
        auto&      cache = segments_[segment].scope_content_digests;
        const auto found = cache.find(key);
        if (found != cache.end()) {
            return found->second;
        }
        std::string computed = compute_content_digest_from_text(*data_, ve.text);
        cache.emplace(std::move(key), computed);
        return computed;
    }
    return {};
}

/// The entries of one segment by own id: for each id, the indexes of the entries that carry it, in entry order.
struct TransactionDecoder::OwnIdLookup {
    std::unordered_map<std::string, std::vector<std::size_t>> by_id;
};

const TransactionDecoder::OwnIdLookup& TransactionDecoder::ensure_own_id_lookup(std::size_t segment) {
    SegmentState& seg = segments_[segment];
    if (seg.own_id_lookup == nullptr) {
        auto lookup = std::make_shared<OwnIdLookup>();
        lookup->by_id.reserve(seg.entries.size());
        for (std::size_t j = 0; j < seg.entries.size(); ++j) {
            const SegmentEntry& e = seg.entries[j].entry;
            if (e.own_id.has_value()) {
                lookup->by_id[*e.own_id].push_back(j);
            }
        }
        seg.own_id_lookup = std::move(lookup);
    }
    return *seg.own_id_lookup;
}

ResolvedReference TransactionDecoder::resolve_reference(CborReader& reader, std::size_t segment,
                                                       std::size_t index, const TypeNode& type) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::optional<std::size_t> peer_position;
    return resolve_reference_at(reader, segment, index, type, peer_position, DigestRequest::None);
}

ResolvedReference TransactionDecoder::resolve_verified_reference(CborReader& reader, std::size_t segment,
                                                                 std::size_t index, const TypeNode& type) {
    NEOGRAPH_V3_LAYER_WORK_SCOPE();
    std::optional<std::size_t> peer_position;
    return resolve_reference_at(reader, segment, index, type, peer_position, DigestRequest::Optional);
}

ResolvedReference TransactionDecoder::resolve_reference_at(CborReader& reader, std::size_t segment, std::size_t index,
                                                           const TypeNode& type,
                                                           std::optional<std::size_t>& peer_position,
                                                           DigestRequest digest_request, std::size_t depth,
                                                           std::size_t* max_reached_depth, bool collect_direct) {
    const bool verify_target = (digest_request != DigestRequest::None);
    const bool want_digest =
        (digest_request == DigestRequest::Optional || digest_request == DigestRequest::RequiredForShallow);
    const auto check_shallow_target_has_digest = [&](std::uint64_t fmt_code, std::uint64_t ver) {
        if (digest_request != DigestRequest::RequiredForShallow) {
            return;
        }
        if (fmt_code > std::numeric_limits<std::uint32_t>::max() ||
            ver > std::numeric_limits<std::uint32_t>::max()) {
            return;
        }
        const FormatEntry* const fmt = find_format_code(*data_, static_cast<std::uint32_t>(fmt_code));
        const FieldTable* const  tbl =
            find_table(*data_, static_cast<std::uint32_t>(fmt_code), static_cast<std::uint32_t>(ver));
        if (fmt != nullptr && tbl != nullptr && fmt->content_domain.empty() && tbl->omitted_count > 0) {
            fail(RecordV3ErrorCode::WrongTargetFormat,
                 "shallow reference target format omits members without content_domain");
        }
    };
    const auto allowed = targets_of(*data_, type);
    const CborHead h = reader.peek_head();

    std::optional<ResolvedReference> winner;

    if (h.major == 2) {
        const std::string_view ref_id = reader.read_bytes();
        if (ref_id.size() != kOwnIdBytes) {
            fail(RecordV3ErrorCode::BadReference, "own-stream reference bytes must have length kOwnIdBytes");
        }
        bool saw_wrong_format = false;
        const auto& own_seg = segments_[segment];

        // Only the entries that carry this id are visited: the segment's lookup lists them in entry order.
        const OwnIdLookup& lookup = ensure_own_id_lookup(segment);
        const auto         named  = lookup.by_id.find(std::string(ref_id));
        if (named != lookup.by_id.end()) {
            const std::vector<std::size_t>& holders = named->second;
            for (std::size_t h_pos = 0; h_pos < holders.size(); ++h_pos) {
                const std::size_t j = holders[h_pos];
                if (j == index) {
                    continue;
                }
                const SegmentEntry& e = own_seg.entries[j].entry;
                if (!same_own_id(*e.own_id, ref_id)) {
                    continue;
                }
                const std::uint32_t entry_fmt = narrow_format_code(e.format_code);
                if (format_in_targets(entry_fmt, allowed)) {
                    for (std::size_t k_pos = h_pos + 1; k_pos < holders.size(); ++k_pos) {
                        const SegmentEntry& other     = own_seg.entries[holders[k_pos]].entry;
                        const std::uint32_t other_fmt = narrow_format_code(other.format_code);
                        if (other_fmt == entry_fmt && same_own_id(*other.own_id, ref_id)) {
                            fail(RecordV3ErrorCode::DuplicateEntry, "multiple own-stream entries share one own_id");
                        }
                    }
                    const auto conflicts_scope = [&](const VisibleEntry& ve) {
                        return ve.format_code == entry_fmt && ve.own_id == ref_id;
                    };
                    if (any_visible(own_seg.scope.frame_prefix, conflicts_scope) ||
                        any_visible(own_seg.scope.first_segment, conflicts_scope)) {
                        fail(RecordV3ErrorCode::DuplicateEntry, "segment and scope repeat one own_id");
                    }
                    std::string cd = verify_target
                                         ? verify_and_digest_entry(segment, j, want_digest, depth, max_reached_depth,
                                                                   collect_direct)
                                         : std::string{};
                    check_shallow_target_has_digest(e.format_code, e.storage_schema_version);
                    winner         = ResolvedReference{true, segment, j, {}, std::move(cd)};
                    break;
                }
                saw_wrong_format = true;
            }
        }
        const auto named_by_scope = [&](const VisibleEntry& ve) {
            if (ve.own_id == ref_id) {
                if (format_in_targets(ve.format_code, allowed)) {
                    check_shallow_target_has_digest(ve.format_code, ve.storage_schema_version);
                    if (verify_target) {
                        // A target of the scope is as deep as its text, counted from this reference like a target of the segment.
                        const std::size_t scope_depth = ve.json_depth;
                        if (depth + scope_depth > limits_.max_depth) {
                            fail(RecordV3ErrorCode::DepthExceeded, "scope reference exceeds max_depth");
                        }
                        if (max_reached_depth != nullptr) {
                            *max_reached_depth = std::max(*max_reached_depth, depth + scope_depth);
                        }
                    }
                    std::string cd = want_digest ? visible_content_digest(segment, ve) : std::string{};
                    winner         = ResolvedReference{false, 0, 0, ve.text, std::move(cd)};
                    return true;
                }
                saw_wrong_format = true;
            }
            return false;
        };
        if (!winner.has_value()) {
            (void)any_visible(own_seg.scope.frame_prefix, named_by_scope);
        }
        if (!winner.has_value()) {
            (void)any_visible(own_seg.scope.first_segment, named_by_scope);
        }
        if (!winner.has_value()) {
            if (saw_wrong_format) {
                fail(RecordV3ErrorCode::WrongTargetFormat, "referenced entry has wrong target format");
            }
            fail(RecordV3ErrorCode::MissingReference, "own-stream reference target not found");
        }
    } else if (h.major == 4) {
        const std::uint64_t arr_len = reader.read_array();
        if (arr_len != 3) {
            fail(RecordV3ErrorCode::BadReference, "tagged reference array must have 3 elements");
        }
        if (reader.peek_head().major != 0) {
            fail(RecordV3ErrorCode::BadReference, "tagged reference stream kind code must be uint");
        }
        const std::uint64_t sk_code_u64 = reader.read_uint();
        if (reader.peek_head().major != 0) {
            fail(RecordV3ErrorCode::BadReference, "tagged reference sequence must be uint");
        }
        const std::uint64_t tag_seq = reader.read_uint();
        if (reader.peek_head().major != 2) {
            fail(RecordV3ErrorCode::BadReference, "tagged reference own_id must be bytes");
        }
        const std::string_view ref_id = reader.read_bytes();
        if (ref_id.size() != kOwnIdBytes) {
            fail(RecordV3ErrorCode::BadReference, "tagged reference own_id must have length kOwnIdBytes");
        }
        if (sk_code_u64 > std::numeric_limits<std::uint32_t>::max()) {
            fail(RecordV3ErrorCode::BadReference, "unknown stream kind code in reference");
        }
        const auto* sk = find_stream_kind_code(*data_, static_cast<std::uint32_t>(sk_code_u64));
        if (sk == nullptr || tag_seq == 0) {
            fail(RecordV3ErrorCode::BadReference, "invalid stream kind code or sequence in reference");
        }

        if (tag_met_ != nullptr) {
            *tag_met_ = true;
            fail(RecordV3ErrorCode::MissingReference, "tagged reference met while rebuilding without tags");
        }

        // A tag resolves among the own entries of the segment's listed peers only.
        std::vector<ResolvedReference> candidates;
        std::vector<std::size_t>       candidate_peer;
        bool saw_wrong_format = false;
        const auto& listed = segments_[segment].peers;
        for (std::size_t k = 0; k < listed.size(); ++k) {
            const std::size_t s = listed[k];
            if (s >= segments_.size()) {
                fail(RecordV3ErrorCode::BadScope, "listed peer segment is not added");
            }
            const auto& seg = segments_[s];
            if (seg.scope.kind != sk->kind || seg.scope.sequence != tag_seq) {
                continue;
            }
            for (std::size_t j = 0; j < seg.entries.size(); ++j) {
                const SegmentEntry& e         = seg.entries[j].entry;
                const std::uint32_t entry_fmt = narrow_format_code(e.format_code);
                if (e.own_id.has_value() && *e.own_id == ref_id) {
                    // A tag names an entry of the stream that owns the entry's format, as the encoder writes it: a copy
                    // that a segment of another stream restated is not a candidate.
                    const FormatEntry* const held_format = find_format_code(*data_, entry_fmt);
                    if (held_format == nullptr || held_format->owning_stream != seg.scope.kind) {
                        continue;
                    }
                    if (format_in_targets(entry_fmt, allowed)) {
                        candidates.push_back(ResolvedReference{true, s, j, {}});
                        candidate_peer.push_back(k);
                    } else {
                        saw_wrong_format = true;
                    }
                }
            }
        }

        if (candidates.size() > 1) {
            fail(RecordV3ErrorCode::AmbiguousReference, "multiple candidates for tagged reference");
        }
        if (candidates.empty()) {
            if (saw_wrong_format) {
                fail(RecordV3ErrorCode::WrongTargetFormat, "tagged reference entry has wrong target format");
            }
            fail(RecordV3ErrorCode::MissingReference, "tagged reference target not found");
        }
        peer_position = candidate_peer[0];
        winner        = std::move(candidates[0]);
        if (verify_target) {
            winner->content_digest =
                verify_and_digest_entry(winner->segment, winner->index, want_digest, depth, max_reached_depth,
                                        collect_direct);
        }
        const SegmentEntry& peer_entry = segments_[winner->segment].entries[winner->index].entry;
        check_shallow_target_has_digest(peer_entry.format_code, peer_entry.storage_schema_version);
    } else {
        fail(RecordV3ErrorCode::BadReference, "invalid CBOR item in reference slot");
    }

    return std::move(*winner);
}

neograph::json TransactionDecoder::decode_reference(CborReader& reader, std::size_t segment,
                                                    std::size_t index, const TypeNode& type, std::size_t depth,
                                                    std::size_t* max_reached_depth, DigestRequest digest_request) {
    std::optional<std::size_t> peer_position;
    const ResolvedReference    winner =
        resolve_reference_at(reader, segment, index, type, peer_position, digest_request, depth, max_reached_depth,
                             false);
    if (peer_position.has_value() && named_ != nullptr) {
        named_->push_back(*peer_position);
    }
    if (winner.in_transaction && rebuilt_children_ != nullptr) {
        rebuilt_children_->emplace_back(winner.segment, winner.index);
    }
    const std::string& target_text =
        winner.in_transaction ? rebuild_at(winner.segment, winner.index, depth, max_reached_depth) : winner.text;
    if (winner.in_transaction && type.kind == FieldKind::Embedded) {
        // An entry of the transaction was rebuilt (or found built, with its depth counted from here). When its value is
        // held, its record is that value: its text is the value's canonical bytes, so a strict parse of the text gives
        // the same members and refuses nothing. The caller copies the value into the record that holds it.
        const EntryState& target = segments_[winner.segment].entries[winner.index];
        if (target.value_held) {
            return JsonTree::view(target.rebuilt_value, JsonTree::root(target.rebuilt_value));
        }
    }

    if (type.kind == FieldKind::Embedded) {
        neograph::json parsed;
        try {
            parsed = neograph::program::detail::parse_json_strict_v3_layer(target_text);
        } catch (...) {
            fail(RecordV3ErrorCode::BadRecordText, "target text of Embedded reference is not strict JSON");
        }
        if (!winner.in_transaction) {
            const std::size_t scope_depth = json_container_depth(JsonTree::root(parsed));
            if (depth + scope_depth > limits_.max_depth) {
                fail(RecordV3ErrorCode::DepthExceeded, "scope reference exceeds max_depth");
            }
            if (max_reached_depth != nullptr) {
                *max_reached_depth = std::max(*max_reached_depth, depth + scope_depth);
            }
        }
        return parsed;
    }
    try {
        neograph::detail::validate_utf8(target_text);
    } catch (...) {
        fail(RecordV3ErrorCode::BadUtf8, "target text of EmbeddedText reference is not valid UTF-8");
    }
    return neograph::json(target_text);
}

}  // namespace neograph::program::detail::record_v3

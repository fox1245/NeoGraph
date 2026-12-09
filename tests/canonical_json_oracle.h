// The canonical JSON writer, the owned copy, the strict parsers and the canonical text limit check as they were
// before their passes were merged: the bodies of src/core/canonical_json.cpp and of json::parse at that point (with
// the limit errors typed as JsonLimitExceeded, and the text limit check of canonical texts), copied under another
// namespace so
// that the differential test (test_canonical_json_differential.cpp) can feed every input to both and compare the
// bytes, the copied value, or the exception type and message.
//
// Copied as they were, with these mechanical differences only:
// - the work counters (note_v3_*) are left out, so feeding the oracle inside a counting scope counts nothing;
// - json::parse is copied down to its yyjson calls (read, the depth check, the mutable copy), so the strict parsers
//   here return the mutable document they parsed instead of a json handle, and run their checks on its root;
// - the canonical writer takes the root value of such a document as well as a json.
// The owned copy keeps going through json's public API (items(), operator[], push_back, get), which the
// differential therefore relies on not to change.
#pragma once

#include "../src/core/canonical_json.h"
#include "../src/core/json_tree.h"

#include <neograph/json.h>

#include <yyjson.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#if defined(__EMSCRIPTEN__)
#include <iomanip>
#include <locale>
#include <sstream>
#endif

namespace neograph_canonical_json_oracle {

using neograph::json;
using neograph::detail::JsonLimit;
using neograph::detail::JsonLimitExceeded;
using neograph::detail::MAX_JSON_BYTES;
using neograph::detail::MAX_JSON_DEPTH;

struct DocumentFree {
    void operator()(yyjson_mut_doc* doc) const noexcept {
        if (doc) yyjson_mut_doc_free(doc);
    }
};
using Document = std::unique_ptr<yyjson_mut_doc, DocumentFree>;

inline yyjson_mut_val* root_of(const Document& document) noexcept {
    return yyjson_mut_doc_get_root(document.get());
}

class OracleNode {
public:
    enum class Kind { Null, Bool, Unsigned, Signed, Real, String, RawText, Array, Object };

    constexpr OracleNode() noexcept = default;
    explicit constexpr OracleNode(const yyjson_mut_val* raw) noexcept : raw_(raw) {}

    bool     is_valid() const noexcept { return raw_ != nullptr; }
    explicit operator bool() const noexcept { return is_valid(); }

    Kind kind() const noexcept {
        if (!raw_) return Kind::Null;
        yyjson_mut_val* const val = const_cast<yyjson_mut_val*>(raw_);
        switch (yyjson_mut_get_type(val)) {
            case YYJSON_TYPE_NONE:
            case YYJSON_TYPE_NULL: return Kind::Null;
            case YYJSON_TYPE_BOOL: return Kind::Bool;
            case YYJSON_TYPE_NUM:
                switch (yyjson_mut_get_subtype(val)) {
                    case YYJSON_SUBTYPE_UINT: return Kind::Unsigned;
                    case YYJSON_SUBTYPE_SINT: return Kind::Signed;
                    default: return Kind::Real;
                }
            case YYJSON_TYPE_STR: return Kind::String;
            case YYJSON_TYPE_RAW: return Kind::RawText;
            case YYJSON_TYPE_ARR: return Kind::Array;
            case YYJSON_TYPE_OBJ: return Kind::Object;
            default: return Kind::Null;
        }
    }

    bool     is_null() const noexcept { return !raw_ || kind() == Kind::Null; }
    bool     is_bool() const noexcept { return kind() == Kind::Bool; }
    bool     is_number() const noexcept {
        const Kind k = kind();
        return k == Kind::Unsigned || k == Kind::Signed || k == Kind::Real;
    }
    bool     is_unsigned() const noexcept { return kind() == Kind::Unsigned; }
    bool     is_signed() const noexcept { return kind() == Kind::Signed; }
    bool     is_real() const noexcept { return kind() == Kind::Real; }
    bool     is_string() const noexcept { return kind() == Kind::String; }
    bool     is_raw() const noexcept { return kind() == Kind::RawText; }
    bool     is_array() const noexcept { return kind() == Kind::Array; }
    bool     is_object() const noexcept { return kind() == Kind::Object; }

    bool          as_bool() const noexcept { return yyjson_mut_get_bool(const_cast<yyjson_mut_val*>(raw_)); }
    std::uint64_t as_unsigned() const noexcept { return yyjson_mut_get_uint(const_cast<yyjson_mut_val*>(raw_)); }
    std::int64_t  as_signed() const noexcept { return yyjson_mut_get_sint(const_cast<yyjson_mut_val*>(raw_)); }
    double        as_real() const noexcept { return yyjson_mut_get_real(const_cast<yyjson_mut_val*>(raw_)); }
    std::string_view as_string() const noexcept {
        yyjson_mut_val* const val = const_cast<yyjson_mut_val*>(raw_);
        const char* const     s   = yyjson_mut_get_str(val);
        return s ? std::string_view(s, yyjson_mut_get_len(val)) : std::string_view{};
    }
    std::string_view as_raw() const noexcept {
        yyjson_mut_val* const val = const_cast<yyjson_mut_val*>(raw_);
        const char* const     s   = yyjson_mut_get_raw(val);
        return s ? std::string_view(s, yyjson_mut_get_len(val)) : std::string_view{};
    }
    std::size_t size() const noexcept {
        if (!raw_) return 0;
        yyjson_mut_val* const val = const_cast<yyjson_mut_val*>(raw_);
        switch (kind()) {
            case Kind::Array: return yyjson_mut_arr_size(val);
            case Kind::Object: return yyjson_mut_obj_size(val);
            case Kind::String: return yyjson_mut_get_len(val);
            default: return 0;
        }
    }

    struct End {};
    class Member;
    class ElementIterator;
    class MemberIterator;

    template <class Iterator>
    class Range {
    public:
        explicit Range(const OracleNode& container) noexcept : container_(&container) {}
        Iterator begin() const noexcept { return Iterator(*container_); }
        End      end() const noexcept { return {}; }

    private:
        const OracleNode* container_;
    };

    inline Range<ElementIterator> elements() const noexcept;
    inline Range<MemberIterator>  members() const noexcept;

private:
    const yyjson_mut_val* raw_ = nullptr;
};

class OracleNode::Member {
public:
    constexpr Member() noexcept = default;
    constexpr Member(std::string_view name, OracleNode value) noexcept : name_(name), value_(value) {}
    std::string_view name() const noexcept { return name_; }
    OracleNode       value() const noexcept { return value_; }

private:
    std::string_view name_;
    OracleNode       value_;
};

class OracleNode::ElementIterator {
public:
    explicit ElementIterator(OracleNode array) noexcept {
        if (array.is_array()) {
            yyjson_mut_arr_iter_init(const_cast<yyjson_mut_val*>(array.raw_), &iter_);
            current_ = OracleNode(yyjson_mut_arr_iter_next(&iter_));
        }
    }
    OracleNode       operator*() const noexcept { return current_; }
    ElementIterator& operator++() noexcept {
        current_ = OracleNode(yyjson_mut_arr_iter_next(&iter_));
        return *this;
    }
    bool operator!=(End) const noexcept { return current_.is_valid(); }

private:
    yyjson_mut_arr_iter iter_{};
    OracleNode          current_;
};

class OracleNode::MemberIterator {
public:
    explicit MemberIterator(OracleNode object) noexcept {
        if (object.is_object()) {
            yyjson_mut_obj_iter_init(const_cast<yyjson_mut_val*>(object.raw_), &iter_);
            advance();
        }
    }
    Member          operator*() const noexcept { return Member(key_, val_); }
    MemberIterator& operator++() noexcept {
        advance();
        return *this;
    }
    bool operator!=(End) const noexcept { return valid_; }

private:
    void advance() noexcept {
        yyjson_mut_val* const k = yyjson_mut_obj_iter_next(&iter_);
        if (!k) {
            valid_ = false;
            return;
        }
        const char* const s = yyjson_mut_get_str(k);
        key_                = s ? std::string_view(s, yyjson_mut_get_len(k)) : std::string_view{};
        val_                = OracleNode(yyjson_mut_obj_iter_get_val(k));
        valid_              = true;
    }
    yyjson_mut_obj_iter iter_{};
    std::string_view    key_;
    OracleNode          val_;
    bool                valid_ = false;
};

inline OracleNode::Range<OracleNode::ElementIterator> OracleNode::elements() const noexcept {
    return Range<ElementIterator>(*this);
}

inline OracleNode::Range<OracleNode::MemberIterator> OracleNode::members() const noexcept {
    return Range<MemberIterator>(*this);
}

inline OracleNode root_node(const Document& document) noexcept {
    return OracleNode(root_of(document));
}

namespace oracle_detail {

// json::parse

inline bool nested_too_deep(yyjson_doc* doc, std::size_t max_depth) {
    // A document of n values holds at most n containers.
    if (yyjson_doc_get_val_count(doc) <= max_depth) return false;
    std::vector<yyjson_val*> ends;
    yyjson_val* value      = yyjson_doc_get_root(doc);
    yyjson_val* const last = unsafe_yyjson_get_next(value);
    for (; value < last; ++value) {
        while (!ends.empty() && value >= ends.back()) ends.pop_back();
        if (!unsafe_yyjson_is_ctn(value)) continue;
        if (ends.size() == max_depth) return true;
        ends.push_back(unsafe_yyjson_get_next(value));
    }
    return false;
}

inline Document json_parse(std::string_view s, std::size_t max_depth = json::max_parse_depth) {
    yyjson_read_err err;
    yyjson_doc* immut = yyjson_read_opts(
        const_cast<char*>(s.data()),
        s.size(),
        YYJSON_READ_NOFLAG,
        nullptr,
        &err);
    if (!immut) {
        throw json::parse_error(std::string("json::parse: ") + err.msg);
    }
    if (nested_too_deep(immut, max_depth)) {
        yyjson_doc_free(immut);
        throw json::parse_error("json::parse: arrays and objects nested deeper than " +
                                std::to_string(max_depth) + " levels");
    }
    yyjson_mut_doc* mdoc = yyjson_doc_mut_copy(immut, nullptr);
    yyjson_doc_free(immut);
    if (!mdoc) {
        throw json::parse_error("json::parse: failed to create mutable copy");
    }
    return Document(mdoc);
}

// src/core/canonical_json.cpp, anonymous namespace

inline void validate_json_text_limits(std::string_view bytes) {
    if (bytes.size() > MAX_JSON_BYTES) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB input limit");
    }
    std::size_t depth     = 0;
    bool        in_string = false;
    bool        escaped   = false;
    for (const char value : bytes) {
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (value == '\\') {
                escaped = true;
            } else if (value == '"') {
                in_string = false;
            }
            continue;
        }
        if (value == '"') {
            in_string = true;
        } else if (value == '{' || value == '[') {
            if (++depth > MAX_JSON_DEPTH) {
                throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
            }
        } else if ((value == '}' || value == ']') && depth != 0) {
            --depth;
        }
    }
}

template <class Node>
inline void validate_strict_tree(Node value) {
    if (value.is_object()) {
        std::set<std::string_view> fields;
        for (const auto member : value.members()) {
            const auto field = member.name();
            if (!fields.insert(field).second) {
                throw std::invalid_argument("Program JSON contains duplicate object field '" +
                                            std::string(field) + "'");
            }
            validate_strict_tree(member.value());
        }
    } else if (value.is_array()) {
        for (const auto child : value.elements()) validate_strict_tree(child);
    }
}

inline void validate_strict_tree(const json& value) {
    validate_strict_tree(neograph::detail::JsonTree::root(value));
}

inline std::size_t checked_json_size(std::size_t current, std::size_t additional) {
    if (additional > MAX_JSON_BYTES - current) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB materialized limit");
    }
    return current + additional;
}

// What the materialized size of a document charges a value, where that is not the value's canonical text: a number is
// charged its widest text, a control character in a string its widest escape (\u00XX), and a quote or a backslash its
// escape. validate_json_value_limits and validate_canonical_json_text_limits charge the same.
constexpr std::size_t MATERIALIZED_NUMBER_BYTES         = 32;
constexpr std::size_t MATERIALIZED_CONTROL_ESCAPE_BYTES = 6;
constexpr std::size_t MATERIALIZED_QUOTED_ESCAPE_BYTES  = 2;

[[noreturn]] inline void throw_depth_exceeded() {
    throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
}

constexpr std::uint64_t BYTE_ONES = 0x0101010101010101ULL;
constexpr std::uint64_t BYTE_HIGHS = 0x8080808080808080ULL;

inline bool has_zero_byte(std::uint64_t word) noexcept {
    return ((word - BYTE_ONES) & ~word & BYTE_HIGHS) != 0;
}

inline bool needs_json_escape(unsigned char byte) noexcept {
    return byte < 0x20 || byte == '"' || byte == '\\';
}

// Only skip complete words proven to contain no escape byte. memcpy permits
// unaligned views and the repeated-byte masks are independent of byte order.
inline std::size_t unescaped_prefix(std::string_view value) noexcept {
    std::size_t count = 0;
    while (value.size() - count >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, value.data() + count, sizeof(word));
        const bool control = ((word - 0x2020202020202020ULL) & ~word & BYTE_HIGHS) != 0;
        if (control || has_zero_byte(word ^ 0x2222222222222222ULL) ||
            has_zero_byte(word ^ 0x5c5c5c5c5c5c5c5cULL)) break;
        count += sizeof(word);
    }
    while (count < value.size() && !needs_json_escape(static_cast<unsigned char>(value[count])))
        ++count;
    return count;
}

inline std::size_t ascii_prefix(std::string_view value) noexcept {
    std::size_t count = 0;
    while (value.size() - count >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, value.data() + count, sizeof(word));
        if (word & BYTE_HIGHS) break;
        count += sizeof(word);
    }
    while (count < value.size() && static_cast<unsigned char>(value[count]) < 0x80) ++count;
    return count;
}

inline std::size_t escaped_json_string_size(std::string_view value) {
    // Reject oversized raw strings before scanning. Keep the existing
    // conservative six-byte charge for every control character, including LF.
    std::size_t size = checked_json_size(2, value.size());
    while (!value.empty()) {
        const auto byte = static_cast<unsigned char>(value.front());
        if (!needs_json_escape(byte)) {
            value.remove_prefix(unescaped_prefix(value));
        } else {
            size = checked_json_size(size, byte < 0x20 ? MATERIALIZED_CONTROL_ESCAPE_BYTES - 1
                                                       : MATERIALIZED_QUOTED_ESCAPE_BYTES - 1);
            value.remove_prefix(1);
        }
    }
    return size;
}

template <class Node>
inline std::size_t validate_json_value_limits(Node value, std::size_t depth) {
    if (depth > MAX_JSON_DEPTH) throw_depth_exceeded();
    using Kind = typename Node::Kind;
    std::size_t size  = 2;
    bool        first = true;
    switch (value.kind()) {
        case Kind::Null: return 4;
        case Kind::Bool: return value.as_bool() ? 4 : 5;
        case Kind::Unsigned:
        case Kind::Signed:
        case Kind::Real: return MATERIALIZED_NUMBER_BYTES;
        case Kind::String: return escaped_json_string_size(value.as_string());
        case Kind::Array:
            for (const auto child : value.elements()) {
                if (!first) size = checked_json_size(size, 1);
                first = false;
                size  = checked_json_size(size, validate_json_value_limits(child, depth + 1));
            }
            return size;
        case Kind::Object:
            for (const auto member : value.members()) {
                if (!first) size = checked_json_size(size, 1);
                first = false;
                size  = checked_json_size(size, escaped_json_string_size(member.name()));
                size  = checked_json_size(size, 1);
                size  = checked_json_size(size, validate_json_value_limits(member.value(), depth + 1));
            }
            return size;
        case Kind::RawText: break;
    }
    throw std::invalid_argument("Program JSON contains an unsupported value");
}

inline std::size_t validate_json_value_limits(const json& value) {
    return validate_json_value_limits(neograph::detail::JsonTree::root(value), 1);
}

[[noreturn]] inline void throw_not_canonical() {
    throw std::invalid_argument("Program JSON text is not canonical");
}

// The materialized size of the string that starts at bytes[*at] (its opening quote), and moves *at past it. Its text
// counts as written, except an escape of a control character, which is charged as validate_json_value_limits charges it.
inline std::size_t canonical_string_charge(std::string_view bytes, std::size_t* at) {
    const std::size_t start = *at;
    std::size_t       next  = start + 1;
    std::size_t       extra = 0;
    for (;;) {
        next += unescaped_prefix(bytes.substr(next));
        if (next >= bytes.size()) throw_not_canonical();
        const char byte = bytes[next];
        if (byte == '"') break;
        if (byte != '\\' || next + 1 >= bytes.size()) throw_not_canonical();
        switch (bytes[next + 1]) {
            case 'b':
            case 'f':
            case 'n':
            case 'r':
            case 't':
                // A two-character escape of a control character.
                extra += MATERIALIZED_CONTROL_ESCAPE_BYTES - 2;
                next += 2;
                break;
            case 'u':
                // The writer escapes only a control character as \u00XX, which is charged as written. A text that ends
                // inside the escape is not canonical.
                if (bytes.size() - next < MATERIALIZED_CONTROL_ESCAPE_BYTES) throw_not_canonical();
                next += MATERIALIZED_CONTROL_ESCAPE_BYTES;
                break;
            case '"':
            case '\\':
                next += MATERIALIZED_QUOTED_ESCAPE_BYTES;
                break;
            default:
                throw_not_canonical();
        }
    }
    *at = next + 1;
    return *at - start + extra;
}

inline bool is_number_text(char byte) noexcept {
    return (byte >= '0' && byte <= '9') || byte == '-' || byte == '+' || byte == '.' || byte == 'e' || byte == 'E';
}

inline std::size_t canonical_literal_length(std::string_view rest) {
    for (const std::string_view literal : {std::string_view("null"), std::string_view("true"), std::string_view("false")}) {
        if (rest.substr(0, literal.size()) == literal) return literal.size();
    }
    throw_not_canonical();
}


inline json owned_json_copy_impl(const json& value, std::size_t depth) {
    if (depth > MAX_JSON_DEPTH) throw_depth_exceeded();
    if (value.is_null()) return nullptr;
    if (value.is_boolean()) return value.get<bool>();
    if (value.is_number_unsigned()) return value.get<unsigned long long>();
    if (value.is_number_integer()) return value.get<long long>();
    if (value.is_number_float()) return value.get<double>();
    if (value.is_string()) return value.get<std::string>();
    if (value.is_array()) {
        json copy = json::array();
        for (const auto& item : value)
            copy.push_back(owned_json_copy_impl(item, depth + 1));
        return copy;
    }
    if (value.is_object()) {
        json copy = json::object();
        for (const auto& [key, item] : value.items())
            copy[key] = owned_json_copy_impl(item, depth + 1);
        return copy;
    }
    throw std::invalid_argument("Program JSON contains an unsupported value");
}

inline std::size_t validated_utf8_prefix_length(std::string_view value, std::size_t index) {
    const auto byte_at = [&value](std::size_t offset) {
        return static_cast<unsigned char>(value[offset]);
    };
    const auto require_continuation = [&byte_at, &value](std::size_t offset) {
        if (offset >= value.size() || (byte_at(offset) & 0xc0u) != 0x80u) {
            throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
        }
    };

    const auto lead = byte_at(index);
    if (lead < 0x80) return ascii_prefix(value.substr(index));
    if (lead >= 0xc2 && lead <= 0xdf) {
        require_continuation(index + 1);
        return 2;
    }
    if (lead == 0xe0) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0xa0 || byte_at(index + 1) > 0xbf) {
            throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
        }
        require_continuation(index + 2);
        return 3;
    }
    if ((lead >= 0xe1 && lead <= 0xec) || (lead >= 0xee && lead <= 0xef)) {
        require_continuation(index + 1);
        require_continuation(index + 2);
        return 3;
    }
    if (lead == 0xed) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x80 || byte_at(index + 1) > 0x9f) {
            throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
        }
        require_continuation(index + 2);
        return 3;
    }
    if (lead == 0xf0) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x90 || byte_at(index + 1) > 0xbf) {
            throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
        }
        require_continuation(index + 2);
        require_continuation(index + 3);
        return 4;
    }
    if (lead >= 0xf1 && lead <= 0xf3) {
        require_continuation(index + 1);
        require_continuation(index + 2);
        require_continuation(index + 3);
        return 4;
    }
    if (lead == 0xf4) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x80 || byte_at(index + 1) > 0x8f) {
            throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
        }
        require_continuation(index + 2);
        require_continuation(index + 3);
        return 4;
    }
    throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
}

inline void validate_utf8_impl(std::string_view value) {
    for (std::size_t index = 0; index < value.size();) {
        index += validated_utf8_prefix_length(value, index);
    }
}

inline void append_escaped(std::string& out, std::string_view value) {
    validate_utf8_impl(value);
    static constexpr char hex[] = "0123456789abcdef";
    out.push_back('"');
    while (!value.empty()) {
        const auto c = static_cast<unsigned char>(value.front());
        if (!needs_json_escape(c)) {
            const auto count = unescaped_prefix(value);
            out.append(value.data(), count);
            value.remove_prefix(count);
            continue;
        }
        value.remove_prefix(1);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(hex[c >> 4]);
                    out.push_back(hex[c & 0x0f]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
}

inline void append_float(std::string& out, double value) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument("Program canonical JSON rejects non-finite numbers");
    }
    if (value == 0.0) {
        out.push_back('0');
        return;
    }

#if defined(__EMSCRIPTEN__)
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(std::numeric_limits<double>::max_digits10)
           << std::defaultfloat << value;
    std::string encoded = stream.str();
#else
    std::array<char, 64> buffer{};
    const auto           result =
        std::to_chars(buffer.data(), buffer.data() + buffer.size(), value,
                      std::chars_format::general, std::numeric_limits<double>::max_digits10);
    if (result.ec != std::errc{}) {
        throw std::runtime_error("Program canonical JSON failed to encode number");
    }
    std::string encoded(buffer.data(), result.ptr);
#endif
    const auto  exponent = encoded.find_first_of("eE");
    if (exponent != std::string::npos) {
        encoded[exponent]  = 'e';
        std::size_t digits = exponent + 1;
        if (digits < encoded.size() && encoded[digits] == '+') {
            encoded.erase(digits, 1);
        } else if (digits < encoded.size() && encoded[digits] == '-') {
            ++digits;
        }
        while (digits + 1 < encoded.size() && encoded[digits] == '0') {
            encoded.erase(digits, 1);
        }
    }
    out += encoded;
}

template <class Node>
inline void append_value(std::string& out, Node value) {
    using Kind = typename Node::Kind;
    switch (value.kind()) {
        case Kind::Null:
            out += "null";
            return;
        case Kind::Bool:
            out += value.as_bool() ? "true" : "false";
            return;
        case Kind::Unsigned:
            out += std::to_string(static_cast<unsigned long long>(value.as_unsigned()));
            return;
        case Kind::Signed:
            out += std::to_string(static_cast<long long>(value.as_signed()));
            return;
        case Kind::Real:
            append_float(out, value.as_real());
            return;
        case Kind::String:
            append_escaped(out, value.as_string());
            return;
        case Kind::Array: {
            out.push_back('[');
            bool first = true;
            for (const auto element : value.elements()) {
                if (!first) out.push_back(',');
                first = false;
                append_value(out, element);
            }
            out.push_back(']');
            return;
        }
        case Kind::Object: {
            std::vector<std::pair<std::string_view, Node>> fields;
            fields.reserve(value.size());
            for (const auto member : value.members()) {
                fields.emplace_back(member.name(), member.value());
            }
            std::sort(fields.begin(), fields.end(),
                      [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
            if (std::adjacent_find(fields.begin(), fields.end(), [](const auto& lhs, const auto& rhs) {
                    return lhs.first == rhs.first;
                }) != fields.end()) {
                throw std::invalid_argument(
                    "Program canonical JSON rejects duplicate object member names");
            }

            out.push_back('{');
            bool first = true;
            for (const auto& [key, child] : fields) {
                if (!first) out.push_back(',');
                first = false;
                append_escaped(out, key);
                out.push_back(':');
                append_value(out, child);
            }
            out.push_back('}');
            return;
        }
        case Kind::RawText: break;
    }
    throw std::invalid_argument("Program canonical JSON encountered unsupported value");
}

}  // namespace oracle_detail

// src/core/canonical_json.cpp, the entry points

inline json owned_json_copy(const json& value) {
    (void)oracle_detail::validate_json_value_limits(value);
    oracle_detail::validate_strict_tree(value);
    return oracle_detail::owned_json_copy_impl(value, 1);
}

template <class Node>
inline std::string canonical_json_bytes(Node value) {
    (void)oracle_detail::validate_json_value_limits(value, 1);
    std::string result;
    oracle_detail::append_value(result, value);
    return result;
}

inline std::string canonical_json_bytes(const json& value) {
    return canonical_json_bytes(neograph::detail::JsonTree::root(value));
}

inline Document parse_json_strict(std::string_view bytes) {
    oracle_detail::validate_json_text_limits(bytes);
    auto value = oracle_detail::json_parse(bytes);
    oracle_detail::validate_strict_tree(root_node(value));
    (void)canonical_json_bytes(root_node(value));
    return value;
}

inline Document parse_json_strict_without_canonicalizing(std::string_view bytes) {
    oracle_detail::validate_json_text_limits(bytes);
    auto value = oracle_detail::json_parse(bytes);
    oracle_detail::validate_strict_tree(root_node(value));
    (void)oracle_detail::validate_json_value_limits(root_node(value), 1);
    return value;
}

inline Document parse_vouched_json(std::string_view bytes) {
    oracle_detail::validate_json_text_limits(bytes);
    auto value = oracle_detail::json_parse(bytes);
    (void)oracle_detail::validate_json_value_limits(root_node(value), 1);
    return value;
}

inline void validate_canonical_json_text_limits(std::string_view bytes) {
    oracle_detail::validate_json_text_limits(bytes);
    // `open` counts the containers around the current position, so a value here is at depth open + 1 (the root is 1),
    // as validate_json_value_limits counts it.
    std::size_t open    = 0;
    std::size_t charged = 0;
    std::size_t at      = 0;
    while (at < bytes.size()) {
        const char byte = bytes[at];
        if (byte == '{' || byte == '[') {
            if (++open > MAX_JSON_DEPTH) oracle_detail::throw_depth_exceeded();
            charged = oracle_detail::checked_json_size(charged, 1);
            ++at;
        } else if (byte == '}' || byte == ']') {
            if (open == 0) oracle_detail::throw_not_canonical();
            --open;
            charged = oracle_detail::checked_json_size(charged, 1);
            ++at;
        } else if (byte == ',' || byte == ':') {
            charged = oracle_detail::checked_json_size(charged, 1);
            ++at;
        } else {
            // A string, a number or a literal: a value, or a member name beside its value, one level inside.
            if (open + 1 > MAX_JSON_DEPTH) oracle_detail::throw_depth_exceeded();
            if (byte == '"') {
                charged = oracle_detail::checked_json_size(charged, oracle_detail::canonical_string_charge(bytes, &at));
            } else if (oracle_detail::is_number_text(byte)) {
                while (at < bytes.size() && oracle_detail::is_number_text(bytes[at])) ++at;
                charged = oracle_detail::checked_json_size(charged, oracle_detail::MATERIALIZED_NUMBER_BYTES);
            } else {
                const std::size_t length = oracle_detail::canonical_literal_length(bytes.substr(at));
                charged                  = oracle_detail::checked_json_size(charged, length);
                at += length;
            }
        }
    }
    if (open != 0) oracle_detail::throw_not_canonical();
}

inline std::string canonical_json_bytes_unchecked(const json& value) {
    std::string result;
    oracle_detail::append_value(result, neograph::detail::JsonTree::root(value));
    return result;
}

inline void validate_utf8(std::string_view value) {
    oracle_detail::validate_utf8_impl(value);
}

inline void validate_token(std::string_view value, std::string_view field) {
    if (value.empty()) {
        throw std::invalid_argument(std::string(field) + " must not be empty");
    }
    oracle_detail::validate_utf8_impl(value);
    const auto invalid_control = [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; };
    if (std::any_of(value.begin(), value.end(), invalid_control)) {
        throw std::invalid_argument(std::string(field) + " must not contain control characters");
    }
    if (value.front() == ' ' || value.back() == ' ') {
        throw std::invalid_argument(std::string(field) +
                                    " must not have leading or trailing whitespace");
    }
}

inline void validate_json_pointer(std::string_view value) {
    oracle_detail::validate_utf8_impl(value);
    if (value.empty()) return;
    if (value.front() != '/') {
        throw std::invalid_argument("JSON Pointer must be empty or start with '/'");
    }
    for (std::size_t index = 0; index < value.size(); ++index) {
        if (value[index] != '~') continue;
        if (++index == value.size() || (value[index] != '0' && value[index] != '1')) {
            throw std::invalid_argument("JSON Pointer contains an invalid escape");
        }
    }
}

}  // namespace neograph_canonical_json_oracle

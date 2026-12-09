#include "canonical_json.h"
#include "json_tree.h"
#include "sha256.h"
#include "v3_layer_work_counts.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::detail {
namespace {

std::atomic<std::uint32_t>             g_active_v3_layer_scopes{0};
thread_local std::uint32_t             g_v3_layer_work_depth = 0;
thread_local V3LayerWorkCountsSnapshot g_v3_layer_work_counts{};
thread_local CanonicalJsonWorkCounts   g_canonical_json_work_counts{};

CanonicalJsonWorkCounts* active_canonical_work_counts() noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        return &g_canonical_json_work_counts;
    }
    return nullptr;
}

void note_canonical_json_work(std::uint64_t CanonicalJsonWorkCounts::*count) noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        ++(g_canonical_json_work_counts.*count);
    }
}

// One more of `count`, and `bytes` more of `bytes_count`.
void note_canonical_json_work(std::uint64_t CanonicalJsonWorkCounts::*count,
                              std::uint64_t CanonicalJsonWorkCounts::*bytes_count, std::size_t bytes) noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        ++(g_canonical_json_work_counts.*count);
        g_canonical_json_work_counts.*bytes_count += bytes;
    }
}

}  // namespace

CanonicalJsonWorkCounts canonical_json_work_counts() noexcept {
    return g_canonical_json_work_counts;
}

void reset_canonical_json_work_counts() noexcept {
    g_canonical_json_work_counts = {};
}

void enter_v3_layer_work_scope() noexcept {
    if (g_v3_layer_work_depth++ == 0) {
        g_active_v3_layer_scopes.fetch_add(1, std::memory_order_relaxed);
    }
}

void leave_v3_layer_work_scope() noexcept {
    if (--g_v3_layer_work_depth == 0) {
        g_active_v3_layer_scopes.fetch_sub(1, std::memory_order_relaxed);
    }
}

void note_v3_json_deep_copy() noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        ++g_v3_layer_work_counts.json_deep_copies;
    }
}

void note_v3_strict_tree_validation() noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        ++g_v3_layer_work_counts.strict_tree_validations;
    }
}

void note_v3_member_lookup() noexcept {
    if (g_active_v3_layer_scopes.load(std::memory_order_relaxed) != 0 && g_v3_layer_work_depth != 0) [[unlikely]] {
        ++g_v3_layer_work_counts.member_lookups;
    }
}

V3LayerWorkCountsSnapshot v3_layer_work_counts() noexcept {
    return g_v3_layer_work_counts;
}

void reset_v3_layer_work_counts() noexcept {
    g_v3_layer_work_counts = {};
}

namespace {

void validate_json_text_size(std::string_view bytes) {
    if (bytes.size() > MAX_JSON_BYTES) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB input limit");
    }
}

// Refuses a text whose brackets outside strings nest deeper than the limit, whatever else is wrong with it.
void validate_json_text_depth(std::string_view bytes) {
    note_canonical_json_work(&CanonicalJsonWorkCounts::text_byte_passes);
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

// The reader refuses more nesting than this limit, and in a text it accepts the brackets outside strings nest
// exactly as its arrays and objects do. So the depth scan can refuse only texts the reader refuses too: it runs
// only when the reader threw, before the reader's error goes on, and its error wins as when it ran first.
static_assert(json::max_parse_depth == MAX_JSON_DEPTH);

json parse_within_text_limits(std::string_view bytes) {
    note_canonical_json_work(&CanonicalJsonWorkCounts::strict_reads, &CanonicalJsonWorkCounts::strict_read_bytes,
                             bytes.size());
    validate_json_text_size(bytes);
    try {
        return json::parse(bytes);
    } catch (...) {
        validate_json_text_depth(bytes);
        throw;
    }
}

void validate_strict_tree(const json& value) {
    note_v3_strict_tree_validation();
    JsonTree::validate_strict_unique_keys(value, active_canonical_work_counts());
}

// parse_within_text_limits with the duplicate walk run on the raw text before the tree is built, and a text that
// starts with a byte order mark refused by the parse itself: what the walk sees does not depend on how the tree keeps
// duplicate members.
json parse_strict_within_text_limits(std::string_view bytes) {
    note_canonical_json_work(&CanonicalJsonWorkCounts::strict_reads, &CanonicalJsonWorkCounts::strict_read_bytes,
                             bytes.size());
    validate_json_text_size(bytes);
    try {
        json parsed = JsonTree::parse_checked(
            bytes, json::max_parse_depth, true,
            []() noexcept { note_canonical_json_work(&CanonicalJsonWorkCounts::member_name_sets); });
        note_v3_strict_tree_validation();
        return parsed;
    } catch (const std::invalid_argument&) {
        note_v3_strict_tree_validation();
        throw;  // the duplicate walk's refusal: the reader read the text, so the depth scan has nothing to refuse
    } catch (...) {
        validate_json_text_depth(bytes);
        throw;
    }
}

std::size_t checked_json_size(std::size_t current, std::size_t additional) {
    if (additional > MAX_JSON_BYTES - current) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB materialized limit");
    }
    return current + additional;
}

// What the materialized size of a document charges a value, where that is not the value's canonical text: a number is
// charged its widest text, a control character in a string its widest escape (\u00XX), and a quote or a backslash its
// escape. validate_json_value_limits and validate_canonical_json_text_limits charge the same.
constexpr std::size_t MATERIALIZED_CONTROL_ESCAPE_BYTES = 6;
constexpr std::size_t MATERIALIZED_QUOTED_ESCAPE_BYTES  = 2;

[[noreturn]] void throw_depth_exceeded() {
    throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
}

constexpr std::uint64_t BYTE_ONES = 0x0101010101010101ULL;
constexpr std::uint64_t BYTE_HIGHS = 0x8080808080808080ULL;

bool has_zero_byte(std::uint64_t word) noexcept {
    return ((word - BYTE_ONES) & ~word & BYTE_HIGHS) != 0;
}

bool needs_json_escape(unsigned char byte) noexcept {
    return byte < 0x20 || byte == '"' || byte == '\\';
}

// Only skip complete words proven to contain no escape byte. memcpy permits
// unaligned views and the repeated-byte masks are independent of byte order.
std::size_t unescaped_prefix(std::string_view value) noexcept {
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

std::size_t ascii_prefix(std::string_view value) noexcept {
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

// The bytes the canonical writer adds to nothing here; helper kept out of json.cpp since it uses the full walk.
std::size_t escaped_json_string_charge(std::string_view value) {
    // Reject oversized raw strings before scanning. Keep the existing
    // conservative six-byte charge for every control character, including LF.
    std::size_t charged = checked_json_size(2, value.size());
    note_canonical_json_work(&CanonicalJsonWorkCounts::string_byte_passes);
    while (!value.empty()) {
        const auto byte = static_cast<unsigned char>(value.front());
        if (!needs_json_escape(byte)) {
            value.remove_prefix(unescaped_prefix(value));
        } else {
            charged = checked_json_size(charged, byte < 0x20 ? MATERIALIZED_CONTROL_ESCAPE_BYTES - 1
                                                             : MATERIALIZED_QUOTED_ESCAPE_BYTES - 1);
            value.remove_prefix(1);
        }
    }
    return charged;
}

std::size_t validate_json_value_limits(const json& value) {
    note_v3_strict_tree_validation();
    return JsonTree::measure_canonical(value, MAX_JSON_DEPTH, MAX_JSON_BYTES, false, nullptr,
                                       active_canonical_work_counts())
        .charged;
}

[[noreturn]] void throw_not_canonical() {
    throw std::invalid_argument("Program JSON text is not canonical");
}

// The materialized size of the string that starts at bytes[*at] (its opening quote), and moves *at past it. Its text
// counts as written, except an escape of a control character, which is charged as validate_json_value_limits charges it.
std::size_t canonical_string_charge(std::string_view bytes, std::size_t* at) {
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

bool is_number_text(char byte) noexcept {
    return (byte >= '0' && byte <= '9') || byte == '-' || byte == '+' || byte == '.' || byte == 'e' || byte == 'E';
}

std::size_t canonical_literal_length(std::string_view rest) {
    for (const std::string_view literal : {std::string_view("null"), std::string_view("true"), std::string_view("false")}) {
        if (rest.substr(0, literal.size()) == literal) return literal.size();
    }
    throw_not_canonical();
}

constexpr bool ascii_digit(unsigned char value) noexcept {
    return value >= '0' && value <= '9';
}

constexpr bool ascii_alnum(unsigned char value) noexcept {
    return ascii_digit(value) || (value >= 'A' && value <= 'Z') || (value >= 'a' && value <= 'z');
}

bool valid_numeric_identifier(std::string_view value) {
    if (value.empty() || (value.size() > 1 && value.front() == '0')) return false;
    return std::all_of(value.begin(), value.end(), ascii_digit);
}

bool valid_identifier(std::string_view value, bool prerelease) {
    if (value.empty()) return false;
    const bool numeric = std::all_of(value.begin(), value.end(), ascii_digit);
    if (prerelease && numeric && value.size() > 1 && value.front() == '0') return false;
    return std::all_of(value.begin(), value.end(),
                       [](unsigned char c) { return ascii_alnum(c) || c == '-'; });
}

bool valid_dot_identifiers(std::string_view value, bool prerelease) {
    if (value.empty()) return false;
    while (true) {
        const auto dot = value.find('.');
        if (!valid_identifier(value.substr(0, dot), prerelease)) return false;
        if (dot == std::string_view::npos) return true;
        value.remove_prefix(dot + 1);
    }
}

std::size_t validated_utf8_prefix_length(std::string_view value, std::size_t index) {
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

void validate_utf8_impl(std::string_view value) {
    const char* const data = value.data();
    const std::size_t n    = value.size();
    std::size_t       i    = 0;
    while (i + 8 <= n) {
        std::uint64_t word = 0;
        std::memcpy(&word, data + i, 8);
        if ((word & 0x8080808080808080ULL) != 0) break;
        i += 8;
    }
    while (i < n) {
        if (static_cast<unsigned char>(data[i]) < 0x80U) {
            ++i;
            if (i + 8 <= n) {
                std::uint64_t word = 0;
                std::memcpy(&word, data + i, 8);
                while ((word & 0x8080808080808080ULL) == 0) {
                    i += 8;
                    if (i + 8 > n) break;
                    std::memcpy(&word, data + i, 8);
                }
            }
        } else {
            i += validated_utf8_prefix_length(value, i);
        }
    }
}

}  // namespace

bool is_semantic_version(std::string_view value) noexcept {
    const auto plus = value.find('+');
    if (plus != std::string_view::npos) {
        if (!valid_dot_identifiers(value.substr(plus + 1), false)) return false;
        value = value.substr(0, plus);
    }
    const auto dash = value.find('-');
    if (dash != std::string_view::npos) {
        if (!valid_dot_identifiers(value.substr(dash + 1), true)) return false;
        value = value.substr(0, dash);
    }
    const auto first = value.find('.');
    const auto second =
        first == std::string_view::npos ? std::string_view::npos : value.find('.', first + 1);
    if (first == std::string_view::npos || second == std::string_view::npos ||
        value.find('.', second + 1) != std::string_view::npos) {
        return false;
    }
    return valid_numeric_identifier(value.substr(0, first)) &&
           valid_numeric_identifier(value.substr(first + 1, second - first - 1)) &&
           valid_numeric_identifier(value.substr(second + 1));
}

json owned_json_copy(const json& value) {
    note_v3_json_deep_copy();
    (void)validate_json_value_limits(value);
    validate_strict_tree(value);
    return JsonTree::clone_owned_root(value);
}

// The reader validates UTF-8 (and refuses unpaired surrogate escapes), refuses numbers that overflow to infinity and
// makes no raw values, and after the duplicate walk no name repeats. Of what the canonical writer refuses, only the
// limit walk's refusals are left, so a strict parse runs the limit walk and does not write the bytes.

json parse_json_strict(std::string_view bytes) {
    return parse_json_strict_without_canonicalizing(bytes);
}

json parse_json_strict_without_canonicalizing(std::string_view bytes) {
    auto value = parse_strict_within_text_limits(bytes);
    (void)validate_json_value_limits(value);
    return value;
}

namespace {

void validate_vouched_json_depth(std::string_view bytes, std::size_t max_depth) {
    if (max_depth == 0) {
        throw_depth_exceeded();
    }
    std::size_t open = 0;
    std::size_t at   = 0;
    while (at < bytes.size()) {
        const unsigned char ch = static_cast<unsigned char>(bytes[at]);
        if (ch == '{' || ch == '[') {
            if (++open > max_depth) {
                throw_depth_exceeded();
            }
            ++at;
        } else if (ch == '}' || ch == ']') {
            if (open != 0) {
                --open;
            }
            ++at;
        } else if (ch <= ' ' || ch == ',' || ch == ':') {
            ++at;
        } else if (ch == '"') {
            if (open + 1 > max_depth) {
                throw_depth_exceeded();
            }
            ++at;
            while (at < bytes.size()) {
                at += unescaped_prefix(bytes.substr(at));
                if (at >= bytes.size()) {
                    break;
                }
                if (bytes[at] == '"') {
                    ++at;
                    break;
                }
                if (bytes[at] == '\\') {
                    at = (at + 1 < bytes.size()) ? at + 2 : bytes.size();
                } else {
                    ++at;
                }
            }
        } else {
            if (open + 1 > max_depth) {
                throw_depth_exceeded();
            }
            ++at;
        }
    }
}

}  // namespace

// Vouched texts come from typed canonical writers with distinct member names: check input and value
// size/depth limits once on the root document without repeating duplicate-key set validation.
json parse_vouched_json(std::string_view bytes) {
    auto value = parse_within_text_limits(bytes);
    // Any JSON value deeper than MAX_JSON_DEPTH requires at least MAX_JSON_DEPTH nested `[` + `]` plus a scalar,
    // and <= 2*MAX_JSON_DEPTH bytes cannot approach MAX_JSON_BYTES under max per-byte expansion.
    if (bytes.size() < 2u * MAX_JSON_DEPTH + 1u) {
        return value;
    }
    if (canonical_json_text_charge_bound(bytes.size()) <= MAX_JSON_BYTES) {
        validate_vouched_json_depth(bytes, MAX_JSON_DEPTH);
        return value;
    }
    (void)JsonTree::measure_canonical(value, MAX_JSON_DEPTH, MAX_JSON_BYTES, false, nullptr,
                                      active_canonical_work_counts());
    return value;
}

void validate_canonical_json_text_limits(std::string_view bytes) { (void)canonical_json_text_measure(bytes); }

std::size_t canonical_json_text_charge(std::string_view bytes) { return canonical_json_text_measure(bytes).charge; }

std::size_t canonical_json_string_charge(std::string_view value) {
    return escaped_json_string_charge(value);
}

std::size_t canonical_json_value_charge(const json& value) {
    return JsonTree::measure_canonical(value, MAX_JSON_DEPTH, MAX_JSON_BYTES, false, nullptr,
                                       active_canonical_work_counts())
        .charged;
}

// A canonical text has no white space, so a number in it is followed by a separator, a closing bracket or the end of the
// text: each number and the byte after it take at least two bytes and are charged a number's charge and one separator.
// Any other two bytes are charged at most a control character's widest escape (the most a two-byte escape is charged),
// which is no more than that.
static_assert(MATERIALIZED_CONTROL_ESCAPE_BYTES <= MATERIALIZED_NUMBER_BYTES + CANONICAL_JSON_SEPARATOR_CHARGE);
std::size_t canonical_json_text_charge_bound(std::size_t bytes) noexcept {
    const std::size_t pairs = bytes / 2 + bytes % 2;
    constexpr std::size_t per_pair = MATERIALIZED_NUMBER_BYTES + CANONICAL_JSON_SEPARATOR_CHARGE;
    return pairs > SIZE_MAX / per_pair ? SIZE_MAX : pairs * per_pair;
}

// Without a control character, the widest byte of a string is a quote or a backslash, charged its two-byte escape.
std::size_t canonical_json_string_charge_bound(std::size_t bytes) noexcept {
    constexpr std::size_t quotes = 2;
    return bytes > (SIZE_MAX - quotes) / MATERIALIZED_QUOTED_ESCAPE_BYTES
               ? SIZE_MAX
               : quotes + bytes * MATERIALIZED_QUOTED_ESCAPE_BYTES;
}

// Outside a string every byte of such a text is a bracket or a separator, charged one. Inside one, a byte the writer
// does not escape is charged one, and the writer escapes only a quote, a backslash and a control character: the escape of
// a quote or a backslash is two bytes charged two. So without a control character, the text is charged its length.
static_assert(MATERIALIZED_QUOTED_ESCAPE_BYTES == 2 && CANONICAL_JSON_SEPARATOR_CHARGE == 1);
std::size_t canonical_json_string_text_charge_bound(std::size_t bytes) noexcept { return bytes; }

namespace {
// The measure of `bytes`, which is not longer than the limit: one walk, which refuses as it goes.
CanonicalTextMeasure canonical_text_measure_walk(std::string_view bytes);
}  // namespace

CanonicalTextMeasure canonical_json_text_measure_uncounted(std::string_view bytes) {
    validate_json_text_size(bytes);
    // The depth scan the strict parsers ran first runs only when the walk refuses the text, before its refusal goes on:
    // the walk refuses every text deeper than the limit (its brackets nest as the scan counts them), so a text the walk
    // accepts passes the scan, and a text it refuses is refused as before, by the scan first.
    try {
        return canonical_text_measure_walk(bytes);
    } catch (...) {
        validate_json_text_depth(bytes);
        throw;
    }
}

CanonicalTextMeasure canonical_json_text_measure(std::string_view bytes) {
    note_canonical_json_work(&CanonicalJsonWorkCounts::text_measures, &CanonicalJsonWorkCounts::text_measure_bytes,
                             bytes.size());
    return canonical_json_text_measure_uncounted(bytes);
}

namespace {
CanonicalTextMeasure canonical_text_measure_walk(std::string_view bytes) {
    // `open` counts the containers around the current position, so a value here is at depth open + 1 (the root is 1),
    // as validate_json_value_limits counts it.
    std::size_t open    = 0;
    std::size_t deepest = 0;
    std::size_t charged = 0;
    std::size_t at      = 0;
    while (at < bytes.size()) {
        const char byte = bytes[at];
        if (byte == '{' || byte == '[') {
            if (++open > MAX_JSON_DEPTH) throw_depth_exceeded();
            deepest = std::max(deepest, open);
            charged = checked_json_size(charged, 1);
            ++at;
        } else if (byte == '}' || byte == ']') {
            if (open == 0) throw_not_canonical();
            --open;
            charged = checked_json_size(charged, 1);
            ++at;
        } else if (byte == ',' || byte == ':') {
            charged = checked_json_size(charged, CANONICAL_JSON_SEPARATOR_CHARGE);
            ++at;
        } else {
            // A string, a number or a literal: a value, or a member name beside its value, one level inside.
            if (open + 1 > MAX_JSON_DEPTH) throw_depth_exceeded();
            deepest = std::max(deepest, open + 1);
            if (byte == '"') {
                charged = checked_json_size(charged, canonical_string_charge(bytes, &at));
            } else if (is_number_text(byte)) {
                while (at < bytes.size() && is_number_text(bytes[at])) ++at;
                charged = checked_json_size(charged, MATERIALIZED_NUMBER_BYTES);
            } else {
                const std::size_t length = canonical_literal_length(bytes.substr(at));
                charged                  = checked_json_size(charged, length);
                at += length;
            }
        }
    }
    if (open != 0) throw_not_canonical();
    return CanonicalTextMeasure{charged, deepest};
}
}  // namespace

std::string canonical_json_bytes(const json& value) {
    // The limit walk also gives the length the writer writes, exact but for floating-point numbers (counted at
    // their charge), so the output is allocated once, and not at all when it fits the string's own buffer.
    note_v3_strict_tree_validation();
    CanonicalJsonWorkCounts*     counts = active_canonical_work_counts();
    const CanonicalMeasureResult sizes =
        JsonTree::measure_canonical(value, MAX_JSON_DEPTH, MAX_JSON_BYTES, true, nullptr, counts);
    std::string result;
    result.reserve(sizes.written);
    JsonTree::append_canonical(result, value, counts);
    note_canonical_json_work(&CanonicalJsonWorkCounts::canonical_writes,
                             &CanonicalJsonWorkCounts::canonical_write_bytes, result.size());
    // Canonical texts are kept (records, caches): a result with more than twice its length in capacity (short
    // floating-point numbers) is shrunk to fit, so it never keeps more room than the doubling growth of the string
    // left before.
    if (result.capacity() - result.size() > result.size()) result.shrink_to_fit();
    return result;
}

MeasuredCanonicalText canonical_json_bytes_measured(const json& value, const void* part) {
    // canonical_json_bytes, with the watch told each value of the same limit walk: a canonical text's depth is the depth
    // of its deepest value (a member's name sits at its value's depth), and its charge is the walk's.
    note_v3_strict_tree_validation();
    CanonicalJsonWorkCounts*     counts = active_canonical_work_counts();
    const CanonicalMeasureResult sizes =
        JsonTree::measure_canonical(value, MAX_JSON_DEPTH, MAX_JSON_BYTES, true, part, counts);
    MeasuredCanonicalText written;
    written.text.reserve(sizes.written);
    JsonTree::append_canonical(written.text, value, counts);
    note_canonical_json_work(&CanonicalJsonWorkCounts::canonical_writes,
                             &CanonicalJsonWorkCounts::canonical_write_bytes, written.text.size());
    if (written.text.capacity() - written.text.size() > written.text.size()) written.text.shrink_to_fit();
    written.measure = CanonicalTextMeasure{sizes.charged, sizes.deepest};
    if (sizes.has_part) written.part_charge = sizes.part_charge;
    return written;
}

// Writes canonical JSON for an object member of an already limit-checked vouched document.
std::string canonical_json_bytes_unchecked(const json& value) {
    std::string result;
    JsonTree::append_canonical(result, value, active_canonical_work_counts());
    return result;
}

std::size_t canonical_json_append_string(std::string& out, std::string_view value,
                                         std::size_t current_charge) {
    return JsonTree::append_canonical_string(out, value, current_charge, MAX_JSON_BYTES,
                                             active_canonical_work_counts());
}

CanonicalSubvalueAppendResult canonical_json_append_subvalue_measured(
    std::string& out, const json& value, std::size_t parent_depth, std::size_t current_charge) {
    if (parent_depth >= MAX_JSON_DEPTH) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    if (current_charge > MAX_JSON_BYTES) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB materialized limit");
    }
    note_v3_strict_tree_validation();
    CanonicalJsonWorkCounts*     counts = active_canonical_work_counts();
    const CanonicalMeasureResult sizes =
        JsonTree::measure_canonical(value, MAX_JSON_DEPTH - parent_depth,
                                    MAX_JSON_BYTES - current_charge, true, nullptr, counts);
    if (sizes.written > out.capacity() - out.size()) {
        out.reserve(std::max(out.size() + sizes.written, out.capacity() * 2u));
    }
    JsonTree::append_canonical(out, value, counts);
    return CanonicalSubvalueAppendResult{current_charge + sizes.charged, sizes.deepest};
}

std::size_t canonical_json_append_subvalue(std::string& out, const json& value,
                                           std::size_t parent_depth,
                                           std::size_t current_charge) {
    return canonical_json_append_subvalue_measured(out, value, parent_depth, current_charge).charge;
}
void validate_utf8(std::string_view value) {
    validate_utf8_impl(value);
}
void validate_token(std::string_view value, std::string_view field) {
    if (value.empty()) {
        throw std::invalid_argument(std::string(field) + " must not be empty");
    }
    validate_utf8_impl(value);
    const auto invalid_control = [](unsigned char byte) { return byte < 0x20 || byte == 0x7f; };
    if (std::any_of(value.begin(), value.end(), invalid_control)) {
        throw std::invalid_argument(std::string(field) + " must not contain control characters");
    }
    if (value.front() == ' ' || value.back() == ' ') {
        throw std::invalid_argument(std::string(field) +
                                    " must not have leading or trailing whitespace");
    }
}
void validate_json_pointer(std::string_view value) {
    validate_utf8_impl(value);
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
void reject_unknown_fields(const json&                             value,
                           std::string_view                        object_name,
                           std::initializer_list<std::string_view> allowed_fields) {
    if (!value.is_object()) {
        throw std::invalid_argument(std::string(object_name) + " must be an object");
    }
    for (auto field = value.begin(); field != value.end(); ++field) {
        const auto key = field.key();
        const auto known =
            std::find(allowed_fields.begin(), allowed_fields.end(), std::string_view(key));
        if (known == allowed_fields.end()) {
            throw std::invalid_argument(std::string(object_name) + " contains undeclared field '" +
                                        key + "'");
        }
    }
}

std::string sha256_identity(std::string_view preamble,
                            std::string_view domain,
                            std::string_view bytes) {
    note_canonical_json_work(&CanonicalJsonWorkCounts::identities_hashed,
                             &CanonicalJsonWorkCounts::identity_bytes_hashed, bytes.size());
    // The digest of the preamble, the domain, the length of the bytes and the bytes, each but the last followed by a
    // zero byte, hashed as they are given: nothing is copied.
    constexpr std::string_view separator("\0", 1);
    Sha256Stream               hash;
    hash.update(preamble);
    hash.update(separator);
    hash.update(domain);
    hash.update(separator);
    hash.update(std::to_string(bytes.size()));
    hash.update(separator);
    hash.update(bytes);

    static constexpr char hex[]  = "0123456789abcdef";
    const auto            digest = hash.finish();
    std::string           result(SHA256_IDENTITY_PREFIX);
    result.reserve(SHA256_IDENTITY_LENGTH);
    for (const auto byte : digest) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return result;
}

bool is_sha256_identity(std::string_view value) noexcept {
    if (value.size() != SHA256_IDENTITY_LENGTH || !value.starts_with(SHA256_IDENTITY_PREFIX)) return false;
    return std::all_of(value.begin() + SHA256_IDENTITY_PREFIX.size(), value.end(), [](const char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

}  // namespace neograph::detail

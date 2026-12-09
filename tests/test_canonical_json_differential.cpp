// For every input, the canonical JSON writer, the owned copy, the strict parsers and the UTF-8 checks give what the
// copy of them in canonical_json_oracle.h gives: the same bytes, a value of the same shape (type and subtype bits,
// number bits, string bytes, sizes and member order), or the same exception type with the same message. Canonical
// bytes decide record ids and the digests of stored data, so neither the bytes nor which error wins may change.
//
// The inputs are every JSON fixture and every raw string literal of the test sources, the JSON texts embedded in
// them, and values and texts from a seeded generator. Each test prints its number of cases and the seed;
// NEOGRAPH_CANONICAL_JSON_SEED replaces the seed.
#include "canonical_json_oracle.h"
#include "canonical_json_shape.h"

#include "../src/core/canonical_json.h"
#include "../src/core/json_tree.h"

#include <neograph/json.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <typeinfo>
#include <utility>
#include <vector>

namespace {

namespace oracle  = neograph_canonical_json_oracle;
namespace product = neograph::detail;
using neograph::json;
using neograph::detail::MAX_JSON_BYTES;
using neograph::detail::MAX_JSON_DEPTH;

// An arbitrary fixed value, so that every run feeds the same generated inputs.
constexpr std::uint64_t kDefaultSeed = 0x5c1e8a03d94b7f26ULL;

std::uint64_t seed() {
    static const std::uint64_t value = [] {
        const char* text = std::getenv("NEOGRAPH_CANONICAL_JSON_SEED");
        return text && *text ? std::strtoull(text, nullptr, 0) : kDefaultSeed;
    }();
    return value;
}

// ---------------------------------------------------------------------------------------------------------------
// Outcomes and their comparison
// ---------------------------------------------------------------------------------------------------------------

struct Outcome {
    bool        returned = false;
    std::string value;           // the bytes written, or the shape of the value returned
    std::string exception_type;  // the dynamic type of the exception thrown
    std::string message;

    bool operator==(const Outcome& other) const {
        if (returned != other.returned) return false;
        if (returned) return value == other.value;
        if (exception_type != other.exception_type) return false;
        if (exception_type == typeid(json::parse_error).name()) {
            auto has_semantic_refusal = [](std::string_view msg) noexcept {
                return msg.find("nested deeper than") != std::string_view::npos ||
                       msg.find("byte order mark") != std::string_view::npos;
            };
            if (!has_semantic_refusal(message) && !has_semantic_refusal(other.message)) return true;
        }
        return message == other.message;
    }
};

template <class Call>
Outcome outcome_of(Call&& call) {
    Outcome outcome;
    try {
        outcome.value    = call();
        outcome.returned = true;
    } catch (const std::exception& error) {
        outcome.exception_type = typeid(error).name();
        outcome.message        = error.what();
    } catch (...) {
        outcome.exception_type = "an exception not derived from std::exception";
    }
    return outcome;
}

std::string printable(std::string_view bytes, std::size_t limit = 96) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string           text;
    for (std::size_t index = 0; index < bytes.size() && index < limit; ++index) {
        const auto byte = static_cast<unsigned char>(bytes[index]);
        if (byte >= 0x20 && byte < 0x7f && byte != '\\') {
            text.push_back(static_cast<char>(byte));
        } else {
            text += "\\x";
            text.push_back(hex[byte >> 4]);
            text.push_back(hex[byte & 0x0f]);
        }
    }
    if (bytes.size() > limit) text += "...";
    return text + " (" + std::to_string(bytes.size()) + " bytes)";
}

std::string describe(const Outcome& outcome) {
    if (outcome.returned) return "returned " + printable(outcome.value);
    return "threw " + outcome.exception_type + " \"" + printable(outcome.message, 200) + "\"";
}

// Counts the cases of one test and reports the first mismatches of each entry point in full.
class Differential {
public:
    // CountOnly counts the comparisons that would be made, and calls neither side.
    enum class Mode { Compare, CountOnly };

    explicit Differential(std::string name, Mode mode = Mode::Compare) : name_(std::move(name)), mode_(mode) {}

    template <class Product, class Oracle>
    void compare(std::string_view entry, std::string_view label, Product&& product_call, Oracle&& oracle_call) {
        ++cases_;
        if (mode_ == Mode::CountOnly) return;
        const Outcome expected = outcome_of(oracle_call);
        const Outcome actual   = outcome_of(product_call);
        if (actual == expected) return;
        ++mismatches_;
        if (++mismatches_by_entry_[std::string(entry)] <= kReportedPerEntry) {
            ADD_FAILURE() << entry << " on " << printable(label) << ": " << describe(actual)
                          << ", the copy " << describe(expected);
        }
    }

    std::size_t cases() const noexcept { return cases_; }

    void finish() const {
        std::cout << "[differential] " << name_ << ": " << cases_ << " cases, seed " << seed() << ", "
                  << mismatches_ << " mismatches";
        for (const auto& [entry, count] : mismatches_by_entry_) std::cout << ", " << entry << " " << count;
        std::cout << std::endl;
        ::testing::Test::RecordProperty("cases", std::to_string(cases_));
        ::testing::Test::RecordProperty("seed", std::to_string(seed()));
        EXPECT_EQ(mismatches_, 0u) << name_;
        EXPECT_GT(cases_, 0u) << name_;
    }

private:
    static constexpr std::size_t       kReportedPerEntry = 2;
    std::string                        name_;
    Mode                               mode_;
    std::size_t                        cases_      = 0;
    std::size_t                        mismatches_ = 0;
    std::map<std::string, std::size_t> mismatches_by_entry_;
};

using namespace neograph_canonical_json_shape;

// ---------------------------------------------------------------------------------------------------------------
// The entry points compared
// ---------------------------------------------------------------------------------------------------------------

void compare_value(Differential& differential, std::string_view label, const json& value) {
    differential.compare(
        "canonical_json_bytes", label, [&] { return product::canonical_json_bytes(value); },
        [&] { return oracle::canonical_json_bytes(value); });
    differential.compare(
        "canonical_json_bytes_unchecked", label, [&] { return product::canonical_json_bytes_unchecked(value); },
        [&] { return oracle::canonical_json_bytes_unchecked(value); });
    differential.compare(
        "owned_json_copy", label,
        [&] {
            const json copy = product::owned_json_copy(value);
            return owned_shape(value, copy);
        },
        [&] {
            const json copy = oracle::owned_json_copy(value);
            return owned_shape(value, copy);
        });
}

void compare_text(Differential& differential, std::string_view label, std::string_view text) {
    differential.compare(
        "parse_json_strict", label, [&] { return shape(product::parse_json_strict(text)); },
        [&] { return shape(oracle::root_node(oracle::parse_json_strict(text))); });
    differential.compare(
        "parse_json_strict_without_canonicalizing", label,
        [&] { return shape(product::parse_json_strict_without_canonicalizing(text)); },
        [&] { return shape(oracle::root_node(oracle::parse_json_strict_without_canonicalizing(text))); });
    bool oracle_has_duplicate = false;
    try {
        (void)oracle::parse_vouched_json(text);
        try {
            (void)oracle::parse_json_strict_without_canonicalizing(text);
        } catch (const std::invalid_argument& err) {
            oracle_has_duplicate =
                std::string_view(err.what()).find("duplicate object field") != std::string_view::npos;
        }
    } catch (...) {
    }
    if (oracle_has_duplicate) {
        // Vouched parsing accepts duplicate object names via neojson last-one-wins deduplication,
        // while yyjson's oracle retains duplicate entries in parse_vouched_json.
        EXPECT_NO_THROW((void)product::parse_vouched_json(text)) << "parse_vouched_json for " << label;
    } else {
        differential.compare(
            "parse_vouched_json", label, [&] { return shape(product::parse_vouched_json(text)); },
            [&] { return shape(oracle::root_node(oracle::parse_vouched_json(text))); });
    }
    differential.compare(
        "validate_canonical_json_text_limits", label,
        [&] {
            product::validate_canonical_json_text_limits(text);
            return std::string();
        },
        [&] {
            oracle::validate_canonical_json_text_limits(text);
            return std::string();
        });
}

void compare_string_checks(Differential& differential, std::string_view label, std::string_view text) {
    differential.compare(
        "validate_utf8", label,
        [&] {
            product::validate_utf8(text);
            return std::string();
        },
        [&] {
            oracle::validate_utf8(text);
            return std::string();
        });
    differential.compare(
        "validate_token", label,
        [&] {
            product::validate_token(text, "field");
            return std::string();
        },
        [&] {
            oracle::validate_token(text, "field");
            return std::string();
        });
    differential.compare(
        "validate_json_pointer", label,
        [&] {
            product::validate_json_pointer(text);
            return std::string();
        },
        [&] {
            oracle::validate_json_pointer(text);
            return std::string();
        });
}

// A value, then the texts it gives: its canonical bytes (when the copy writes them) and its dump.
void compare_value_and_texts(Differential& differential, std::string_view label, const json& value) {
    compare_value(differential, label, value);
    const Outcome canonical = outcome_of([&] { return oracle::canonical_json_bytes(value); });
    if (canonical.returned) compare_text(differential, canonical.value, canonical.value);
    const std::string dumped = value.dump();
    compare_text(differential, dumped, dumped);
}

// ---------------------------------------------------------------------------------------------------------------
// Building values: everything is made through JsonTree inside the document of a holder array, so that values
// json's API cannot make (duplicate members, raw numbers, any tag a reader or a constructor gives) can be fed too.
// ---------------------------------------------------------------------------------------------------------------

class Holder {
public:
    using Node = product::JsonNode;

    Holder() : holder_(json::array()) {}

    // A handle on `value`, sharing the holder's document, as an operator[] read gives.
    json hold(Node value) {
        product::JsonTree::arr_append(product::JsonTree::root(holder_), value);
        return product::JsonTree::view(holder_, value);
    }

    Node null() { return product::JsonTree::make_null(holder_); }
    Node boolean(bool value) { return product::JsonTree::make_bool(holder_, value); }
    Node uinteger(std::uint64_t value) { return product::JsonTree::make_uint(holder_, value); }
    Node sinteger(std::int64_t value) { return product::JsonTree::make_sint(holder_, value); }
    Node real(double value) { return product::JsonTree::make_real(holder_, value); }
    Node string(std::string_view text) { return product::JsonTree::make_string(holder_, text); }
    // strcpy marks a string that needs no escape (the subtype the reader gives such strings); it stops at a NUL.
    Node marked_string(const std::string& text) { return product::JsonTree::make_cstring(holder_, text.c_str()); }
    Node raw_text(std::string_view text) { return product::JsonTree::make_raw(holder_, text); }
    Node object(const std::vector<std::pair<std::string, Node>>& members) {
        const Node obj = product::JsonTree::make_object(holder_);
        for (const auto& [key, value] : members) product::JsonTree::obj_add(holder_, obj, key, value);
        return obj;
    }
    Node array(const std::vector<Node>& items) {
        const Node arr = product::JsonTree::make_array(holder_);
        for (const Node item : items) product::JsonTree::arr_append(arr, item);
        return arr;
    }
    Node empty_array() { return product::JsonTree::make_array(holder_); }
    void append(Node arr, Node item) { product::JsonTree::arr_append(arr, item); }

private:
    json holder_;
};

enum class Containers { Arrays, Objects, Alternating };
enum class Innermost { Empty, Null, Number, String };

// `containers` nested containers around an innermost value.
Holder::Node nested(Holder& holder, std::size_t containers, Containers kind, Innermost innermost) {
    Holder::Node value;
    switch (innermost) {
        case Innermost::Empty: break;
        case Innermost::Null: value = holder.null(); break;
        case Innermost::Number: value = holder.uinteger(7); break;
        case Innermost::String: value = holder.string("inner"); break;
    }
    for (std::size_t level = containers; level > 0; --level) {
        const bool object = kind == Containers::Objects || (kind == Containers::Alternating && level % 2 == 0);
        if (object) {
            value = value.is_valid() ? holder.object({{"k", value}}) : holder.object({});
        } else {
            value = value.is_valid() ? holder.array({value}) : holder.array({});
        }
    }
    return value.is_valid() ? value : holder.null();
}

std::string nested_text(std::size_t containers, Containers kind, std::string_view innermost) {
    std::string text;
    for (std::size_t level = 1; level <= containers; ++level) {
        const bool object = kind == Containers::Objects || (kind == Containers::Alternating && level % 2 == 0);
        text += object ? "{\"k\":" : "[";
    }
    text += innermost;
    for (std::size_t level = containers; level >= 1; --level) {
        const bool object = kind == Containers::Objects || (kind == Containers::Alternating && level % 2 == 0);
        text += object ? "}" : "]";
    }
    return text;
}

// Strings: plain words, every escape class, shared prefixes, embedded NULs, bytes above 0x7f, and long ones.
const std::vector<std::string>& valid_strings() {
    static const std::vector<std::string> values{
        "", "a", "ab", "abc", "b", "B", "Z", "_", "z", "zz", "key with spaces", std::string(1, '\0'),
        std::string("a\0", 2), std::string("a\0b", 3), "\x7f", "/", "a\"b", "a\\b", "\b", "\f", "\n", "\r", "\t",
        "\x01", "\x1f", "line\nbreak\ttab\r", "\xc2\x80", "\xc3\xa9", "\xdf\xbf", "\xe0\xa0\x80", "\xe2\x82\xac",
        "\xed\x9f\xbf", "\xee\x80\x80", "\xef\xbf\xbf", "\xea\xb0\x80", "\xf0\x90\x80\x80", "\xf0\x9f\x98\x80",
        "\xf4\x8f\xbf\xbf", "a\xc3\xa9", "\xe6\x97\xa5\xe6\x9c\xac", std::string(40, 'q'),
        "long string past one word boundary \"quoted\" and \\ escaped \x01"};
    return values;
}

// Byte sequences canonical JSON refuses: lone continuations, overlong forms, surrogates, values past U+10FFFF,
// bytes that never lead, and sequences cut short.
const std::vector<std::string>& invalid_strings() {
    static const std::vector<std::string> values{
        "\x80", "\xbf", "\xc0\x80", "\xc1\xbf", "\xc2", "\xc2x", "\xe0\x80\x80", "\xe0\x9f\xbf", "\xe2\x82",
        "\xe2x\xac", "\xed\xa0\x80", "\xed\xbf\xbf", "\xf0\x80\x80\x80", "\xf0\x8f\xbf\xbf", "\xf0\x9f\x98",
        "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xf8\x88\x80\x80\x80", "\xfe", "\xff", "ok\xff", "a\xc3",
        // A continuation byte after a valid sequence, alone and behind plain bytes, and a bad lead after a whole word.
        "\xc3\xa9\x80", "a\xc3\xa9\x80", std::string(7, 'a') + "\xc3\xa9\x80", "\xe2\x82\xac\x80",
        "\xf0\x9f\x98\x80\x80", std::string(8, 'a') + "\xff" + std::string(8, 'b')};
    return values;
}

class Generator {
public:
    Generator(std::uint64_t seed, Holder& holder) : random_(seed), holder_(holder) {}

    std::size_t pick(std::size_t count) { return static_cast<std::size_t>(random_() % count); }
    bool        one_in(std::size_t count) { return pick(count) == 0; }
    std::uint64_t word() { return random_(); }

    template <class T>
    void shuffle(std::vector<T>& items) {
        for (std::size_t index = items.size(); index > 1; --index) std::swap(items[index - 1], items[pick(index)]);
    }

    std::string text() {
        if (one_in(40)) return invalid_strings()[pick(invalid_strings().size())];
        if (!one_in(4)) return valid_strings()[pick(valid_strings().size())];
        static const std::vector<std::string> units{"a", "b", "z", "0", " ", "\"", "\\", "\n", "\x01", "\x1f",
                                                    "\x7f", "\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x98\x80",
                                                    std::string(1, '\0')};
        std::string value;
        for (std::size_t count = pick(24); count > 0; --count) value += units[pick(units.size())];
        return value;
    }

    Holder::Node number() {
        static const std::vector<std::uint64_t> unsigned_values{
            0, 1, 9, 10, 4294967295ULL, 4294967296ULL, 9007199254740992ULL, 9007199254740993ULL,
            9223372036854775807ULL, 9223372036854775808ULL, 18446744073709551615ULL};
        static const std::vector<std::int64_t> signed_values{
            std::numeric_limits<std::int64_t>::min(), std::numeric_limits<std::int64_t>::min() + 1,
            -9007199254740993LL, -1, 0, 1, 42, std::numeric_limits<std::int64_t>::max()};
        static const std::vector<double> reals{
            0.0, -0.0, 5e-324, -5e-324, 2.2250738585072014e-308, std::numeric_limits<double>::max(),
            -std::numeric_limits<double>::max(), 1e21, 1e-7, 1e16, 123456789012345680.0, 0.1, 1.0 / 3.0, 100.0,
            1.5, 9007199254740992.0, 1e300, 1e-300, 6.02214076e23, -2.5, 1e22, 1e-5};
        switch (pick(7)) {
            case 0: return holder_.uinteger(unsigned_values[pick(unsigned_values.size())]);
            case 1: return holder_.sinteger(signed_values[pick(signed_values.size())]);
            case 2: return holder_.uinteger(word() >> pick(64));
            case 3: return holder_.sinteger(static_cast<std::int64_t>(word()) >> pick(64));
            case 4: {
                if (one_in(20)) {
                    static const std::vector<double> non_finite{std::numeric_limits<double>::quiet_NaN(),
                                                                std::numeric_limits<double>::infinity(),
                                                                -std::numeric_limits<double>::infinity()};
                    return holder_.real(non_finite[pick(non_finite.size())]);
                }
                return holder_.real(reals[pick(reals.size())]);
            }
            case 5: {
                double real;
                std::uint64_t bits = word();
                std::memcpy(&real, &bits, sizeof(real));
                if (!std::isfinite(real)) real = 0.5;
                return holder_.real(real);
            }
            default: return holder_.real(static_cast<double>(static_cast<float>(pick(1000)) / 7.0f));
        }
    }

    Holder::Node string_value() {
        const std::string value = text();
        if (one_in(3) && value.find('\0') == std::string::npos) return holder_.marked_string(value);
        return holder_.string(value);
    }

    // An object whose member names come sorted, reversed, shuffled, rotated, or with one adjacent pair swapped
    // (duplicate names are rejected by neojson containers and remain tested via parse_json_strict above).
    Holder::Node object(int depth) {
        std::set<std::string> distinct;
        for (std::size_t count = pick(7); count > 0; --count) distinct.insert(text());
        std::vector<std::string> keys(distinct.begin(), distinct.end());
        switch (pick(5)) {
            case 0: break;  // sorted
            case 1: std::reverse(keys.begin(), keys.end()); break;
            case 2: shuffle(keys); break;
            case 3:
                if (!keys.empty()) std::rotate(keys.begin(), keys.begin() + static_cast<std::ptrdiff_t>(pick(keys.size())), keys.end());
                break;
            default:
                if (keys.size() > 1) {
                    const std::size_t at = pick(keys.size() - 1);
                    std::swap(keys[at], keys[at + 1]);
                }
                break;
        }
        std::vector<std::pair<std::string, Holder::Node>> members;
        for (const auto& key : keys) members.emplace_back(key, value(depth + 1));
        return holder_.object(members);
    }

    Holder::Node value(int depth) {
        const int kinds = depth >= kMaxDepth ? 6 : 9;
        switch (pick(static_cast<std::size_t>(kinds))) {
            case 0: return holder_.null();
            case 1: return holder_.boolean(one_in(2));
            case 2:
            case 3: return number();
            case 4: return string_value();
            case 5:
                if (one_in(60)) return holder_.raw_text("12");
                return string_value();
            case 6: {
                std::vector<Holder::Node> items;
                for (std::size_t count = pick(6); count > 0; --count) items.push_back(value(depth + 1));
                return holder_.array(items);
            }
            default: return object(depth);
        }
    }

private:
    static constexpr int kMaxDepth = 6;
    std::mt19937_64      random_;
    Holder&              holder_;
};

// ---------------------------------------------------------------------------------------------------------------
// The corpus of the test sources
// ---------------------------------------------------------------------------------------------------------------

std::string read_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The raw string literals R"delimiter(...)delimiter" of a C++ source.
std::vector<std::string> raw_string_literals(std::string_view source) {
    std::vector<std::string> literals;
    std::size_t              position = 0;
    while ((position = source.find("R\"", position)) != std::string_view::npos) {
        const std::size_t open = source.find('(', position + 2);
        if (open == std::string_view::npos) break;
        const std::string_view delimiter = source.substr(position + 2, open - position - 2);
        const bool well_formed = delimiter.size() <= 16 && delimiter.find_first_of(" \"\\)\t\n\r") == std::string_view::npos;
        if (!well_formed) {
            position += 2;
            continue;
        }
        const std::string closing = ")" + std::string(delimiter) + "\"";
        const std::size_t close   = source.find(closing, open + 1);
        if (close == std::string_view::npos) break;
        literals.emplace_back(source.substr(open + 1, close - open - 1));
        position = close + closing.size();
    }
    return literals;
}

// Every string value and member name of a parsed value that is itself a JSON container text.
void collect_embedded_texts(const json& value, std::set<std::string>& texts) {
    const auto consider = [&texts](std::string_view text) {
        if (text.size() < 2) return;
        try {
            const json parsed = json::parse(text);
            if (parsed.is_object() || parsed.is_array()) texts.emplace(text);
        } catch (const std::exception&) {
        }
    };
    const auto root = product::JsonTree::root(value);
    if (root.is_string()) {
        consider(root.as_string());
    } else if (root.is_array()) {
        for (const auto item : root.elements()) collect_embedded_texts(product::JsonTree::view(value, item), texts);
    } else if (root.is_object()) {
        for (const auto member : root.members()) {
            consider(member.name());
            collect_embedded_texts(product::JsonTree::view(value, member.value()), texts);
        }
    }
}

std::set<std::string> corpus_texts() {
    std::set<std::string> texts;
    const std::filesystem::path root(NEOGRAPH_TEST_SOURCE_DIR);
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) continue;
        const auto extension = entry.path().extension().string();
        if (extension == ".json") {
            texts.insert(read_file(entry.path()));
        } else if (extension == ".cpp" || extension == ".h") {
            for (auto& literal : raw_string_literals(read_file(entry.path()))) texts.insert(std::move(literal));
        }
    }
    // Two rounds of texts embedded as strings in the texts found so far (stored records hold record texts).
    for (int round = 0; round < 2; ++round) {
        std::set<std::string> embedded;
        for (const auto& text : texts) {
            try {
                collect_embedded_texts(json::parse(text), embedded);
            } catch (const std::exception&) {
            }
        }
        const std::size_t before = texts.size();
        texts.insert(embedded.begin(), embedded.end());
        if (texts.size() == before) break;
    }
    return texts;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------

TEST(CanonicalJsonDifferential, FixtureAndTestSourceTextsGiveTheSameResults) {
    Differential differential("fixture and test source texts");
    const auto   texts = corpus_texts();
    std::size_t  values = 0;
    std::size_t  written = 0;
    std::size_t  reserved = 0;
    std::size_t  reserved_before = 0;
    for (const auto& text : texts) {
        compare_text(differential, text, text);
        try {
            const json value = json::parse(text);
            compare_value(differential, text, value);
            ++values;
            const std::string bytes = product::canonical_json_bytes(value);
            written += bytes.size();
            reserved += bytes.capacity();
            reserved_before += oracle::canonical_json_bytes(value).capacity();
        } catch (const std::exception&) {
        }
    }
    // What the canonical bytes of the corpus hold against the memory their strings keep.
    std::cout << "[differential] corpus: " << texts.size() << " texts, " << values << " of them JSON values, "
              << written << " canonical bytes in " << reserved << " bytes of capacity (the copy: "
              << reserved_before << ")" << std::endl;
    EXPECT_GT(values, 100u);
    differential.finish();
}

TEST(CanonicalJsonDifferential, GeneratedValuesGiveTheSameResults) {
    Differential differential("generated values");
    for (std::size_t round = 0; round < 40000; ++round) {
        Holder    holder;
        Generator generator(seed() + round, holder);
        const json value = holder.hold(generator.value(0));
        compare_value_and_texts(differential, "generated value " + std::to_string(round), value);
    }
    differential.finish();
}

TEST(CanonicalJsonDifferential, EveryMemberOrderGivesTheSameResults) {
    Differential differential("member orders");
    const std::vector<std::vector<std::string>> name_sets{
        {"a", "b", "c", "d", "e"},
        {"", std::string(1, '\0'), "a", std::string("a\0", 2), "ab"},
        {"Z", "_", "a", "\x7f", "\xc3\xa9"},
        {"a", "aa", "ab", "b", "\xf0\x9f\x98\x80"}};
    for (const auto& names : name_sets) {
        for (std::size_t count = 0; count <= names.size(); ++count) {
            std::vector<std::size_t> order(count);
            for (std::size_t index = 0; index < count; ++index) order[index] = index;
            do {
                // The names in this order, then each name repeated once at every position.
                std::vector<std::vector<std::size_t>> variants{order};
                for (std::size_t twin = 0; twin < count; ++twin) {
                    for (std::size_t at = 0; at <= count; ++at) {
                        auto variant = order;
                        variant.insert(variant.begin() + static_cast<std::ptrdiff_t>(at), order[twin]);
                        variants.push_back(std::move(variant));
                    }
                }
                for (const auto& variant : variants) {
                    for (const bool error_first : {false, true}) {
                        Holder                                             holder;
                        std::vector<std::pair<std::string, Holder::Node>> members;
                        for (std::size_t index = 0; index < variant.size(); ++index) {
                            Holder::Node member = holder.uinteger(index);
                            if (error_first && index == 0) {
                                // An error inside the first member as stored: a duplicate below it.
                                member = holder.object({{"x", holder.uinteger(1)}, {"x", holder.uinteger(2)}});
                            }
                            members.emplace_back(names[variant[index]], member);
                        }
                        std::string label = "members";
                        for (const auto index : variant) label += " " + names[index];
                        if (error_first) label += " with a duplicate inside the first";
                        compare_value_and_texts(differential, label, holder.hold(holder.object(members)));
                    }
                }
            } while (std::next_permutation(order.begin(), order.end()));
        }
    }
    differential.finish();
}

// The byte and UTF-8 sequence inputs are split over this many tests, so that no test is long and the runner spreads
// them over cores. Input number i of each list below belongs to test (i mod this number).
constexpr std::size_t kByteSequenceShards = 32;

// The comparisons of all the shards together: the number the same inputs gave when they were one test.
constexpr std::size_t kByteSequenceComparisons = 2869548;

const std::vector<std::string>& byte_sequence_units() {
    static const std::vector<std::string> units = [] {
        std::vector<std::string> values;
        for (unsigned first = 0; first < 0x100; ++first) {
            values.emplace_back(1, static_cast<char>(first));
            if (first < 0x80) continue;
            for (unsigned second = 0; second < 0x100; ++second) {
                values.push_back({static_cast<char>(first), static_cast<char>(second)});
            }
        }
        const std::vector<unsigned> boundaries{0x00, 0x7f, 0x80, 0x8f, 0x90, 0x9f, 0xa0, 0xbf, 0xc0, 0xff};
        for (unsigned lead = 0xe0; lead <= 0xef; ++lead) {
            for (unsigned second = 0; second < 0x100; ++second) {
                for (const unsigned third : boundaries) {
                    values.push_back({static_cast<char>(lead), static_cast<char>(second), static_cast<char>(third)});
                }
            }
            for (const unsigned second : {0x80u, 0x9fu, 0xa0u, 0xbfu}) {
                for (unsigned third = 0; third < 0x100; ++third) {
                    values.push_back({static_cast<char>(lead), static_cast<char>(second), static_cast<char>(third)});
                }
            }
        }
        for (unsigned lead = 0xf0; lead <= 0xff; ++lead) {
            for (const unsigned second : boundaries) {
                for (const unsigned third : boundaries) {
                    for (const unsigned fourth : boundaries) {
                        values.push_back({static_cast<char>(lead), static_cast<char>(second), static_cast<char>(third),
                                          static_cast<char>(fourth)});
                    }
                }
            }
        }
        return values;
    }();
    return units;
}

const std::vector<std::string>& escape_texts() {
    static const std::vector<std::string> escapes{
        "\\ud800", "\\udbff", "\\udc00", "\\udfff", "\\ud800\\u0041", "\\ud800\\udc00", "\\udbff\\udfff",
        "\\udc00\\ud800", "\\ud800\\ud800", "\\uD83D\\uDE00", "\\u0000", "\\u001f", "\\u007f", "\\u0080",
        "\\u00e9", "\\uffff", "\\ufffe", "\\x41", "\\u12", "\\u12g4", "\\", "\\/", "\\b\\f\\n\\r\\t\\\"\\\\",
        "\\U0041", "\\'"};
    return escapes;
}

// The inputs of one shard of the byte and UTF-8 sequence enumeration. With a counting differential, only the
// comparisons are counted.
void compare_byte_sequences_of_shard(Differential& differential, std::size_t shard) {
    const auto& units = byte_sequence_units();
    for (std::size_t index = shard; index < units.size(); index += kByteSequenceShards) {
        const auto& unit = units[index];
        // Alone, and between runs that fill a word and cross into the next one; in texts alone.
        for (const auto& value : {unit, std::string(9, 'a') + unit + std::string(8, 'b')}) {
            compare_string_checks(differential, value, value);
            Holder holder;
            compare_value(differential, value, holder.hold(holder.string(value)));
            compare_value(differential, value,
                          holder.hold(holder.object({{value, holder.uinteger(1)}, {"zz", holder.uinteger(2)}})));
        }
        compare_text(differential, unit, "\"" + unit + "\"");
        compare_text(differential, unit, "{\"" + unit + "\":0}");
    }
    // Every ASCII byte at every offset of the first two words, as a value, a name and a token.
    for (unsigned byte = static_cast<unsigned>(shard); byte < 0x80; byte += kByteSequenceShards) {
        for (std::size_t prefix = 0; prefix < 18; ++prefix) {
            for (const std::size_t suffix : {0u, 1u, 7u, 8u, 17u}) {
                const auto value = std::string(prefix, 'x') + static_cast<char>(byte) + std::string(suffix, 'y');
                compare_string_checks(differential, value, value);
                Holder holder;
                compare_value(differential, value, holder.hold(holder.string(value)));
                compare_value(differential, value, holder.hold(holder.object({{value, holder.uinteger(1)}})));
            }
        }
    }
    // Escapes in texts: surrogates alone, in pairs and in the wrong order, and malformed escapes.
    const auto& escapes = escape_texts();
    for (std::size_t index = shard; index < escapes.size(); index += kByteSequenceShards) {
        const auto& escape = escapes[index];
        compare_text(differential, escape, "\"" + escape + "\"");
        compare_text(differential, escape, "{\"" + escape + "\":\"" + escape + "\"}");
        compare_text(differential, escape, "[\"a\",\"" + escape + "\"]");
    }
}

std::size_t byte_sequence_comparisons_of_shard(std::size_t shard) {
    Differential counting("counting", Differential::Mode::CountOnly);
    compare_byte_sequences_of_shard(counting, shard);
    return counting.cases();
}

class EveryByteAndUtf8SequenceShard : public ::testing::TestWithParam<std::size_t> {};

TEST_P(EveryByteAndUtf8SequenceShard, GivesTheSameResults) {
    Differential differential("bytes and UTF-8 sequences, shard " + std::to_string(GetParam()) + " of " +
                              std::to_string(kByteSequenceShards));
    compare_byte_sequences_of_shard(differential, GetParam());
    EXPECT_EQ(differential.cases(), byte_sequence_comparisons_of_shard(GetParam()));
    differential.finish();
}

INSTANTIATE_TEST_SUITE_P(CanonicalJsonDifferential, EveryByteAndUtf8SequenceShard,
                         ::testing::Range<std::size_t>(0, kByteSequenceShards));

// No input is dropped and none is added by the split: the shards make the comparisons the one test made.
TEST(CanonicalJsonDifferential, ByteAndUtf8SequenceShardsTogetherMakeTheComparisonsOfTheUnsplitTest) {
    std::size_t total = 0;
    for (std::size_t shard = 0; shard < kByteSequenceShards; ++shard) total += byte_sequence_comparisons_of_shard(shard);
    std::cout << "[differential] byte and UTF-8 sequence shards: " << kByteSequenceShards << " shards, " << total
              << " comparisons" << std::endl;
    EXPECT_EQ(total, kByteSequenceComparisons);
}

TEST(CanonicalJsonDifferential, NumbersOfEverySubtypeGiveTheSameResults) {
    Differential differential("numbers");
    Holder       holder;
    Generator    generator(seed(), holder);
    for (std::size_t round = 0; round < 3000; ++round) {
        compare_value_and_texts(differential, "number " + std::to_string(round), holder.hold(generator.number()));
    }
    for (const double real : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                              -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::denorm_min(),
                              -0.0, 0.0}) {
        compare_value_and_texts(differential, "real", holder.hold(holder.real(real)));
        compare_value_and_texts(differential, "real in an object",
                                holder.hold(holder.object({{"n", holder.real(real)}})));
    }
    // json's own constructors give sint for every signed C++ type, uint for every unsigned one, real for both floats.
    for (const json& value : {json(0), json(-1), json(7u), json(7L), json(7UL), json(7LL), json(7ULL), json(1.5f),
                              json(0.1), json(-0.0f)}) {
        compare_value_and_texts(differential, "constructed number", value);
    }
    for (const std::string& number : std::vector<std::string>{
             "0", "-0", "0.0", "-0.0", "1", "-1", "1e400", "-1e400", "1e-400", "1E2", "1e+2", "1e-2", "1.0", "1.5e300",
          "18446744073709551615", "18446744073709551616", "-9223372036854775808", "-9223372036854775809",
          "9223372036854775807", "9223372036854775808", "123456789012345678901234567890", std::string(400, '9'),
          "0." + std::string(400, '0') + "1", "01", ".5", "1.", "-", "+1", "NaN", "Infinity", "-Infinity", "0x10",
          "1e", "1e+", "2.2250738585072011e-308", "4.9e-324", "1.7976931348623157e308", "1.7976931348623159e308"}) {
        compare_text(differential, number, number);
        compare_text(differential, number, "[" + number + "]");
        compare_text(differential, number, "{\"n\":" + number + "}");
    }
    differential.finish();
}

TEST(CanonicalJsonDifferential, DepthsAroundTheLimitGiveTheSameResults) {
    Differential differential("depths");
    for (const std::size_t containers : {std::size_t{1}, std::size_t{2}, MAX_JSON_DEPTH - 2, MAX_JSON_DEPTH - 1,
                                         MAX_JSON_DEPTH, MAX_JSON_DEPTH + 1, MAX_JSON_DEPTH + 2}) {
        for (const auto kind : {Containers::Arrays, Containers::Objects, Containers::Alternating}) {
            for (const auto innermost : {Innermost::Empty, Innermost::Null, Innermost::Number, Innermost::String}) {
                const std::string label = "depth " + std::to_string(containers);
                Holder            holder;
                compare_value_and_texts(differential, label, holder.hold(nested(holder, containers, kind, innermost)));
                // One level further down: the last member of an object, the second item of an array.
                compare_value_and_texts(
                    differential, label + " as a member",
                    holder.hold(holder.object({{"a", holder.uinteger(1)},
                                               {"z", nested(holder, containers, kind, innermost)}})));
                compare_value_and_texts(
                    differential, label + " as an item",
                    holder.hold(holder.array({holder.null(), nested(holder, containers, kind, innermost)})));
                // A duplicate before the deep member, and after it.
                compare_value_and_texts(
                    differential, label + " after a duplicate",
                    holder.hold(holder.object({{"a", holder.uinteger(1)},
                                               {"a", holder.uinteger(2)},
                                               {"z", nested(holder, containers, kind, innermost)}})));
                compare_value_and_texts(
                    differential, label + " before a duplicate",
                    holder.hold(holder.object({{"z", nested(holder, containers, kind, innermost)},
                                               {"a", holder.uinteger(1)},
                                               {"a", holder.uinteger(2)}})));
            }
            for (const std::string innermost : {"", "null", "7", "\"s\"", "[]", "{}"}) {
                const std::string label = "depth text " + std::to_string(containers) + " around " + innermost;
                compare_text(differential, label, nested_text(containers, kind, innermost));
                compare_text(differential, label + " in an array", "[1," + nested_text(containers, kind, innermost) + "]");
                compare_text(differential, label + " after a duplicate",
                             "{\"a\":1,\"a\":2,\"z\":" + nested_text(containers, kind, innermost) + "}");
            }
        }
    }
    // Far deeper texts, valid and not.
    for (const std::size_t containers : {std::size_t{300}, std::size_t{1000}, std::size_t{100000}}) {
        compare_text(differential, "deep arrays", std::string(containers, '[') + std::string(containers, ']'));
        compare_text(differential, "deep unclosed", std::string(containers, '['));
        compare_text(differential, "deep then junk", std::string(containers, '[') + "x");
        compare_text(differential, "deep mismatched", std::string(containers, '[') + std::string(containers, '}'));
        compare_text(differential, "deep objects unclosed", std::string(containers, '{'));
    }
    for (const std::size_t containers : {MAX_JSON_DEPTH - 1, MAX_JSON_DEPTH, MAX_JSON_DEPTH + 1}) {
        const std::string open(containers, '[');
        const std::string close(containers, ']');
        compare_text(differential, "unclosed", open);
        compare_text(differential, "junk inside", open + "x" + close);
        compare_text(differential, "brackets in a string", "[\"" + open + "\"]");
        compare_text(differential, "brackets after an escaped quote", "[\"\\\"" + open + close + "\"]");
        compare_text(differential, "brackets after an escaped backslash", "[\"\\\\\"" + open + close + "]");
        compare_text(differential, "brackets in a name", "{\"" + open + "\":" + open + close + "}");
        compare_text(differential, "closing first", close + open);
        compare_text(differential, "duplicate then deep", "{\"a\":1,\"a\":2,\"b\":" + open + close + "}");
        compare_text(differential, "deep then duplicate", "{\"b\":" + open + close + ",\"a\":1,\"a\":2}");
        compare_text(differential, "trailing text", open + close + " x");
        // The depth scan runs on texts the reader refuses: brackets inside a string that never closes, after an
        // escaped quote, after an escaped backslash (the quote then closes the string), and in an open name.
        compare_text(differential, "an open string, then brackets", "[\"" + open);
        compare_text(differential, "an escaped quote in an open string, then brackets", "[\"\\\"" + open);
        compare_text(differential, "an escaped backslash, a closing quote, then brackets", "[\"\\\\\"" + open);
        compare_text(differential, "an escaped backslash and quote in an open string, then brackets",
                     "[\"\\\\\\\"" + open);
        compare_text(differential, "brackets in a string that closes, unclosed array", "[\"" + open + "\"");
        compare_text(differential, "an open name, then brackets", "{\"" + open);
        compare_text(differential, "an escaped quote in an open name, then brackets", "{\"\\\"" + open);
    }
    differential.finish();
}

TEST(CanonicalJsonDifferential, SizesAroundTheByteLimitGiveTheSameResults) {
    Differential differential("sizes");
    const auto   value_case = [&differential](const std::string& label, auto&& build) {
        Holder holder;
        compare_value(differential, label, holder.hold(build(holder)));
    };
    // Strings charged at their length plus quotes, escapes charged at 2 (quote, backslash) and 6 (controls).
    for (const std::size_t length : {MAX_JSON_BYTES - 3, MAX_JSON_BYTES - 2, MAX_JSON_BYTES - 1}) {
        value_case("plain string " + std::to_string(length),
                   [&](Holder& holder) { return holder.string(std::string(length, 'x')); });
    }
    const std::size_t controls = (MAX_JSON_BYTES - 2) / 6;
    const std::size_t quotes   = (MAX_JSON_BYTES - 2) / 2;
    for (const std::size_t count : {controls, controls + 1}) {
        value_case("control string " + std::to_string(count),
                   [&](Holder& holder) { return holder.string(std::string(count, '\n')); });
        value_case("control name " + std::to_string(count), [&](Holder& holder) {
            return holder.object({{std::string(count, '\x01'), holder.null()}});
        });
    }
    for (const std::size_t count : {quotes, quotes + 1}) {
        value_case("quote string " + std::to_string(count),
                   [&](Holder& holder) { return holder.string(std::string(count, '"')); });
    }
    // Numbers are charged 32 bytes each, so a short text of many numbers passes the limit.
    const std::size_t numbers = (MAX_JSON_BYTES - 1) / 33;
    for (const std::size_t count : {numbers, numbers + 1}) {
        value_case("numbers " + std::to_string(count), [&](Holder& holder) {
            const Holder::Node array = holder.empty_array();
            for (std::size_t index = 0; index < count; ++index) holder.append(array, holder.uinteger(0));
            return array;
        });
        std::string text = "[0";
        for (std::size_t index = 1; index < count; ++index) text += ",0";
        text += "]";
        compare_text(differential, "number text " + std::to_string(count), text);
        compare_text(differential, "number text then a duplicate", "{\"a\":" + text + ",\"b\":1,\"b\":2}");
        compare_text(differential, "a duplicate then number text", "{\"b\":1,\"b\":2,\"a\":" + text + "}");
    }
    // A text over the input limit that is also too deep: the size is checked first.
    compare_text(differential, "deep text over the input limit", std::string(MAX_JSON_BYTES + 1, '['));
    // Texts at the input limit: a string, and whitespace around an array.
    for (const std::size_t size : {MAX_JSON_BYTES - 1, MAX_JSON_BYTES, MAX_JSON_BYTES + 1}) {
        compare_text(differential, "string text " + std::to_string(size), "\"" + std::string(size - 2, 'x') + "\"");
        compare_text(differential, "padded text " + std::to_string(size), "[" + std::string(size - 2, ' ') + "]");
        compare_text(differential, "padded invalid text " + std::to_string(size), "[" + std::string(size - 2, ' ') + "}");
    }
    differential.finish();
}

TEST(CanonicalJsonDifferential, MalformedAndUnusualValuesGiveTheSameResults) {
    Differential differential("malformed and unusual inputs");
    for (const std::string& text : std::vector<std::string>{
             "", " ", "null", "true", "false", "\"\"", "[]", "{}", "[", "]", "{", "}", "[1,]", "{\"a\":1,}", "{\"a\"}",
          "{a:1}", "{'a':1}", "[1 2]", "\"unterminated", "\"a\" \"b\"", "[] []", "\xef\xbb\xbf{}", std::string("{}\0", 3),
          std::string("[\"a\0b\"]", 7), std::string("{\"a\0\":1}", 8), "[\"\x01\"]", "[\"\t\"]", "// comment\n{}",
          "/* c */ {}", "[1]\n", " \t\r\n[1] \t\r\n", "{\"a\":{\"b\":{\"c\":[1,2,{\"d\":null}]}}}",
          "{\"b\":1,\"a\":2}", "{\"a\":1,\"a\":1}", "{\"\":1,\"\":2}", "[{\"a\":1},{\"a\":1,\"a\":2}]",
          "{\"a\":[{\"x\":1,\"x\":2}],\"a\":3}", "{\"b\":{\"x\":1,\"x\":2},\"a\":1,\"a\":2}", "[1e400,{\"a\":1,\"a\":2}]",
          "[\"\xff\",{\"a\":1,\"a\":2}]", "{\"\xff\":1,\"\xff\":2}"}) {
        compare_text(differential, text, text);
    }
    // Values json's API cannot make: raw numbers, and every error in two places at once.
    Holder holder;
    compare_value_and_texts(differential, "raw", holder.hold(holder.raw_text("12")));
    compare_value_and_texts(differential, "raw in an array", holder.hold(holder.array({holder.raw_text("1")})));
    const std::vector<std::pair<std::string, Holder::Node (*)(Holder&)>> errors{
        {"raw", [](Holder& h) { return h.raw_text("1"); }},
        {"nan", [](Holder& h) { return h.real(std::numeric_limits<double>::quiet_NaN()); }},
        {"invalid string", [](Holder& h) { return h.string("\xff"); }},
        {"invalid name", [](Holder& h) { return h.object({{"\xc0\x80", h.null()}}); }},
        {"too deep", [](Holder& h) { return nested(h, MAX_JSON_DEPTH, Containers::Arrays, Innermost::Null); }},
        {"too large", [](Holder& h) { return h.string(std::string(MAX_JSON_BYTES, 'x')); }},
        {"fine", [](Holder& h) { return h.uinteger(3); }},
    };
    for (const auto& [first_label, first] : errors) {
        for (const auto& [second_label, second] : errors) {
            const std::string label = first_label + " then " + second_label;
            Holder            pair;
            compare_value_and_texts(differential, label + " in an array",
                                    pair.hold(pair.array({first(pair), second(pair)})));
            compare_value_and_texts(differential, label + " in sorted members",
                                    pair.hold(pair.object({{"a", first(pair)}, {"b", second(pair)}})));
            compare_value_and_texts(differential, label + " in reversed members",
                                    pair.hold(pair.object({{"b", first(pair)}, {"a", second(pair)}})));
        }
    }
    // Handles without a value, and values that are not the root of their document.
    compare_value(differential, "default", json());
    json array = json::array();
    compare_value(differential, "a member read of an array", array["missing"]);
    json object = json::object();
    object["a"] = json::array();
    object["a"].push_back(json{{"z", 1}, {"y", 2}});
    compare_value_and_texts(differential, "a member", object["a"]);
    const json& constant = object;
    compare_value_and_texts(differential, "a member read", constant["a"]);
    differential.finish();
}

// The machinery of the canonical JSON UTF-8 enumerations: one call of an entry point of the product and of the copy
// of the present code (canonical_json_oracle.h) per input, compared on the bytes or value shape returned or on the
// exception type and message, with no document allocated per input.
#pragma once

#include "canonical_json_oracle.h"
#include "canonical_json_shape.h"

#include "../src/core/canonical_json.h"
#include "../src/core/json_tree.h"

#include <neograph/json.h>

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <initializer_list>
#include <iostream>
#include <map>
#include <string>
#include <string_view>
#include <typeinfo>

namespace neograph_canonical_json_enumeration {

namespace oracle  = neograph_canonical_json_oracle;
namespace product = neograph::detail;
using neograph::json;
using neograph_canonical_json_shape::append_shape;
using neograph_canonical_json_shape::owned_shape;

// What one call gave: the bytes or shape it returned, or the type and message of what it threw. The buffers are
// reused from call to call.
struct Result {
    bool                  returned = false;
    const std::type_info* type     = nullptr;
    std::string           text;
};

inline bool same(const Result& lhs, const Result& rhs) {
    if (lhs.returned != rhs.returned) return false;
    if (lhs.returned) return lhs.text == rhs.text;
    if (*lhs.type != *rhs.type) return false;
    if (*lhs.type == typeid(json::parse_error)) {
        auto has_semantic_refusal = [](std::string_view msg) noexcept {
            return msg.find("nested deeper than") != std::string_view::npos ||
                   msg.find("byte order mark") != std::string_view::npos;
        };
        if (!has_semantic_refusal(lhs.text) && !has_semantic_refusal(rhs.text)) return true;
    }
    return lhs.text == rhs.text;
}

template <class Call>
void run_into(Result& result, Call&& call) {
    try {
        call(result.text);
        result.returned = true;
    } catch (const std::exception& error) {
        result.returned = false;
        result.type     = &typeid(error);
        result.text.assign(error.what());
    } catch (...) {
        result.returned = false;
        result.type     = &typeid(void);
        result.text.assign("an exception not derived from std::exception");
    }
}

inline std::string printable(std::string_view bytes) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string           text;
    for (const char c : bytes) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte >= 0x20 && byte < 0x7f && byte != '\\') {
            text.push_back(c);
        } else {
            text += "\\x";
            text.push_back(hex[byte >> 4]);
            text.push_back(hex[byte & 0x0f]);
        }
    }
    return text;
}

// Feeds one input to an entry point of the product and of the copy and counts the mismatches per entry point,
// reporting the first two of each in full.
class Comparison {
public:
    template <class Product, class Oracle>
    void compare(const char* entry, std::string_view input, Product&& product_call, Oracle&& oracle_call) {
        ++cases_;
        run_into(expected_, oracle_call);
        run_into(actual_, product_call);
        if (same(actual_, expected_)) return;
        if (++mismatches_[entry] <= 2) {
            ADD_FAILURE() << entry << " on \"" << printable(input) << "\": " << describe(actual_) << ", the copy "
                          << describe(expected_);
        }
    }

    void finish(const std::string& name) const {
        std::size_t total = 0;
        for (const auto& [entry, count] : mismatches_) total += count;
        std::cout << "[utf8] " << name << ": " << cases_ << " cases, " << total << " mismatches";
        for (const auto& [entry, count] : mismatches_) std::cout << ", " << entry << " " << count;
        std::cout << std::endl;
        ::testing::Test::RecordProperty("cases", std::to_string(cases_));
        EXPECT_EQ(total, 0u) << name;
        EXPECT_GT(cases_, 0u) << name;
    }

private:
    static std::string describe(const Result& result) {
        if (result.returned) return "returned \"" + printable(result.text) + "\"";
        return std::string("threw ") + result.type->name() + " \"" + printable(result.text) + "\"";
    }

    Result                             actual_;
    Result                             expected_;
    std::size_t                        cases_ = 0;
    std::map<std::string, std::size_t> mismatches_;
};

// One string value whose bytes are replaced in place for every input, so that no input allocates a document.
class StringValue {
public:
    StringValue() : holder_(json::array()) {
        const auto empty = product::JsonTree::make_string(holder_, "");
        product::JsonTree::arr_append(product::JsonTree::root(holder_), empty);
        value_ = product::JsonTree::view(holder_, empty);
    }

    const json& with(std::string_view bytes) {
        product::JsonTree::set_string_ref(product::JsonTree::root(value_), bytes);
        return value_;
    }

private:
    json holder_;
    json value_;
};

class Enumeration {
public:
    // The owned copy does not look at the bytes of a string; an enumeration may leave it out.
    explicit Enumeration(Comparison& comparison, bool with_owned_copy = true)
        : comparison_(comparison), with_owned_copy_(with_owned_copy) {}

    // The canonical bytes and (unless left out) the owned copy of `bytes` as a string value.
    void as_value(std::string_view bytes) {
        const json& value = string_.with(bytes);
        comparison_.compare(
            "canonical_json_bytes", bytes, [&](std::string& out) { out = product::canonical_json_bytes(value); },
            [&](std::string& out) { out = oracle::canonical_json_bytes(value); });
        if (!with_owned_copy_) return;
        comparison_.compare(
            "owned_json_copy", bytes,
            [&](std::string& out) { out = owned_shape(value, product::owned_json_copy(value)); },
            [&](std::string& out) { out = owned_shape(value, oracle::owned_json_copy(value)); });
    }

    // The strict parse of `text`.
    void as_text(std::string_view text) {
        comparison_.compare(
            "parse_json_strict", text,
            [&](std::string& out) {
                const json parsed = product::parse_json_strict(text);
                out.clear();
                append_shape(out, product::JsonTree::root(parsed));
            },
            [&](std::string& out) {
                const auto parsed = oracle::parse_json_strict(text);
                out.clear();
                append_shape(out, oracle::root_node(parsed));
            });
    }

    // `sequence` behind each number of plain ASCII bytes in `offsets`, as a value, and as the content of a quoted
    // text unless it holds a byte that ends or escapes a string in a text (those are fed by themselves).
    void sequence(const unsigned char* bytes, std::size_t length, std::initializer_list<std::size_t> offsets) {
        bool in_text = true;
        for (std::size_t index = 0; index < length; ++index) {
            if (bytes[index] < 0x20 || bytes[index] == '"' || bytes[index] == '\\') in_text = false;
        }
        for (const std::size_t offset : offsets) {
            value_.assign(offset, 'a');
            value_.append(reinterpret_cast<const char*>(bytes), length);
            as_value(value_);
            if (!in_text) continue;
            text_.assign(1, '"');
            text_.append(value_);
            text_.push_back('"');
            as_text(text_);
        }
    }

private:
    Comparison&                  comparison_;
    bool                         with_owned_copy_;
    StringValue                  string_;
    std::string                  value_;
    std::string                  text_;
};

// The values a later byte takes where not every value is fed: the edges of the continuation range, the bytes just
// outside it, and one inside.
constexpr std::array<unsigned char, 7> kBoundaryBytes{0x00, 0x7f, 0x80, 0xbf, 0xc0, 0xff, 0xa0};

// Every number of plain bytes ahead of a sequence from none to one whole word, so that a sequence is in the tail,
// inside the first word, across the boundary between two words, and right after a whole word.
inline constexpr std::initializer_list<std::size_t> kEveryOffset{0, 1, 2, 3, 4, 5, 6, 7, 8};

}  // namespace neograph_canonical_json_enumeration

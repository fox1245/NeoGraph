#include "../src/core/canonical_json.h"
#include "fixtures/canonical_json_golden_vectors.h"

#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <random>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
using neograph::json;
using neograph::detail::canonical_json_bytes;
using neograph::detail::parse_json_strict;

std::string reference_escape(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "\"";
    for (const unsigned char c : value) {
        switch (c) {
            case '"': result += "\\\""; break;
            case '\\': result += "\\\\"; break;
            case '\b': result += "\\b"; break;
            case '\f': result += "\\f"; break;
            case '\n': result += "\\n"; break;
            case '\r': result += "\\r"; break;
            case '\t': result += "\\t"; break;
            default:
                if (c < 0x20) {
                    result += "\\u00";
                    result += hex[c >> 4];
                    result += hex[c & 15];
                } else result += static_cast<char>(c);
        }
    }
    return result + '"';
}

// The json-handle walk canonical_json_bytes used before #469, kept as the
// oracle for its yyjson walk. Floats go through the library: their encoding
// did not change.
void oracle_append(std::string& out, const json& value) {
    if (value.is_null()) {
        out += "null";
    } else if (value.is_boolean()) {
        out += value.get<bool>() ? "true" : "false";
    } else if (value.is_number_unsigned()) {
        out += std::to_string(value.get<unsigned long long>());
    } else if (value.is_number_integer()) {
        out += std::to_string(value.get<long long>());
    } else if (value.is_number_float()) {
        out += canonical_json_bytes(json(value.get<double>()));
    } else if (value.is_string()) {
        out += reference_escape(value.get<std::string>());
    } else if (value.is_array()) {
        out += '[';
        bool first = true;
        for (const auto element : value) {
            if (!first) out += ',';
            first = false;
            oracle_append(out, element);
        }
        out += ']';
    } else {
        std::vector<std::pair<std::string, json>> fields;
        for (const auto& [key, child] : value.items()) fields.emplace_back(key, child);
        std::sort(fields.begin(), fields.end(),
                  [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
        out += '{';
        bool first = true;
        for (const auto& [key, child] : fields) {
            if (!first) out += ',';
            first = false;
            out += reference_escape(key);
            out += ':';
            oracle_append(out, child);
        }
        out += '}';
    }
}

std::string oracle(const json& value) {
    std::string out;
    oracle_append(out, value);
    return out;
}

// Keys and strings share prefixes, need escapes, mix scripts and sort by byte
// above 0x7f, where signed and unsigned char order differ.
const std::vector<std::string>& sample_strings() {
    static const std::vector<std::string> values{
        "", "a", "ab", "a\"b", "a\\b", "line\nbreak", "tab\tend", "\x01" "ctl", "\x1f",
        "z", "Z", "_", "\xc3\xa9", "\xe2\x82\xac", "\xf0\x9f\x98\x80", "\xea\xb0\x80",
        "\xe6\x97\xa5\xe6\x9c\xac", "a\xc3\xa9", "long string past one word boundary"};
    return values;
}

json random_value(std::mt19937_64& random, int depth) {
    const auto& strings = sample_strings();
    const auto  pick    = [&](std::size_t n) { return static_cast<std::size_t>(random() % n); };
    const auto  kind    = depth >= 5 ? pick(7) : pick(9);
    switch (kind) {
        case 0: return json(nullptr);
        case 1: return json(random() % 2 == 0);
        case 2: return json(static_cast<long long>(random()) >> pick(64));
        case 3: return json(static_cast<unsigned long long>(random()) >> pick(64));
        case 4: {
            static const std::array<double, 9> doubles{0.0,   -0.0,   0.1,     -2.5,
                                                       1e300, 1e-300, 123.456, 6.02214076e23,
                                                       -1.0 / 3.0};
            return json(doubles[pick(doubles.size())]);
        }
        case 5: return json(static_cast<int>(random()));
        case 6: return json(strings[pick(strings.size())]);
        case 7: {
            auto array = json::array();
            for (std::size_t index = pick(5); index > 0; --index)
                array.push_back(random_value(random, depth + 1));
            return array;
        }
        default: {
            auto object = json::object();
            for (std::size_t index = pick(6); index > 0; --index)
                object[strings[pick(strings.size())]] = random_value(random, depth + 1);
            return object;
        }
    }
}
}

TEST(CanonicalJsonTest, AsciiAndEscapeBytesMatchScalarOracleAcrossWordBoundaries) {
    for (unsigned c = 0; c < 128; ++c) {
        for (std::size_t prefix = 0; prefix < 24; ++prefix) {
            for (std::size_t suffix : {0U, 1U, 7U, 8U, 17U}) {
                const auto value = std::string(prefix, 'x') + static_cast<char>(c) + std::string(suffix, 'y');
                ASSERT_EQ(canonical_json_bytes(json(value)), reference_escape(value))
                    << "byte=" << c << " prefix=" << prefix << " suffix=" << suffix;
            }
        }
    }
}

TEST(CanonicalJsonTest, UnicodeAndEscapesMatchScalarOracleAcrossWordBoundaries) {
    const std::array<std::string, 7> units{
        "\xc2\x80", "\xdf\xbf", "\xe0\xa0\x80", "\xed\x9f\xbf",
        "\xed\x95\x9c\xea\xb8\x80", "\xf0\x9f\x98\x80", "\xf4\x8f\xbf\xbf"};
    for (const auto& unit : units) {
        for (std::size_t prefix = 0; prefix < 24; ++prefix) {
            const auto value = std::string(prefix, 'a') + unit + "\"\\\n" + unit + std::string(25, 'z');
            EXPECT_EQ(canonical_json_bytes(json(value)), reference_escape(value));
            const auto object = json{{value, value}, {"plain", "value"}};
            const auto encoded = canonical_json_bytes(object);
            EXPECT_EQ(canonical_json_bytes(neograph::detail::parse_json_strict(encoded)), encoded);
        }
    }
}

TEST(CanonicalJsonTest, MixedUnicodeCorpusMatchesIndependentEscaping) {
    const std::array<std::string, 8> tokens{
        "\xed\x95\x9c", "\xf0\x9f\x98\x80", "\xc2\xa0", "\xe2\x80\xa8",
        "\"", "\\", "\n", std::string(1, '\0')};
    std::uint32_t random = 0x519712u;
    for (std::size_t case_id = 0; case_id < 4096; ++case_id) {
        std::string value;
        for (std::size_t i = 0; i < case_id % 127; ++i) {
            random ^= random << 13; random ^= random >> 17; random ^= random << 5;
            if ((random & 15) < 8) value += tokens[random & 7];
            else value += static_cast<char>(random & 127);
        }
        ASSERT_EQ(canonical_json_bytes(json(value)), reference_escape(value)) << case_id;
    }
}

TEST(CanonicalJsonTest, InvalidUtf8CannotHideAfterAsciiWords) {
    const std::vector<std::string> invalid{
        "\x80", "\xbf", "\xc0\x80", "\xc1\xbf", "\xc2", "\xc2x",
        "\xe0\x80\x80", "\xe2\x82", "\xe2x\xac", "\xed\xa0\x80",
        "\xf0\x80\x80\x80", "\xf0\x9f\x98", "\xf4\x90\x80\x80", "\xf5\x80\x80\x80", "\xff"};
    for (const auto& bytes : invalid) {
        for (std::size_t prefix = 0; prefix < 24; ++prefix) {
            const auto value = std::string(prefix, 'a') + bytes + "suffix";
            EXPECT_THROW((void)canonical_json_bytes(json(value)), std::invalid_argument);
            const auto unaligned = "x" + value;
            EXPECT_THROW(neograph::detail::validate_utf8(std::string_view(unaligned).substr(1)),
                         std::invalid_argument);
        }
    }
}

TEST(CanonicalJsonTest, ShortAndUnalignedUtf8ViewsStayWithinBounds) {
    for (std::size_t offset = 0; offset < 16; ++offset) {
        for (std::size_t length = 0; length < 33; ++length) {
            const std::string buffer(offset + length, 'x');
            const auto view = std::string_view(buffer).substr(offset);
            EXPECT_NO_THROW(neograph::detail::validate_utf8(view));
            EXPECT_EQ(canonical_json_bytes(json(std::string(view))), reference_escape(view));
        }
    }
}

TEST(CanonicalJsonTest, ConservativeMaterializedLimitIsUnchanged) {
    constexpr std::size_t maximum = 16u * 1024u * 1024u;
    EXPECT_EQ(canonical_json_bytes(json(std::string(maximum - 2, 'x'))).size(), maximum);
    EXPECT_THROW((void)canonical_json_bytes(json(std::string(maximum - 1, 'x'))), std::invalid_argument);
    const std::size_t controls = (maximum - 2) / 6;
    EXPECT_NO_THROW((void)canonical_json_bytes(json(std::string(controls, '\n'))));
    EXPECT_THROW((void)canonical_json_bytes(json(std::string(controls + 1, '\n'))), std::invalid_argument);
}

TEST(CanonicalJsonTest, YyjsonWalkMatchesJsonHandleWalkOnRandomTrees) {
    std::mt19937_64 random(469);
    for (int round = 0; round < 2000; ++round) {
        const auto value = random_value(random, 0);
        const auto bytes = canonical_json_bytes(value);
        ASSERT_EQ(bytes, oracle(value)) << "round " << round;
        // Canonical bytes parse back to themselves.
        ASSERT_EQ(canonical_json_bytes(parse_json_strict(bytes)), bytes) << "round " << round;
    }
}

TEST(CanonicalJsonTest, ParsedNumbersKeepTheirIntegerAndFloatEncodings) {
    const std::string text =
        R"({"big":18446744073709551615,"min":-9223372036854775808,"neg":-1,"one":1,)"
        R"("real":1.5,"zero":0})";
    EXPECT_EQ(canonical_json_bytes(json::parse(text)), text);
    EXPECT_EQ(canonical_json_bytes(json::parse(text)), oracle(json::parse(text)));
}

TEST(CanonicalJsonTest, DuplicateMembersAreReportedInWalkOrder) {
    // A duplicate inside an earlier member is found before a later duplicate.
    const auto value = json::parse(R"({"b":{"x":1,"x":2},"a":1,"a":2})");
    try {
        (void)parse_json_strict(R"({"b":{"x":1,"x":2},"a":1,"a":2})");
        FAIL() << "duplicate fields were accepted";
    } catch (const std::invalid_argument& error) {
        EXPECT_NE(std::string(error.what()).find("duplicate object field 'x'"), std::string::npos)
            << error.what();
    }
    // Parsed containers keep only the last member per duplicate key.
    EXPECT_EQ(canonical_json_bytes(value), R"({"a":2,"b":{"x":2}})");
}

TEST(CanonicalJsonTest, NestingDepthLimitIsUnchanged) {
    auto nested = [](int depth) {
        auto value = json::array();
        for (int level = 1; level < depth; ++level) {
            auto outer = json::array();
            outer.push_back(std::move(value));
            value = std::move(outer);
        }
        return value;
    };
    EXPECT_NO_THROW((void)canonical_json_bytes(nested(256)));
    EXPECT_THROW((void)canonical_json_bytes(nested(257)), std::invalid_argument);
    auto object = json::object();
    object["inner"] = nested(256);
    EXPECT_THROW((void)canonical_json_bytes(object), std::invalid_argument);
}

TEST(CanonicalJsonTest, InvalidUtf8InANestedKeyIsRejected) {
    auto inner = json::object();
    inner[std::string("ok\xff")] = 1;
    auto value = json::object();
    value["outer"] = inner;
    EXPECT_THROW((void)canonical_json_bytes(value), std::invalid_argument);
}

// A text assembled from canonical parts, checked as the strict parser reads the whole of it: the check accepts a text
// exactly when the parser does, at the parser's bound and on either side of it, for each way a text reaches a limit.
namespace {
using neograph::detail::validate_canonical_json_text_limits;

bool text_check_accepts(const std::string& text) {
    try {
        validate_canonical_json_text_limits(text);
        return true;
    } catch (const std::invalid_argument&) {
        return false;
    }
}

bool strict_parser_accepts(const std::string& text) {
    try {
        (void)parse_json_strict(text);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::string repeated(std::string_view part, std::size_t count, std::string_view separator = {}) {
    std::string out;
    out.reserve(count * (part.size() + separator.size()));
    for (std::size_t i = 0; i < count; ++i) {
        if (i != 0) out += separator;
        out += part;
    }
    return out;
}

template <class Make>
void expect_agreement_around_the_parsers_bound(Make make, std::size_t low, std::size_t high) {
    ASSERT_TRUE(strict_parser_accepts(make(low)));
    ASSERT_FALSE(strict_parser_accepts(make(high)));
    while (high - low > 1) {
        const std::size_t middle = low + (high - low) / 2;
        (strict_parser_accepts(make(middle)) ? low : high) = middle;
    }
    for (const std::size_t size : {low - 1, low, high}) {
        SCOPED_TRACE(size);
        EXPECT_EQ(text_check_accepts(make(size)), strict_parser_accepts(make(size)));
    }
}
}  // namespace

TEST(CanonicalJsonTextLimits, TheDepthOfAScalarAtTheBottomIsCountedAsTheParserCountsIt) {
    for (const std::string_view leaf : {"1", "-1.5e3", "true", "false", "null", "\"x\""}) {
        SCOPED_TRACE(std::string(leaf));
        expect_agreement_around_the_parsers_bound(
            [&](std::size_t levels) { return std::string(levels, '[') + std::string(leaf) + std::string(levels, ']'); },
            1, 2 * neograph::detail::MAX_JSON_DEPTH);
    }
}

TEST(CanonicalJsonTextLimits, TheDepthOfAnEmptyContainerOrAMemberIsCountedAsTheParserCountsIt) {
    expect_agreement_around_the_parsers_bound(
        [](std::size_t levels) { return std::string(levels, '[') + std::string(levels, ']'); }, 1,
        2 * neograph::detail::MAX_JSON_DEPTH);
    expect_agreement_around_the_parsers_bound(
        [](std::size_t levels) { return repeated("{\"a\":", levels) + "{}" + std::string(levels, '}'); }, 1,
        2 * neograph::detail::MAX_JSON_DEPTH);
    expect_agreement_around_the_parsers_bound(
        [](std::size_t levels) { return repeated("{\"a\":", levels) + "[0,{\"b\":\"c\"}]" + std::string(levels, '}'); },
        1, 2 * neograph::detail::MAX_JSON_DEPTH);
}

TEST(CanonicalJsonTextLimits, ManySmallNumbersAreChargedAsTheParserChargesThem) {
    for (const std::string_view number : {"1", "-12", "0.5"}) {
        SCOPED_TRACE(std::string(number));
        expect_agreement_around_the_parsers_bound(
            [&](std::size_t count) { return "{\"m\":[" + repeated(number, count, ",") + "],\"z\":\"end\"}"; }, 1,
            neograph::detail::MAX_JSON_BYTES / 8);
    }
}

TEST(CanonicalJsonTextLimits, ALongStringAndALongMemberNameAreChargedAsTheParserChargesThem) {
    expect_agreement_around_the_parsers_bound(
        [](std::size_t length) { return "[\"" + std::string(length, 'a') + "\",1]"; }, 1, neograph::detail::MAX_JSON_BYTES);
    expect_agreement_around_the_parsers_bound(
        [](std::size_t length) { return "{\"" + std::string(length, 'k') + "\":null}"; }, 1,
        neograph::detail::MAX_JSON_BYTES);
}

TEST(CanonicalJsonTextLimits, EscapesAreChargedAsTheParserChargesThem) {
    for (const std::string_view escape : {"\\n", "\\t", "\\u0001", "\\\"", "\\\\"}) {
        SCOPED_TRACE(std::string(escape));
        expect_agreement_around_the_parsers_bound(
            [&](std::size_t count) { return "[\"" + repeated(escape, count) + "\"]"; }, 1,
            neograph::detail::MAX_JSON_BYTES / 2);
    }
}

// The scan reads canonical text. A text whose string ends inside an escape is not canonical: it is refused as such (an
// argument error, not a limit), never read past its end, and the strict parser refuses it too.
TEST(CanonicalJsonTextLimits, AStringThatEndsInsideAnEscapeIsRefusedAsNotCanonical) {
    for (const std::string text : {std::string("\"\\u\""), std::string("\"\\u00\""), std::string("[\"\\u004"),
                                   std::string("\"\\"), std::string("{\"k\\u\":1}")}) {
        SCOPED_TRACE(text);
        try {
            validate_canonical_json_text_limits(text);
            ADD_FAILURE() << "expected a refusal";
        } catch (const neograph::detail::JsonLimitExceeded&) {
            ADD_FAILURE() << "refused as a limit";
        } catch (const std::invalid_argument&) {
        } catch (const std::exception& error) {
            ADD_FAILURE() << "expected an argument error, caught: " << error.what();
        }
        EXPECT_FALSE(strict_parser_accepts(text));
    }
}

TEST(CanonicalJsonTextLimits, ATextOfTheCanonicalWriterIsAcceptedAsItIsParsed) {
    std::mt19937_64 random(7);
    for (int round = 0; round < 200; ++round) {
        const auto text = canonical_json_bytes(random_value(random, 0));
        EXPECT_TRUE(text_check_accepts(text)) << text;
    }
}

// A strict parse leaves the UTF-8 check to json::parse and does not write the canonical bytes again, so json::parse
// itself must refuse what the canonical writer refuses: malformed UTF-8, surrogates as bytes or as an unpaired
// escape, and numbers that do not fit a double. This holds however the JSON library is configured.
TEST(CanonicalJsonTest, TheReaderRefusesWhatTheCanonicalWriterRefuses) {
    for (const std::string text :
         {"\"\xc0\x80\"", "\"\xe0\x80\x80\"", "\"\xf0\x80\x80\x80\"", "\"\xed\xa0\x80\"", "\"\xc3\xa9\x80\"",
          "\"\xff\"", "{\"\xc0\x80\":1}", "\"\\ud800\"", "\"\\udc00\"", "1e400", "-1e400", "NaN", "Infinity"}) {
        EXPECT_THROW((void)json::parse(text), json::parse_error) << text;
        EXPECT_THROW((void)parse_json_strict(text), std::exception) << text;
    }
}

TEST(CanonicalJsonTest, CrossToolchainGoldenVectorsAndIdentities) {
    for (const auto& vec : neograph::test_fixtures::kCanonicalJsonGoldenVectors) {
        SCOPED_TRACE(std::string(vec.name));
        const json parsed = parse_json_strict(vec.input_json);
        const std::string encoded = canonical_json_bytes(parsed);
        EXPECT_EQ(encoded, vec.expected_canonical);
        EXPECT_EQ(canonical_json_bytes(parse_json_strict(vec.expected_canonical)), vec.expected_canonical);
        EXPECT_NO_THROW(neograph::detail::validate_canonical_json_text_limits(encoded));
        const std::string identity = neograph::detail::sha256_identity(vec.preamble, vec.domain, encoded);
        EXPECT_EQ(identity, vec.expected_identity);
        EXPECT_TRUE(neograph::detail::is_sha256_identity(identity));
    }
}

// Guards on the bytes and the behaviour of neograph::json that stored data and NeoGraph's own code depend on:
// the text dump() writes (compact and pretty), what the strict parsers refuse and in which order, the lenient reads,
// and how handles returned by operator[] share their document. Each expectation is the current behaviour, so a
// change of the tree behind json that changes any of them shows here first.
#include "../src/core/canonical_json.h"
#include "../src/core/json_builder.h"
#include "../src/core/json_tree.h"

#include <gtest/gtest.h>
#include <neograph/graph/loader.h>
#include <neograph/graph/state.h>
#include <neograph/json.h>

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using neograph::json;
using neograph::detail::JsonLimit;
using neograph::detail::JsonLimitExceeded;
using neograph::detail::MAX_JSON_DEPTH;
using neograph::detail::parse_json_strict;
using neograph::detail::parse_json_strict_without_canonicalizing;
using neograph::detail::parse_vouched_json;

struct DumpCase {
    const char* name;
    json        value;
    std::string compact;
};

std::vector<DumpCase> dump_cases() {
    std::vector<DumpCase> cases;
    const auto add = [&cases](const char* name, json value, std::string compact) {
        cases.push_back(DumpCase{name, std::move(value), std::move(compact)});
    };
    // Floating-point numbers: integral values keep ".0", the exponent has no "+" and no leading zero, and the
    // switch to exponent notation follows ECMAScript's Number.prototype.toString.
    add("zero", json(0.0), "0.0");
    add("negative zero", json(-0.0), "-0.0");
    add("one", json(1.0), "1.0");
    add("one and a half", json(1.5), "1.5");
    add("a tenth", json(0.1), "0.1");
    add("float widened", json(0.1f), "0.10000000149011612");
    add("decimals", json(123.456), "123.456");
    add("two to the 53", json(9007199254740992.0), "9007199254740992.0");
    add("1e20", json(1e20), "100000000000000000000.0");
    add("1e21", json(1e21), "1e21");
    add("1e-6", json(1e-6), "0.000001");
    add("1e-7", json(1e-7), "1e-7");
    add("float max", json(3.4028234663852886e38), "3.4028234663852886e38");
    add("double max", json(std::numeric_limits<double>::max()), "1.7976931348623157e308");
    add("double lowest", json(std::numeric_limits<double>::lowest()), "-1.7976931348623157e308");
    add("double min normal", json(std::numeric_limits<double>::min()), "2.2250738585072014e-308");
    add("double min subnormal", json(std::numeric_limits<double>::denorm_min()), "5e-324");
    add("parsed exponent", json::parse("[1E+2,2.5e-3,-1e300]"), "[100.0,0.0025,-1e300]");
    // Integers keep their sign class; values beyond 64 bits are read as floating point.
    add("int64 min", json(std::numeric_limits<long long>::min()), "-9223372036854775808");
    add("int64 max", json(std::numeric_limits<long long>::max()), "9223372036854775807");
    add("uint64 max", json(std::numeric_limits<unsigned long long>::max()), "18446744073709551615");
    add("minus one", json(-1), "-1");
    add("unsigned zero", json(0u), "0");
    add("parsed integers", json::parse("[0,-0,18446744073709551615,-9223372036854775808,18446744073709551616]"),
        "[0,0,18446744073709551615,-9223372036854775808,18446744073709552000.0]");
    // Values that have no JSON text: the whole dump is empty.
    add("nan", json(std::numeric_limits<double>::quiet_NaN()), "");
    add("infinity", json(std::numeric_limits<double>::infinity()), "");
    add("negative infinity", json(-std::numeric_limits<double>::infinity()), "");
    add("nan inside", json::array({json(1), json(std::numeric_limits<double>::quiet_NaN())}), "");
    // Strings: the short escapes, \u00XX with upper-case hex for the other control characters, nothing else escaped.
    add("short escapes", json(std::string("\"\\\b\f\n\r\t")), R"("\"\\\b\f\n\r\t")");
    add("control characters", json(std::string("\x01\x1f\x7f", 3)), std::string("\"\\u0001\\u001F\x7f\""));
    add("nul byte", json(std::string("a\0b", 3)), R"("a\u0000b")");
    add("slash", json("a/b"), R"("a/b")");
    add("line separators", json("\xe2\x80\xa8\xe2\x80\xa9"), "\"\xe2\x80\xa8\xe2\x80\xa9\"");
    add("non-ascii", json("h\xc3\xa9llo \xf0\x9f\x98\x80"), "\"h\xc3\xa9llo \xf0\x9f\x98\x80\"");
    // A string that is not well-formed UTF-8 is written with each maximal ill-formed subpart replaced by U+FFFD.
    add("invalid utf-8", json(std::string("a\xff" "b\xc3")), "\"a\xef\xbf\xbd" "b\xef\xbf\xbd\"");
    add("invalid utf-8 key", json{{std::string("k\xff"), 1}}, "{\"k\xef\xbf\xbd\":1}");
    add("surrogate escape pair", json::parse(R"("😀")"), "\"\xf0\x9f\x98\x80\"");
    // Containers keep member order and duplicate members as read.
    add("member order", json::parse(R"({"b":1,"a":2,"c":{"z":null,"y":true}})"),
        R"({"b":1,"a":2,"c":{"z":null,"y":true}})");
    add("duplicate members", json::parse(R"({"a":1,"a":2})"), R"({"a":2})");
    add("empty containers", json::parse(R"({"o":{},"a":[]})"), R"({"o":{},"a":[]})");
    add("literals", json::parse("[null,true,false]"), "[null,true,false]");
    add("null handle", json(), "null");
    add("whitespace dropped", json::parse(" { \"a\" : [ 1 , 2 ] } "), R"({"a":[1,2]})");
    return cases;
}

TEST(JsonDumpGolden, CompactBytesAreUnchanged) {
    for (const auto& c : dump_cases()) {
        EXPECT_EQ(c.value.dump(), c.compact) << c.name;
        EXPECT_EQ(c.value.dump(-1), c.compact) << c.name;
        EXPECT_EQ(c.value.dump(0), c.compact) << c.name;
    }
}

TEST(JsonDumpGolden, PrettyScalarsAreTheirCompactBytes) {
    for (const auto& c : dump_cases()) {
        if (c.value.is_array() || c.value.is_object()) continue;
        EXPECT_EQ(c.value.dump(2), c.compact) << c.name;
    }
}

TEST(JsonDumpGolden, PrettyBytesUseFourSpacesWhateverTheIndent) {
    const auto value = json::parse(R"({"a":[1,{"b":null}],"c":{},"d":[],"e":"x\ny","f":-0.5})");
    const std::string expected =
        "{\n"
        "    \"a\": [\n"
        "        1,\n"
        "        {\n"
        "            \"b\": null\n"
        "        }\n"
        "    ],\n"
        "    \"c\": {},\n"
        "    \"d\": [],\n"
        "    \"e\": \"x\\ny\",\n"
        "    \"f\": -0.5\n"
        "}";
    EXPECT_EQ(value.dump(1), expected);
    EXPECT_EQ(value.dump(2), expected);
    EXPECT_EQ(value.dump(4), expected);
    EXPECT_EQ(json::array().dump(2), "[]");
    EXPECT_EQ(json::object().dump(2), "{}");
    EXPECT_EQ(json::parse(R"([1,"ÿ"])").dump(4), "[\n    1,\n    \"\xc3\xbf\"\n]");
    EXPECT_EQ(json::parse(R"({"a":1,"a":2})").dump(2), "{\n    \"a\": 2\n}");
}

TEST(JsonDumpGolden, ParsedTextRoundTripsToTheSameBytes) {
    for (const auto& c : dump_cases()) {
        if (c.compact.empty()) continue;
        if (c.compact.find("\xef\xbf\xbd") != std::string::npos) continue;  // repaired on the way out, not on the way in
        EXPECT_EQ(json::parse(c.compact).dump(), c.compact) << c.name;
    }
}

// The number kind a value keeps: what the canonical writer and get<T>() read.
TEST(JsonDumpGolden, NumberKindsAreUnchanged) {
    const auto parsed = json::parse("[1,-1,1.0,18446744073709551615,18446744073709551616,-0]");
    EXPECT_TRUE(parsed[0].is_number_unsigned());
    EXPECT_TRUE(parsed[1].is_number_integer());
    EXPECT_FALSE(parsed[1].is_number_unsigned());
    EXPECT_TRUE(parsed[2].is_number_float());
    EXPECT_TRUE(parsed[3].is_number_unsigned());
    EXPECT_TRUE(parsed[4].is_number_float());
    EXPECT_TRUE(parsed[5].is_number_integer());
    EXPECT_FALSE(parsed[5].is_number_unsigned());
    EXPECT_TRUE(json(1).is_number_integer());
    EXPECT_FALSE(json(1).is_number_unsigned());
    EXPECT_TRUE(json(1u).is_number_unsigned());
    EXPECT_TRUE(json(1ull).is_number_unsigned());
    EXPECT_TRUE(json(1.0f).is_number_float());
    EXPECT_EQ(neograph::detail::canonical_json_bytes(parsed), "[1,-1,1,18446744073709551615,1.8446744073709552e19,0]");
}

std::string nested_arrays(std::size_t depth, const std::string& inner = "") {
    return std::string(depth, '[') + inner + std::string(depth, ']');
}

template <class Parse>
std::string refusal(Parse&& parse, const std::string& text) {
    try {
        (void)parse(text);
    } catch (const std::exception& error) {
        return error.what();
    }
    return "accepted";
}

const auto strict          = [](const std::string& text) { return parse_json_strict(text); };
const auto strict_no_canon = [](const std::string& text) { return parse_json_strict_without_canonicalizing(text); };

TEST(JsonStrictParseGuard, DuplicateMembersAreRefusedWithTheFirstDuplicateInDocumentOrder) {
    const std::vector<std::pair<std::string, std::string>> cases = {
        {R"({"a":1,"a":2})", "a"},
        {R"({"a":1,"a":2})", "a"},
        {R"({"z":1,"y":2,"z":3})", "z"},
        {R"([{"k":1},{"k":2,"k":3}])", "k"},
        {R"({"b":{"x":1,"x":2},"a":1,"a":2})", "x"},
        {R"({"a":1,"b":{"y":1,"y":2},"a":2})", "y"},
        {R"({"a":[{"q":0,"q":0}],"a":0})", "q"},
        {R"({"":1,"":2})", ""},
    };
    for (const auto& [text, field] : cases) {
        const std::string expected = "Program JSON contains duplicate object field '" + field + "'";
        for (const auto& parse : {+[](const std::string& t) { return parse_json_strict(t); },
                                  +[](const std::string& t) { return parse_json_strict_without_canonicalizing(t); }}) {
            try {
                (void)parse(text);
                ADD_FAILURE() << "accepted " << text;
            } catch (const JsonLimitExceeded& error) {
                ADD_FAILURE() << "a limit refusal for " << text << ": " << error.what();
            } catch (const std::invalid_argument& error) {
                EXPECT_EQ(std::string(error.what()), expected) << text;
            }
        }
    }
}

TEST(JsonStrictParseGuard, DistinctMembersAreAccepted) {
    for (const std::string text : {R"({"a":1,"A":2,"a ":3,"\u0000":4,"\u0000a":5})", R"([{"k":1},{"k":2}])",
                                   R"({"b":{"a":1},"a":{"b":1}})"}) {
        EXPECT_NO_THROW((void)parse_json_strict(text)) << text;
        EXPECT_NO_THROW((void)parse_json_strict_without_canonicalizing(text)) << text;
    }
}

TEST(JsonStrictParseGuard, TheVouchedParserDeduplicatesObjectFieldsLastWins) {
    const auto value = parse_vouched_json(R"({"a":1,"a":2})");
    EXPECT_EQ(value.size(), 1u);
    EXPECT_EQ(value.dump(), R"({"a":2})");
}

TEST(JsonStrictParseGuard, DepthIsCountedFromTheRootAndRefusedPastTheLimit) {
    ASSERT_EQ(MAX_JSON_DEPTH, json::max_parse_depth);
    const std::string depth_error = "Program JSON exceeds the maximum nesting depth";
    for (const auto& parse : {+[](const std::string& t) { return parse_json_strict(t); },
                              +[](const std::string& t) { return parse_json_strict_without_canonicalizing(t); },
                              +[](const std::string& t) { return parse_vouched_json(t); }}) {
        EXPECT_EQ(refusal(parse, nested_arrays(MAX_JSON_DEPTH)), "accepted");
        EXPECT_EQ(refusal(parse, nested_arrays(MAX_JSON_DEPTH - 1, "1")), "accepted");
        EXPECT_EQ(refusal(parse, nested_arrays(MAX_JSON_DEPTH, "1")), depth_error);
        EXPECT_EQ(refusal(parse, nested_arrays(MAX_JSON_DEPTH + 1)), depth_error);
        try {
            (void)parse(nested_arrays(MAX_JSON_DEPTH + 1));
            ADD_FAILURE() << "accepted";
        } catch (const JsonLimitExceeded& error) {
            EXPECT_EQ(error.limit(), JsonLimit::Depth);
        }
        try {
            (void)parse(nested_arrays(MAX_JSON_DEPTH, "1"));
            ADD_FAILURE() << "accepted";
        } catch (const JsonLimitExceeded& error) {
            EXPECT_EQ(error.limit(), JsonLimit::Depth);
        }
    }
}

TEST(JsonStrictParseGuard, RefusalsComeInTheirOrder) {
    // A text the reader refuses is refused by the reader before any duplicate is looked for.
    try {
        (void)parse_json_strict(R"({"a":1,"a":2,)");
        ADD_FAILURE() << "accepted";
    } catch (const json::parse_error& error) {
        EXPECT_EQ(std::string(error.what()).rfind("json::parse: ", 0), 0u) << error.what();
    }
    // Too deep and duplicate: the depth refusal wins.
    const std::string deep_duplicate = R"({"a":1,"a":2,"b":)" + nested_arrays(MAX_JSON_DEPTH + 1) + "}";
    EXPECT_EQ(refusal(strict, deep_duplicate), "Program JSON exceeds the maximum nesting depth");
    EXPECT_EQ(refusal(strict_no_canon, deep_duplicate), "Program JSON exceeds the maximum nesting depth");
    // A duplicate before a scalar past the limit: the duplicate wins, as the duplicate walk runs before the limit walk.
    const std::string duplicate_then_deep_scalar = R"({"a":1,"a":2,"b":)" + nested_arrays(MAX_JSON_DEPTH - 1, "1") + "}";
    EXPECT_EQ(refusal(strict, duplicate_then_deep_scalar), "Program JSON contains duplicate object field 'a'");
    // Too large wins over everything.
    const std::string large(neograph::detail::MAX_JSON_BYTES + 1, ' ');
    EXPECT_EQ(refusal(strict, "\xef\xbb\xbf" + large), "Program JSON exceeds the 16 MiB input limit");
}

TEST(JsonStrictParseGuard, AByteOrderMarkIsRefused) {
    const std::string expected = "json::parse: UTF-8 byte order mark (BOM) is not supported";
    for (const std::string text : {std::string("\xef\xbb\xbf{}"), std::string("\xef\xbb\xbf[1]"),
                                   std::string("\xef\xbb\xbf" "1"), std::string("\xef\xbb\xbf")}) {
        for (const auto& parse : {+[](const std::string& t) { return parse_json_strict(t); },
                                  +[](const std::string& t) { return parse_json_strict_without_canonicalizing(t); },
                                  +[](const std::string& t) { return json::parse(t); }}) {
            try {
                (void)parse(text);
                ADD_FAILURE() << "accepted a byte order mark";
            } catch (const json::parse_error& error) {
                EXPECT_EQ(std::string(error.what()), expected);
            }
        }
    }
    // The same bytes inside a string are text.
    EXPECT_EQ(parse_json_strict("[\"\xef\xbb\xbf\"]").dump(), "[\"\xef\xbb\xbf\"]");
}

TEST(JsonStrictParseGuard, StrictParsesKeepWhatTheReaderRead) {
    const std::string text = R"({"b":[1,-2,3.5,"s",null,true],"a":{"y":{},"x":[]}})";
    for (const auto& parse : {+[](const std::string& t) { return parse_json_strict(t); },
                              +[](const std::string& t) { return parse_json_strict_without_canonicalizing(t); },
                              +[](const std::string& t) { return parse_vouched_json(t); }}) {
        const auto value = parse(text);
        EXPECT_EQ(value.dump(), text);
        EXPECT_TRUE(value["b"][0].is_number_unsigned());
        EXPECT_FALSE(value["b"][1].is_number_unsigned());
        EXPECT_TRUE(value["b"][2].is_number_float());
    }
}

TEST(JsonLenientAccess, ConstReadsOfWhatIsNotThereGiveNull) {
    const json object = json::parse(R"({"a":1,"s":"text","n":null})");
    const json array  = json::parse("[1,2]");
    const json text   = json("abc");
    const json none;
    EXPECT_TRUE(object["missing"].is_null());
    EXPECT_TRUE(object[std::string("missing")].is_null());
    EXPECT_TRUE(object["a"]["deeper"].is_null());
    EXPECT_TRUE(array["key"].is_null());
    EXPECT_TRUE(text["key"].is_null());
    EXPECT_TRUE(none["key"].is_null());
    EXPECT_TRUE(array[5].is_null());
    EXPECT_TRUE(object[0].is_null());
    EXPECT_FALSE(object.contains("missing"));
    EXPECT_FALSE(array.contains("0"));
    EXPECT_EQ(object.dump(), R"({"a":1,"s":"text","n":null})");
}

TEST(JsonLenientAccess, AtThrowsTypedErrors) {
    const json object = json::parse(R"({"a":1})");
    const json array  = json::parse("[1]");
    EXPECT_THROW((void)object.at("missing"), json::out_of_range);
    EXPECT_THROW((void)array.at("a"), json::type_error);
    EXPECT_THROW((void)array.at(1), json::out_of_range);
    EXPECT_THROW((void)object.at(0), json::type_error);
    try {
        (void)object.at("missing");
    } catch (const json::exception& error) {
        EXPECT_EQ(std::string(error.what()), "json::at: key not found: missing");
    }
    // json's exceptions are runtime errors.
    EXPECT_THROW((void)object.at("missing"), std::runtime_error);
}

TEST(JsonLenientAccess, ValueGivesTheDefaultForAbsentNullOrMistypedMembers) {
    const json object = json::parse(R"({"n":null,"s":"text","i":7,"f":2.9,"b":true})");
    EXPECT_EQ(object.value("missing", 5), 5);
    EXPECT_EQ(object.value("n", 5), 5);
    EXPECT_EQ(object.value("s", 5), 5);
    EXPECT_EQ(object.value("i", 5), 7);
    EXPECT_EQ(object.value("f", 5), 2);
    EXPECT_EQ(object.value("i", std::string("d")), "d");
    EXPECT_EQ(object.value("s", "d"), "text");
    EXPECT_EQ(object.value("b", false), true);
    EXPECT_EQ(object.value("i", false), false);
    EXPECT_EQ(json::parse("[1]").value("i", 3), 3);
    EXPECT_EQ(json("x").value("i", 3), 3);
    EXPECT_EQ(json().value("i", 3), 3);
}

TEST(JsonLenientAccess, NumbersConvertLeniently) {
    EXPECT_EQ(json(2.9).get<int>(), 2);
    EXPECT_EQ(json(-2.9).get<long long>(), -2);
    EXPECT_EQ(json(7u).get<int>(), 7);
    EXPECT_EQ(json(-1).get<unsigned long long>(), std::numeric_limits<unsigned long long>::max());
    EXPECT_EQ(json(3).get<double>(), 3.0);
    EXPECT_THROW((void)json("1").get<int>(), json::type_error);
    EXPECT_THROW((void)json().get<int>(), json::type_error);
    EXPECT_THROW((void)json(1).get<std::string>(), json::type_error);
    EXPECT_THROW((void)json(1).get<bool>(), json::type_error);
}

TEST(JsonLenientAccess, SizeAndEmptyOfEveryKind) {
    EXPECT_EQ(json("h\xc3\xa9llo").size(), 6u);
    EXPECT_TRUE(json("").empty());
    EXPECT_EQ(json(std::string("a\0b", 3)).size(), 3u);
    EXPECT_EQ(json(5).size(), 0u);
    EXPECT_TRUE(json(5).empty());
    EXPECT_TRUE(json(true).empty());
    EXPECT_TRUE(json().empty());
    EXPECT_EQ(json::parse(R"({"a":1,"a":2})").size(), 1u);
    EXPECT_EQ(json::parse("[[],{}]").size(), 2u);
    EXPECT_FALSE(json().is_primitive());
    EXPECT_TRUE(json(1).is_primitive());
    EXPECT_TRUE(json("s").is_primitive());
    EXPECT_FALSE(json::array().is_primitive());
}

TEST(JsonLenientAccess, StringListsSkipWhatIsNotAString) {
    EXPECT_EQ(json::parse(R"(["a",1,null,"b",["c"],{"d":1}])").get<std::vector<std::string>>(),
              (std::vector<std::string>{"a", "b"}));
    EXPECT_THROW((void)json("a").get<std::vector<std::string>>(), json::type_error);
}

TEST(JsonLenientAccess, MutableIndexingPromotesNullAndLeavesOtherKindsAlone) {
    json none;
    none["a"] = 1;
    EXPECT_EQ(none.dump(), R"({"a":1})");

    json list;
    list.push_back(1);
    EXPECT_EQ(list.dump(), "[1]");

    json array = json::parse("[1,2]");
    EXPECT_TRUE(array["key"].is_null());
    array["key"] = 5;
    EXPECT_EQ(array.dump(), "[1,2]");

    json text = json("abc");
    text["key"] = 5;
    EXPECT_EQ(text.dump(), R"("abc")");

    json object = json::parse(R"({"a":1})");
    (void)object["read"];
    EXPECT_EQ(object.dump(), R"({"a":1,"read":null})");
    object["n"]["m"] = 2;
    EXPECT_EQ(object.dump(), R"({"a":1,"read":null,"n":{"m":2}})");
    object["a"] = 3;
    EXPECT_EQ(object.dump(), R"({"a":3,"read":null,"n":{"m":2}})");

    // Assigning a member that is stored twice replaces the first and removes the others.
    json twice = json::parse(R"({"a":1,"b":0,"a":2})");
    twice["a"] = 3;
    EXPECT_EQ(twice.dump(), R"({"a":3,"b":0})");

    json short_array = json::parse("[1]");
    EXPECT_TRUE(short_array[3].is_null());
    EXPECT_EQ(short_array.dump(), "[1]");
    EXPECT_THROW(json(1).push_back(2), json::type_error);
}

TEST(JsonLenientAccess, FindAndIterationKeepLastDuplicateValue) {
    const json object = json::parse(R"({"b":1,"a":2,"b":3})");
    std::vector<std::string> keys;
    for (const auto& [key, value] : object.items()) keys.push_back(key + "=" + value.dump());
    EXPECT_EQ(keys, (std::vector<std::string>{"b=3", "a=2"}));
    EXPECT_EQ((*object.find("b")).dump(), "3");
    EXPECT_EQ(object["b"].dump(), "3");
    EXPECT_TRUE(object.find("c") == object.end());
    std::string elements;
    for (const auto& element : json::parse("[3,1,2]")) elements += element.dump();
    EXPECT_EQ(elements, "312");
    const json scalar(5);
    EXPECT_TRUE(scalar.begin() == scalar.end());
}

TEST(JsonLenientAccess, EqualityIsByKindAndValue) {
    EXPECT_TRUE(json::parse(R"({"a":[1,"x"]})") == json::parse(R"({"a":[1,"x"]})"));
    // Objects compare by member lookup, so member order does not matter.
    EXPECT_TRUE(json::parse(R"({"a":1,"b":2})") == json::parse(R"({"b":2,"a":1})"));
    EXPECT_FALSE(json::parse(R"({"a":1,"b":2})") == json::parse(R"({"a":1,"b":3})"));
    EXPECT_TRUE(json(1) == json(1u));
    EXPECT_FALSE(json(1) == json(1.0));
    EXPECT_TRUE(json() == json(nullptr));
    EXPECT_FALSE(json() == json(0));
    EXPECT_TRUE(json("a") == json(std::string("a")));
}

TEST(JsonHandleAliasing, MutableIndexHandlesWriteThroughToTheirParent) {
    json root = json::parse(R"({"a":{"b":1},"list":[1,2]})");
    auto member = root["a"];
    member["c"] = 2;
    EXPECT_EQ(root.dump(), R"({"a":{"b":1,"c":2},"list":[1,2]})");
    member = 5;
    EXPECT_EQ(root.dump(), R"({"a":5,"list":[1,2]})");

    json element = root["list"][1];
    element = "x";
    EXPECT_EQ(root.dump(), R"({"a":5,"list":[1,"x"]})");

    auto through_at = root.at("list");
    through_at.push_back(3);
    EXPECT_EQ(root.dump(), R"({"a":5,"list":[1,"x",3]})");
}

TEST(JsonHandleAliasing, CopiesFromNamedValuesAreDeepAndIndependent) {
    json root = json::parse(R"({"a":{"b":1}})");
    json copy = root;
    copy["a"]["b"] = 2;
    EXPECT_EQ(root.dump(), R"({"a":{"b":1}})");
    EXPECT_EQ(copy.dump(), R"({"a":{"b":2}})");

    const auto member = root["a"];
    json       copied(member);  // a copy of a named handle is deep
    copied["b"] = 5;
    EXPECT_EQ(root.dump(), R"({"a":{"b":1}})");

    json assigned;
    assigned = member;  // so is a copy assignment
    assigned["b"] = 6;
    EXPECT_EQ(root.dump(), R"({"a":{"b":1}})");
}

TEST(JsonHandleAliasing, HandlesTakenFromATemporaryIndexShareTheDocument) {
    json root = json::parse(R"({"a":{"b":1}})");
    json moved;
    moved = root["a"];  // move assignment takes over the handle's document
    moved["b"] = 3;
    EXPECT_EQ(root.dump(), R"({"a":{"b":3}})");

    json direct(root["a"]);  // the index handle itself, with its parent
    direct["b"] = 4;
    EXPECT_EQ(root.dump(), R"({"a":{"b":4}})");
    direct = 0;
    EXPECT_EQ(root.dump(), R"({"a":0})");
}

TEST(JsonHandleAliasing, ConstReadsReturnIndependentCowSubviewsAndAssignmentRebinds) {
    json        root  = json::parse(R"({"a":{"b":1}})");
    const json& view  = root;
    auto        child = view["a"];
    child = 7;  // a const read has no parent to write through: the handle takes a value of its own
    EXPECT_EQ(root.dump(), R"({"a":{"b":1}})");
    EXPECT_EQ(child.dump(), "7");

    auto shared = view["a"];
    shared["c"] = 2;  // copy-on-write detaches cleanly without mutating the const root
    EXPECT_EQ(root.dump(), R"({"a":{"b":1}})");
    EXPECT_EQ(shared.dump(), R"({"b":1,"c":2})");

    for (auto element : json::parse("[1,2]")) element = 0;
    json array = json::parse("[1,2]");
    for (auto element : array) element = 0;
    EXPECT_EQ(array.dump(), "[1,2]");
}

TEST(JsonHandleAliasing, MovedFromHandlesAreNull) {
    json source = json::parse(R"({"a":1})");
    json target = std::move(source);
    EXPECT_EQ(target.dump(), R"({"a":1})");
    EXPECT_TRUE(source.is_null());  // NOLINT(bugprone-use-after-move): pinned behaviour
    EXPECT_EQ(source.dump(), "null");  // NOLINT(bugprone-use-after-move)
}

neograph::graph::ReducerFn overwrite_reducer() {
    return neograph::graph::ReducerRegistry::instance().get("overwrite");
}

TEST(GraphStateSnapshotBytes, ChannelSnapshotsAreUnchanged) {
    using neograph::graph::GraphState;
    using neograph::graph::ReducerType;
    GraphState empty;
    EXPECT_EQ(empty.serialize().dump(), R"({"global_version":0})");

    GraphState state;
    state.init_channel("b", ReducerType::OVERWRITE, overwrite_reducer(), json(1));
    state.init_channel("a", ReducerType::OVERWRITE, overwrite_reducer(),
                       json::parse(R"({"z":[1.5,-2,"s"],"y":null,"z":0})"));
    state.write("b", json(std::numeric_limits<unsigned long long>::max()));
    const auto snapshot = state.serialize();
    EXPECT_EQ(snapshot.dump(),
              R"({"channels":{"a":{"value":{"z":0,"y":null},"version":0},)"
              R"("b":{"value":18446744073709551615,"version":1}},"global_version":1})");
    EXPECT_TRUE(snapshot["channels"]["b"]["version"].is_number_unsigned());
    EXPECT_TRUE(snapshot["channels"]["a"]["version"].is_number_unsigned());
    EXPECT_TRUE(snapshot["global_version"].is_number_unsigned());
    EXPECT_EQ(state.serialize_runtime().dump(), snapshot.dump());
}

TEST(GraphStateSnapshotBytes, AStoredValueIsIndependentOfTheWrittenHandle) {
    using neograph::graph::GraphState;
    using neograph::graph::ReducerType;
    GraphState state;
    state.init_channel("c", ReducerType::OVERWRITE, overwrite_reducer(), json());
    json source = json::parse(R"({"payload":{"k":1}})");
    state.write("c", source["payload"]);
    source["payload"]["k"] = 2;
    EXPECT_EQ(state.get("c").dump(), R"({"k":1})");
    auto snapshot = state.serialize();
    snapshot["channels"]["c"]["value"]["k"] = 3;
    EXPECT_EQ(state.get("c").dump(), R"({"k":1})");
}

TEST(JsonHandleAliasing, ItemsProxySharesBackingDocumentWithoutDeepCopy) {
    const json root = json::parse(R"({"a":{"x":1},"b":{"y":[2,3]}})");
    std::vector<std::string> keys;
    for (const auto& [key, val] : root.items()) {
        keys.push_back(key);
        EXPECT_TRUE(neograph::detail::JsonTree::same_document(val, root));
        EXPECT_TRUE(neograph::detail::JsonTree::root(val).is_valid());
    }
    EXPECT_EQ(keys, (std::vector<std::string>{"a", "b"}));

    // Temporary rvalue stays alive across the entire range-for loop.
    std::string rvalue_key;
    int         rvalue_num = 0;
    for (const auto& [key, val] : json::parse(R"({"k":42})").items()) {
        rvalue_key = key;
        rvalue_num = val.get<int>();
    }
    EXPECT_EQ(rvalue_key, "k");
    EXPECT_EQ(rvalue_num, 42);

    // Non-object and moved-from values yield an empty range without failing.
    for (const json& non_obj : {json(), json::array(), json(123), json("text")}) {
        const auto proxy = non_obj.items();
        EXPECT_FALSE(proxy.begin() != proxy.end());
    }
    json moved_from = json::parse(R"({"z":1})");
    json moved_to   = std::move(moved_from);
    EXPECT_EQ(moved_to["z"].get<int>(), 1);
    const auto empty_proxy = moved_from.items();  // NOLINT(bugprone-use-after-move)
    EXPECT_FALSE(empty_proxy.begin() != empty_proxy.end());
}

TEST(JsonHandleAliasing, NonConstIterationMutatesChildHandlesInPlaceWhileDirectElementRebinds) {
    json doc = json::parse(R"({"rows":[{"id":"a","list":[]},{"id":"b","list":[0]}]})");
    for (auto row : doc.at("rows")) {
        if (row.at("id") == "a") row.at("list").push_back("added");
    }
    EXPECT_EQ(doc.at("rows").at(0).at("list").dump(), R"(["added"])");

    for (auto [key, entry] : doc.items()) {
        if (key == "rows") entry[0]["id"] = "a2";
    }
    EXPECT_EQ(doc.at("rows").at(0).at("id").get<std::string>(), "a2");

    // Direct assignment to an iterator element rebinds the local handle without overwriting the container.
    for (auto elem : doc["rows"]) elem = 0;
    EXPECT_TRUE(doc["rows"][0].is_object());
}

TEST(JsonHandleAliasing, ItemsProxyOwnsTemporaryOptionalContainersSafely) {
    const auto make_opt = []() -> std::optional<json> { return json::parse(R"({"k1":1,"k2":2})"); };
    std::vector<std::string> keys;
    for (const auto& [k, v] : make_opt()->items()) {
        keys.push_back(k + ":" + std::to_string(v.get<int>()));
    }
    EXPECT_EQ(keys, (std::vector<std::string>{"k1:1", "k2:2"}));
}

TEST(JsonHandleAliasing, DetachedPathHandlePreservesOriginalValueAcrossParentReplacementAndErase) {
    auto doc   = json::parse(R"({"output":[{"id":"orig","nested":{"v":1}}],"extra":{"x":9}})");
    const auto saved = doc.at("output").at(0);
    const auto image = json{{"id", "img"}};
    doc["output"]    = json::array({image, saved});
    EXPECT_EQ(saved.at("id").get<std::string>(), "orig");
    EXPECT_EQ(saved.at("nested").at("v").get<int>(), 1);
    EXPECT_EQ(doc.at("output").at(0).at("id").get<std::string>(), "img");
    EXPECT_EQ(doc.at("output").at(1).at("id").get<std::string>(), "orig");

    const auto extra_x = doc["extra"]["x"];
    EXPECT_EQ(doc.erase("extra"), 1u);
    EXPECT_EQ(extra_x.get<int>(), 9);
}

TEST(JsonConcurrency, ConcurrentNonConstReadsOnSharedParsedObjectAreRaceFree) {
    json shared = json::parse(
        R"({"calls":[{"id":1,"nested":{"k":"v"}},{"id":2,"nested":{"k":"w"}}],"probe":"alpha","meta":{"x":10,"y":20}})");
    json shared_sub = static_cast<const json&>(shared)["meta"];

    constexpr int            kThreads = 8;
    constexpr int            kIters   = 200;
    std::atomic<int>         ready{0};
    std::atomic<bool>        go{false};
    std::atomic<std::size_t> mismatches{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {}

            for (int iter = 0; iter < kIters; ++iter) {
                if (shared.at("probe").get<std::string>() != "alpha") mismatches.fetch_add(1);
                std::size_t call_count = 0;
                for (const auto& item : shared.at("calls")) {
                    const std::string k = item.at("nested").at("k").get<std::string>();
                    if (k != "v" && k != "w") mismatches.fetch_add(1);
                    ++call_count;
                }
                if (call_count != 2u) mismatches.fetch_add(1);
                if (shared["calls"][0]["nested"]["k"].get<std::string>() != "v") mismatches.fetch_add(1);
                const auto it = shared.find("meta");
                if (it == shared.end() || (*it).at("x").get<int>() != 10) mismatches.fetch_add(1);
                std::size_t top_keys = 0;
                for (const auto& [k, v] : shared.items()) {
                    if (k == "probe" && v.get<std::string>() != "alpha") mismatches.fetch_add(1);
                    ++top_keys;
                }
                if (top_keys != 3u) mismatches.fetch_add(1);
                if (!shared.contains("probe") || shared.dump().empty()) mismatches.fetch_add(1);
                json copy = shared;
                if (copy.at("probe").get<std::string>() != "alpha") mismatches.fetch_add(1);

                if (shared_sub.at("x").get<int>() != 10) mismatches.fetch_add(1);
                if (shared_sub["y"].get<int>() != 20) mismatches.fetch_add(1);
                std::size_t sub_keys = 0;
                for (const auto& [k, v] : shared_sub.items()) {
                    (void)k;
                    if (!v.is_number_integer()) mismatches.fetch_add(1);
                    ++sub_keys;
                }
                if (sub_keys != 2u) mismatches.fetch_add(1);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {}
    go.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();
    EXPECT_EQ(mismatches.load(), 0u);

    shared.at("calls").at(0)["id"] = 99;
    EXPECT_EQ(shared.at("calls").at(0).at("id").get<int>(), 99);
    shared_sub.at("x") = 77;
    EXPECT_EQ(shared_sub.at("x").get<int>(), 77);
    EXPECT_EQ(shared.at("meta").at("x").get<int>(), 10);
}

TEST(JsonConcurrency, ConcurrentReadsAndCopiesOnBuiltObjectAreRaceFreeAndIsolated) {
    neograph::detail::JsonBuilder b;
    auto*                         b_arr = b.array();
    b.push(b_arr, b.make(10));
    b.push(b_arr, b.make(20));
    auto* b_root = b.object({{"label", b.make("built")}, {"arr", b_arr}});
    json  built  = std::move(b).finish(b_root);
    json  init   = json{{"kind", "init"}, {"nested", json{{"k", "v"}, {"n", 7}}}, {"items", json::array({1, 2, 3})}};

    constexpr int            kThreads = 8;
    constexpr int            kIters   = 150;
    std::atomic<int>         ready{0};
    std::atomic<bool>        go{false};
    std::atomic<std::size_t> mismatches{0};
    std::vector<json>        copies(kThreads);

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            ready.fetch_add(1, std::memory_order_acq_rel);
            while (!go.load(std::memory_order_acquire)) {}
            for (int iter = 0; iter < kIters; ++iter) {
                if (built.at("label").get<std::string>() != "built") mismatches.fetch_add(1);
                if (built.at("arr").at(1).get<int>() != 20) mismatches.fetch_add(1);
                if (init.at("nested").at("k").get<std::string>() != "v") mismatches.fetch_add(1);
                if (init["items"][2].get<int>() != 3) mismatches.fetch_add(1);
                json sub   = static_cast<const json&>(init)["nested"];
                json owned = neograph::detail::owned_json_copy(built);
                if (sub.at("n").get<int>() != 7 || owned.at("label").get<std::string>() != "built") {
                    mismatches.fetch_add(1);
                }
                if (iter + 1 == kIters) copies[static_cast<std::size_t>(t)] = std::move(owned);
            }
        });
    }
    while (ready.load(std::memory_order_acquire) < kThreads) {}
    go.store(true, std::memory_order_release);
    for (auto& w : workers) w.join();
    EXPECT_EQ(mismatches.load(), 0u);

    for (int t = 0; t < kThreads; ++t) {
        copies[static_cast<std::size_t>(t)]["label"] = "mutated-" + std::to_string(t);
        copies[static_cast<std::size_t>(t)]["arr"][0] = t;
    }
    EXPECT_EQ(built.at("label").get<std::string>(), "built");
    EXPECT_EQ(built.at("arr").at(0).get<int>(), 10);
    for (int t = 0; t < kThreads; ++t) {
        EXPECT_EQ(copies[static_cast<std::size_t>(t)].at("label").get<std::string>(),
                  "mutated-" + std::to_string(t));
        EXPECT_EQ(copies[static_cast<std::size_t>(t)].at("arr").at(0).get<int>(), t);
    }
}

TEST(JsonHandleAliasing, OwnedJsonCopySharesRootCleanlyAndDetachesSubview) {
    const json parsed = json::parse(R"({"sub":{"a":[1,2],"s":"hello"},"top":9})");
    const json root_copy = neograph::detail::owned_json_copy(parsed);
    EXPECT_TRUE(neograph::detail::JsonTree::holds_document_root(root_copy));
    EXPECT_FALSE(neograph::detail::JsonTree::same_document(root_copy, parsed));
    json mut_root_copy = root_copy;
    mut_root_copy["top"] = 42;
    EXPECT_EQ(parsed.at("top").get<int>(), 9);
    EXPECT_EQ(root_copy.at("top").get<int>(), 9);
    EXPECT_EQ(mut_root_copy.at("top").get<int>(), 42);

    const json subview  = parsed["sub"];
    const json sub_copy = neograph::detail::owned_json_copy(subview);
    EXPECT_TRUE(neograph::detail::JsonTree::holds_document_root(sub_copy));
    EXPECT_FALSE(neograph::detail::JsonTree::same_document(sub_copy, parsed));
    EXPECT_FALSE(neograph::detail::JsonTree::same_document(sub_copy, subview));
    EXPECT_EQ(sub_copy.dump(), R"({"a":[1,2],"s":"hello"})");
    json mut_sub_copy = sub_copy;
    mut_sub_copy["a"][0] = 99;
    EXPECT_EQ(parsed.at("sub").at("a").at(0).get<int>(), 1);
    EXPECT_EQ(sub_copy.at("a").at(0).get<int>(), 1);
    EXPECT_EQ(mut_sub_copy.at("a").at(0).get<int>(), 99);

    json sub = static_cast<const json&>(parsed)["sub"];
    sub.at("s") = "changed";
    sub.at("a").at(0) = 77;
    EXPECT_EQ(sub.at("s").get<std::string>(), "changed");
    EXPECT_EQ(sub.at("a").at(0).get<int>(), 77);
    EXPECT_EQ(parsed.at("sub").at("s").get<std::string>(), "hello");
    EXPECT_EQ(parsed.at("sub").at("a").at(0).get<int>(), 1);
}

TEST(CanonicalJsonEscaping, SimdBoundariesControlsUtf8AndDelMatchScalarOracle) {
    auto scalar_escape = [](std::string_view value) -> std::string {
        constexpr char hex[] = "0123456789abcdef";
        std::string    out   = "\"";
        for (unsigned char b : value) {
            switch (b) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (b < 0x20u) {
                        out += "\\u00";
                        out.push_back(hex[b >> 4]);
                        out.push_back(hex[b & 0x0Fu]);
                    } else {
                        out.push_back(static_cast<char>(b));
                    }
            }
        }
        out.push_back('"');
        return out;
    };

    const std::size_t lengths[] = {0, 1, 7, 8, 15, 16, 17, 31, 32, 33, 47, 48, 63, 64, 65, 128, 300, 4096};
    for (std::size_t len : lengths) {
        std::string ascii(len, 'a');
        EXPECT_EQ(neograph::detail::canonical_json_bytes(json(ascii)), scalar_escape(ascii));

        if (len > 0) {
            std::string with_del(len, '\x7F');
            EXPECT_EQ(neograph::detail::canonical_json_bytes(json(with_del)), scalar_escape(with_del));

            for (std::size_t pos : {std::size_t{0}, len / 2, len - 1}) {
                for (unsigned char ch : {'\0', '\x01', '\b', '\f', '\n', '\r', '\t', '\x1f', '"', '\\'}) {
                    std::string s = ascii;
                    s[pos]        = static_cast<char>(ch);
                    EXPECT_EQ(neograph::detail::canonical_json_bytes(json(s)), scalar_escape(s));
                }
            }
        }
    }

    // All-escaped exceeding 256-byte stack buffer + mixed ASCII/UTF-8/escaped exceeding 256 bytes.
    std::string all_controls;
    for (int i = 0; i < 300; ++i) all_controls.push_back(static_cast<char>(i & 0x1F));
    EXPECT_EQ(neograph::detail::canonical_json_bytes(json(all_controls)), scalar_escape(all_controls));

    std::string mixed = std::string(40, 'A') + "\xc3\xa9" + std::string(16, 'B') + "\xed\x95\x9c" + "\n\"\\" +
                        std::string(32, 'C') + "\xf0\x9f\x98\x80" + std::string(200, '\x7F') + "\t\x01";
    EXPECT_EQ(neograph::detail::canonical_json_bytes(json(mixed)), scalar_escape(mixed));

    // Invalid UTF-8 sequences at varying offsets (including past 32B/256B boundaries).
    for (std::size_t prefix : {std::size_t{0}, std::size_t{16}, std::size_t{32}, std::size_t{300}}) {
        const std::vector<std::string> bad_tails = {
            "\x80",             // stray continuation
            "\xc0\x80",         // overlong 2-byte
            "\xed\xa0\x80",     // UTF-16 surrogate
            "\xe0\x80\x80",     // overlong 3-byte
            "\xf0\x8f\x80\x80", // overlong 4-byte
            "\xf4\x90\x80\x80", // above U+10FFFF
            "\xe2\x82",         // truncated 3-byte
            "\xf0\x9f\x98",     // truncated 4-byte
        };
        for (const auto& tail : bad_tails) {
            std::string bad = std::string(prefix, 'z') + tail + std::string(20, 'y');
            EXPECT_THROW((void)neograph::detail::canonical_json_bytes(json(bad)), std::invalid_argument);
        }
    }
}

TEST(JsonInitializerListAndNativePreservation, PairsDuplicateKeysAndMutationsStaySafe) {
    // 2-element array beginning with a string literal used directly as an array (not object pair).
    json pair_arr = json{"not_an_obj", 42};
    ASSERT_TRUE(pair_arr.is_array());
    ASSERT_EQ(pair_arr.size(), 2u);
    EXPECT_EQ(pair_arr[0].get<std::string>(), "not_an_obj");
    EXPECT_EQ(pair_arr.at(1).get<int>(), 42);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(pair_arr), R"(["not_an_obj",42])");

    json pair_copy = pair_arr;
    EXPECT_EQ(neograph::detail::canonical_json_bytes(pair_copy), R"(["not_an_obj",42])");
    pair_arr.push_back(true);
    EXPECT_EQ(pair_arr.size(), 3u);
    EXPECT_EQ(pair_arr[2].get<bool>(), true);
    EXPECT_EQ(pair_copy.size(), 2u);

    // 2-element array holding a nested parsed container.
    json parsed_sub = json::parse(R"({"x":1,"y":2})");
    json pair_with_obj = json{"tag", parsed_sub};
    ASSERT_TRUE(pair_with_obj.is_array());
    EXPECT_EQ(pair_with_obj[1].at("y").get<int>(), 2);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(pair_with_obj), R"(["tag",{"x":1,"y":2}])");

    // Duplicate keys in initializer_list and JsonBuilder follow last-writer-wins before canonicalization.
    json dup_init = json{{"a", 1}, {"b", 2}, {"a", 3}, {"c", 4}, {"b", 5}};
    ASSERT_TRUE(dup_init.is_object());
    EXPECT_EQ(dup_init.at("a").get<int>(), 3);
    EXPECT_EQ(dup_init.at("b").get<int>(), 5);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(dup_init), R"({"a":3,"b":5,"c":4})");

    neograph::detail::JsonBuilder b;
    auto*                         root = b.object({{"k1", b.make(1)}, {"k2", b.make(2)}});
    b.add(root, "k1", b.make(10));
    b.set(root, "k2", b.make(20));
    b.add(root, "k3", b.make(30));
    json built = std::move(b).finish(root);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(built), R"({"k1":10,"k2":20,"k3":30})");

    // Mutate parsed document, iterate, and read from copies.
    json doc = json::parse(R"({"alpha":1,"beta":{"nested":"ok"}})");
    doc["gamma"] = 3;
    doc["delta"] = parsed_sub;
    EXPECT_EQ(doc.at("gamma").get<int>(), 3);
    EXPECT_EQ(doc.at("delta").at("x").get<int>(), 1);
    std::size_t count = 0;
    for (const auto& [k, v] : static_cast<const json&>(doc).items()) {
        (void)k;
        (void)v;
        ++count;
    }
    EXPECT_EQ(count, 4u);
    auto it = static_cast<const json&>(doc).find("beta");
    ASSERT_NE(it, static_cast<const json&>(doc).end());
    EXPECT_EQ(it.value().at("nested").get<std::string>(), "ok");
}

TEST(CanonicalJsonEscaping, FourKAliasingAndLargeAlignedAsciiLengthsMatchOracle) {
    auto scalar_escape = [](std::string_view value) -> std::string {
        constexpr char hex[] = "0123456789abcdef";
        std::string    out   = "\"";
        out.reserve(value.size() * 2 + 2);
        for (unsigned char b : value) {
            switch (b) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (b < 0x20u) {
                        out += "\\u00";
                        out.push_back(hex[b >> 4]);
                        out.push_back(hex[b & 0x0Fu]);
                    } else {
                        out.push_back(static_cast<char>(b));
                    }
            }
        }
        out.push_back('"');
        return out;
    };

    const std::size_t lengths[] = {1024, 4080, 4095, 4096, 4097, 4104, 8192, 65520, 65535, 65536, 65537, 65552};
    for (std::size_t len : lengths) {
        std::string ascii(len, 'a');
        for (std::size_t i = 0; i < len; ++i) ascii[i] = static_cast<char>('a' + (i % 26));
        const std::string actual = neograph::detail::canonical_json_bytes(json(ascii));
        EXPECT_EQ(actual.size(), len + 2);
        EXPECT_EQ(actual, scalar_escape(ascii));
    }

    // Large raw chunks separated by escapes/UTF-8 to exercise emit_raw non-aliasing path.
    std::string run1(4096, 'm');
    std::string run2(4096, 'n');
    for (std::size_t i = 0; i < run1.size(); ++i) {
        run1[i] = static_cast<char>('A' + (i % 26));
        run2[i] = static_cast<char>('a' + (i % 26));
    }
    const std::string mixed = run1 + "\n\xc3\xa9" + run2 + "\x01";
    EXPECT_EQ(neograph::detail::canonical_json_bytes(json(mixed)), scalar_escape(mixed));
}

TEST(JsonInitializerListAndNativePreservation, LazyPairStandaloneArrayMutationMixedFallbackAndConcurrentReads) {
    const json nested_obj = json{{"a", 1}, {"inner", json{{"k", "val"}, {"arr", json::array({10, 20})}}}};

    // Standalone lazy pair used as a 2-element array rather than an object member.
    json pair = json{"tag", nested_obj};
    ASSERT_TRUE(pair.is_array());
    ASSERT_EQ(pair.size(), 2u);
    EXPECT_EQ(pair[0].get<std::string>(), "tag");
    EXPECT_EQ(pair[1].at("a").get<int>(), 1);
    EXPECT_EQ(pair[1].at("inner").at("k").get<std::string>(), "val");
    const std::string expected_pair = R"(["tag",{"a":1,"inner":{"arr":[10,20],"k":"val"}}])";
    EXPECT_EQ(neograph::detail::canonical_json_bytes(pair), expected_pair);

    json pair_copy = pair;
    pair[1]["inner"]["k"] = 99;
    pair.push_back(true);
    EXPECT_EQ(pair.size(), 3u);
    EXPECT_EQ(pair[1].at("inner").at("k").get<int>(), 99);
    EXPECT_EQ(pair[2].get<bool>(), true);
    EXPECT_EQ(pair_copy.size(), 2u);
    EXPECT_EQ(pair_copy[1].at("inner").at("k").get<std::string>(), "val");
    EXPECT_EQ(nested_obj.at("inner").at("k").get<std::string>(), "val");

    // Mixed non-object array containing a lazy pair plus a scalar.
    const json mixed = json{json{"tag", nested_obj}, 42};
    ASSERT_TRUE(mixed.is_array());
    ASSERT_EQ(mixed.size(), 2u);
    EXPECT_EQ(mixed[0][0].get<std::string>(), "tag");
    EXPECT_EQ(mixed[0][1], nested_obj);
    EXPECT_EQ(mixed[1].get<int>(), 42);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(mixed),
              R"([["tag",{"a":1,"inner":{"arr":[10,20],"k":"val"}}],42])");

    // Embedded multi-level small parsed object (converted native) vs large parsed object (> 64 nodes, COW kept).
    const json small_parsed =
        json::parse(R"({"lvl1":{"lvl2":{"a":1,"b":[2,3,4],"c":{"d":"ok"}}},"x":true})");
    const json small_wrapped = json{{"small", small_parsed}, {"id", 7}};
    EXPECT_EQ(neograph::detail::canonical_json_bytes(small_wrapped),
              R"({"id":7,"small":{"lvl1":{"lvl2":{"a":1,"b":[2,3,4],"c":{"d":"ok"}}},"x":true}})");

    std::string large_text = R"({"items":[)";
    for (int i = 0; i < 80; ++i) {
        if (i > 0) large_text.push_back(',');
        large_text += R"({"i":)" + std::to_string(i) + "}";
    }
    large_text += "]}";
    const json large_parsed  = json::parse(large_text);
    const json large_wrapped = json{{"large", large_parsed}, {"ok", true}};
    EXPECT_EQ(large_wrapped.at("large").at("items").size(), 80u);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(large_wrapped),
              std::string(R"({"large":)") + large_text + R"(,"ok":true})");

    // Concurrent reads and lazy materialization on a shared standalone lazy pair.
    const json               shared_pair = json{"shared", nested_obj};
    std::atomic<std::size_t> mismatches{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] {
            for (int iter = 0; iter < 100; ++iter) {
                if (shared_pair.size() != 2u || shared_pair[0].get<std::string>() != "shared" ||
                    shared_pair[1].at("inner").at("arr").at(1).get<int>() != 20 ||
                    neograph::detail::canonical_json_bytes(shared_pair) !=
                        R"(["shared",{"a":1,"inner":{"arr":[10,20],"k":"val"}}])" ||
                    shared_pair.dump().empty()) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& r : readers) r.join();
    EXPECT_EQ(mismatches.load(), 0u);
}

TEST(JsonInitializerListAndNativePreservation, AdversarialReviewRegressions) {
    // 1. Nested standalone lazy pair: json{"outer", json{"inner", obj}}.
    const json inner_obj{{"k", 1}, {"arr", {10, 20}}};
    const json nested_pair{"outer", json{"inner", inner_obj}};
    ASSERT_TRUE(nested_pair.is_array());
    ASSERT_EQ(nested_pair.size(), 2u);
    EXPECT_EQ(nested_pair[0].get<std::string>(), "outer");
    ASSERT_TRUE(nested_pair[1].is_array());
    ASSERT_EQ(nested_pair[1].size(), 2u);
    EXPECT_EQ(nested_pair[1][0].get<std::string>(), "inner");
    EXPECT_EQ(nested_pair[1][1], inner_obj);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(nested_pair),
              R"(["outer",["inner",{"arr":[10,20],"k":1}]])");

    // 2. Iterating an unmaterialized lazy pair directly without operator[] first.
    const json lazy_iter_pair{"head", inner_obj};
    std::vector<std::string> pair_dumps;
    for (auto it = lazy_iter_pair.begin(); it != lazy_iter_pair.end(); ++it) {
        pair_dumps.push_back((*it).dump());
    }
    ASSERT_EQ(pair_dumps.size(), 2u);
    EXPECT_EQ(pair_dumps[0], R"("head")");
    EXPECT_EQ(json::parse(pair_dumps[1]), inner_obj);

    // 3. Deep unsorted strict duplicate-key scan (depth = 70 > RawVec<Frame, 32> inline capacity).
    std::string deep_valid;
    for (int d = 0; d < 70; ++d) {
        deep_valid += R"({"z":2,"a":)";
    }
    deep_valid += "42";
    for (int d = 0; d < 70; ++d) {
        deep_valid.push_back('}');
    }
    const json parsed_deep = neograph::detail::parse_json_strict(deep_valid);
    EXPECT_EQ(parsed_deep.dump().empty(), false);

    std::string deep_dup = R"({"b":1,"a":{"z":1,"a":)";
    for (int d = 2; d < 70; ++d) {
        deep_dup += R"({"y":2,"x":)";
    }
    deep_dup += "7";
    for (int d = 2; d < 70; ++d) {
        deep_dup.push_back('}');
    }
    deep_dup += R"(,"a":99}})";
    EXPECT_THROW((void)neograph::detail::parse_json_strict(deep_dup), std::invalid_argument);

    // 4. Empty non-native containers normalize cleanly across JsonTree / views / embedded wrappers.
    const json parsed_empty_obj = json::parse("{}");
    const json parsed_empty_arr = json::parse("[]");
    EXPECT_TRUE(parsed_empty_obj.is_object());
    EXPECT_TRUE(parsed_empty_obj.empty());
    EXPECT_TRUE(parsed_empty_arr.is_array());
    EXPECT_TRUE(parsed_empty_arr.empty());

    json empty_parent = json::parse(R"({"eo":{},"ea":[]})");
    const json eo_view = neograph::detail::JsonTree::view(
        empty_parent, neograph::detail::JsonTree::root(empty_parent).member("eo"));
    const json ea_detached = neograph::detail::JsonTree::detached_view(
        empty_parent, neograph::detail::JsonTree::root(empty_parent).member("ea"));
    EXPECT_TRUE(eo_view.is_object());
    EXPECT_TRUE(eo_view.empty());
    EXPECT_TRUE(ea_detached.is_array());
    EXPECT_TRUE(ea_detached.empty());

    const json wrapped_empty{{"empty_o", parsed_empty_obj}, {"empty_a", parsed_empty_arr}};
    EXPECT_EQ(neograph::detail::canonical_json_bytes(wrapped_empty), R"({"empty_a":[],"empty_o":{}})");

    // 5. Cross-mode json::iterator copy & move assignment between native and non-native containers.
    const json native_obj{{"k1", 1}, {"k2", 2}};
    const json parsed_obj = json::parse(R"({"p1":10,"p2":20})");
    auto it_cross = native_obj.begin();
    auto it_non_native = parsed_obj.begin();
    it_cross = it_non_native;
    EXPECT_EQ(it_cross.key(), "p1");
    EXPECT_EQ(it_cross.value().get<int>(), 10);
    it_cross = native_obj.begin();
    EXPECT_EQ(it_cross.key(), "k1");
    EXPECT_EQ(it_cross.value().get<int>(), 1);
    auto it_move_target = parsed_obj.begin();
    it_move_target = native_obj.begin();
    EXPECT_EQ(it_move_target.key(), "k1");
    auto it_move_back = native_obj.begin();
    it_move_back = parsed_obj.begin();
    EXPECT_EQ(it_move_back.key(), "p1");
}

TEST(JsonInitializerListAndNativePreservation, LazyBuilderArenaBorrowedImmCanonAndConcurrency) {
    // 1. Lazy JsonBuilder with bloom dedup (add/set last-writer-wins) & deep chain (> 32).
    neograph::detail::JsonBuilder b;
    auto* root = b.object({{"dup", b.make(1)}, {"str", b.make("hello")}});
    b.add(root, b.make("dup"), b.make(2));
    b.set(root, "dup", b.make(3));
    b.add(root, "num", b.make(-42));
    b.add(root, "empty_arr", b.array());
    b.add(root, "empty_obj", b.object());

    auto* deep = b.make(99);
    for (int d = 0; d < 40; ++d) {
        deep = b.object({{"d", deep}});
    }
    b.add(root, "deep", deep);
    const json built = std::move(b).finish(root);

    EXPECT_TRUE(built.is_object());
    EXPECT_FALSE(built.is_array());
    EXPECT_FALSE(built.empty());
    EXPECT_EQ(built.size(), 6u);
    EXPECT_TRUE(built.contains("dup"));
    EXPECT_FALSE(built.contains("missing_key"));
    EXPECT_EQ(built.at("dup").get<int>(), 3);
    EXPECT_EQ(built.at("str").get<std::string>(), "hello");
    EXPECT_EQ(built["num"].get<int>(), -42);
    EXPECT_TRUE(built["empty_arr"].is_array());
    EXPECT_TRUE(built["empty_arr"].empty());
    EXPECT_TRUE(built["empty_obj"].is_object());
    EXPECT_TRUE(built["empty_obj"].empty());

    // 2. BorrowedImm chains: initializer_list + JsonBuilder + parsed subdoc, plus mixed pair_imm + OwnedJson.
    const json parsed_sub = json::parse(R"({"x":1,"y":[10,20]})");
    const json il_with_lazy{{"built", built}, {"parsed", parsed_sub}, {"tag", "ok"}};
    EXPECT_EQ(il_with_lazy.at("built").at("dup").get<int>(), 3);
    EXPECT_EQ(il_with_lazy.at("parsed").at("y").at(1).get<int>(), 20);

    json mixed_nodes = json::object();
    mixed_nodes["n0"] = json{{"type", "add_one"}};
    json mixed_edges = json::array();
    mixed_edges.push_back(json{{"from", "__start__"}, {"to", "n0"}});
    const json mixed_def = {
        {"channels", json{{"counter", json{{"reducer", "overwrite"}}}}},
        {"nodes", std::move(mixed_nodes)},
        {"edges", std::move(mixed_edges)},
    };
    EXPECT_TRUE(mixed_def.at("channels").is_object());
    EXPECT_TRUE(mixed_def.at("nodes").is_object());
    EXPECT_EQ(mixed_def.at("nodes").size(), 1u);
    EXPECT_TRUE(mixed_def.at("edges").is_array());
    EXPECT_EQ(mixed_def.at("edges").size(), 1u);
    EXPECT_FALSE(mixed_def.dump().empty());
    EXPECT_EQ(neograph::detail::canonical_json_bytes(mixed_def),
              R"({"channels":{"counter":{"reducer":"overwrite"}},"edges":[{"from":"__start__","to":"n0"}],"nodes":{"n0":{"type":"add_one"}}})");

    json wt_target = json::object();
    wt_target["node"] = {{"type", "vnoop"}, {"barrier", {{"wait_for", json::array({"ghost"})}}}};
    EXPECT_TRUE(wt_target["node"].is_object());
    EXPECT_EQ(wt_target["node"]["type"].get<std::string>(), "vnoop");
    EXPECT_EQ(wt_target["node"]["barrier"]["wait_for"][0].get<std::string>(), "ghost");

    // O(1) immutable subview copy & COW isolation on mutation.
    const json sub = il_with_lazy.at("parsed");
    json       sub_copy(sub);
    EXPECT_EQ(sub_copy, parsed_sub);
    sub_copy["x"] = 777;
    EXPECT_EQ(sub.at("x").get<int>(), 1);
    EXPECT_EQ(il_with_lazy.at("parsed").at("x").get<int>(), 1);
    EXPECT_EQ(sub_copy.at("x").get<int>(), 777);

    // 3. Zero-materialization JsonTree + watch_part + CanonOut boundary lengths (0, 15, 16, 4095, 4096, 4097).
    const auto rn = neograph::detail::JsonTree::root(built);
    ASSERT_TRUE(rn.is_object());
    EXPECT_EQ(rn.size(), 6u);
    const auto deep_node = rn.member("deep");
    ASSERT_TRUE(deep_node.is_object());
    const auto watch_m =
        neograph::detail::canonical_json_bytes_measured(built, deep_node.identity());
    EXPECT_GT(watch_m.part_charge, 0u);
    EXPECT_EQ(neograph::detail::canonical_json_bytes(built), watch_m.text);

    for (std::size_t len : {std::size_t{0}, std::size_t{15}, std::size_t{16},
                            std::size_t{4095}, std::size_t{4096}, std::size_t{4097}}) {
        const std::string payload(len, 'a');
        neograph::detail::JsonBuilder lb;
        auto* lr = lb.object({{"p", lb.make(payload)}});
        const json lj = std::move(lb).finish(lr);
        EXPECT_EQ(neograph::detail::canonical_json_bytes(lj),
                  std::string(R"({"p":")") + payload + R"("})");
        EXPECT_EQ(neograph::detail::canonical_json_bytes_unchecked(lj),
                  std::string(R"({"p":")") + payload + R"("})");
    }

    // 4. 4-thread concurrent readers & lazy materializers on shared JsonImmBuilderState.
    neograph::detail::JsonBuilder cb;
    auto* c_nested = cb.array({cb.make(10), cb.make(20)});
    auto* c_root   = cb.object({{"k", cb.make("v")}, {"arr", c_nested}, {"sub", cb.make(parsed_sub)}});
    const json shared_built = std::move(cb).finish(c_root);
    const std::string expected_canon = R"({"arr":[10,20],"k":"v","sub":{"x":1,"y":[10,20]}})";

    std::atomic<std::size_t> mismatches{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&] {
            for (int iter = 0; iter < 100; ++iter) {
                json local_copy(shared_built);
                local_copy["t"] = iter;
                if (shared_built.at("k").get<std::string>() != "v" ||
                    shared_built.at("arr").at(1).get<int>() != 20 ||
                    shared_built.at("sub").at("x").get<int>() != 1 ||
                    neograph::detail::canonical_json_bytes(shared_built) != expected_canon ||
                    shared_built.dump().empty() ||
                    local_copy.at("t").get<int>() != iter) {
                    mismatches.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& r : readers) r.join();
    EXPECT_EQ(mismatches.load(), 0u);

    // 5. BorrowedImm wrapping an inner JsonImmBuilderState containing OwnedJson must stay non-destructive
    // across outer has_raw_ / write-through move / concurrent readers, and DAG OwnedJson handles must not move twice.
    json inner_mut = json::object();
    inner_mut["payload"] = {{"k", "v"}, {"nums", json::array({1, 2, 3})}};
    const json inner_lazy = {
        {"inner_tag", json{{"ok", true}}},
        {"owned_sub", std::move(inner_mut)},
    };
    // Borrow inner_lazy inside outer raw-containing JsonBuilder.
    json raw_owner = json::object();
    const auto raw_tok = neograph::detail::JsonTree::make_raw(raw_owner, "[1,2]");
    neograph::detail::JsonBuilder ob_raw;
    auto* ob_raw_root = ob_raw.object({
        {"borrowed", ob_raw.make(inner_lazy)},
        {"raw_tok", ob_raw.copy(raw_tok)},
    });
    const json finished_raw = std::move(ob_raw).finish(ob_raw_root);
    EXPECT_EQ(finished_raw.at("borrowed").at("owned_sub").at("payload").at("k").get<std::string>(), "v");
    // Borrow inner_lazy inside an initializer_list and write-through move it into a target.
    json outer_wt = json::object();
    outer_wt["wrapped"] = {{"borrowed", inner_lazy}, {"tag", json{{"n", 7}}}};
    EXPECT_EQ(outer_wt.at("wrapped").at("borrowed").at("owned_sub").at("payload").at("k").get<std::string>(), "v");
    // inner_lazy itself and its OwnedJson child must remain intact!
    EXPECT_EQ(inner_lazy.at("owned_sub").at("payload").at("k").get<std::string>(), "v");
    EXPECT_EQ(inner_lazy.at("owned_sub").at("payload").at("nums").at(2).get<int>(), 3);

    // Concurrent outer borrow + inner lazy materialization under TSan.
    std::atomic<std::size_t> borrow_race_err{0};
    const json inner_race = {{"a", json{{"x", 1}}}, {"owned", json::array({10, 20})}};
    std::vector<std::thread> borrow_threads;
    for (int t = 0; t < 4; ++t) {
        borrow_threads.emplace_back([&, t] {
            json t_raw_owner = json::object();
            const auto t_raw = neograph::detail::JsonTree::make_raw(t_raw_owner, "42");
            for (int iter = 0; iter < 50; ++iter) {
                neograph::detail::JsonBuilder tb;
                auto* tr = tb.object({{"in", tb.make(inner_race)}, {"r", tb.copy(t_raw)}});
                const json built_r = std::move(tb).finish(tr);
                if (built_r.at("in").at("owned").at(1).get<int>() != 20 ||
                    inner_race.at("owned").at(0).get<int>() != 10 ||
                    (t % 2 == 0 && inner_race.dump().empty())) {
                    borrow_race_err.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& bt : borrow_threads) bt.join();
    EXPECT_EQ(borrow_race_err.load(), 0u);

    // Single-builder DAG reuse of OwnedJson handle (with and without has_raw_).
    json boxed_dag = json::object();
    boxed_dag["items"] = json::array({7, 8});
    for (bool with_raw : {false, true}) {
        neograph::detail::JsonBuilder db;
        auto* reused = db.make(boxed_dag);
        auto* d_arr  = db.array({reused, reused});
        auto* d_root = with_raw
                           ? db.object({{"a", reused}, {"b", reused}, {"arr", d_arr}, {"raw", db.copy(raw_tok)}})
                           : db.object({{"a", reused}, {"b", reused}, {"arr", d_arr}});
        const json dj = std::move(db).finish(d_root);
        EXPECT_EQ(dj.at("a").at("items").at(1).get<int>(), 8);
        EXPECT_EQ(dj.at("b").at("items").at(1).get<int>(), 8);
        EXPECT_EQ(dj.at("arr").at(0).at("items").at(0).get<int>(), 7);
        EXPECT_EQ(dj.at("arr").at(1).at("items").at(1).get<int>(), 8);
    }

    // Tagged JsonBuilderNode* passed to JsonTree::arr_append and JsonTree::put_member.
    const json lazy_src = {
        {"pair", json{{"k", "v"}}},
        {"sub_arr", json::array({11, 22})},
    };
    const auto lazy_root = neograph::detail::JsonTree::root(lazy_src);
    ASSERT_TRUE(lazy_root.is_object());
    const auto lazy_sub = lazy_root.member("pair");
    json dst_arr = json::array();
    json dst_obj = json::object();
    const auto arr_mut = neograph::detail::JsonTree::mutable_root(dst_arr);
    const auto obj_mut = neograph::detail::JsonTree::mutable_root(dst_obj);
    neograph::detail::JsonTree::arr_append(arr_mut, lazy_sub);
    neograph::detail::JsonTree::put_member(dst_obj, obj_mut, "copied", lazy_sub);
    EXPECT_EQ(dst_arr.at(0).at("k").get<std::string>(), "v");
    EXPECT_EQ(dst_obj.at("copied").at("k").get<std::string>(), "v");

    // Non-native (>64-node parsed JSON) tagged JsonBuilderNode* passed to arr_append and put_member.
    std::string big_text = "{";
    for (int i = 0; i < 70; ++i) {
        if (i > 0) big_text.push_back(',');
        big_text += "\"k" + std::to_string(i) + "\":" + std::to_string(i);
    }
    big_text.push_back('}');
    const json big_parsed = json::parse(big_text);
    const json lazy_nn    = {{"big", big_parsed}, {"tag", json{{"ok", true}}}};
    const auto nn_root    = neograph::detail::JsonTree::root(lazy_nn);
    ASSERT_TRUE(nn_root.is_object());
    neograph::detail::JsonTree::arr_append(arr_mut, nn_root);
    neograph::detail::JsonTree::put_member(dst_obj, obj_mut, "copied_nn", nn_root);
    EXPECT_EQ(dst_arr.at(1).at("big").at("k69").get<int>(), 69);
    EXPECT_EQ(dst_obj.at("copied_nn").at("big").at("k69").get<int>(), 69);
    EXPECT_FALSE(dst_arr.dump().empty());
    EXPECT_FALSE(dst_obj.dump().empty());
    EXPECT_FALSE(neograph::detail::canonical_json_bytes(dst_obj).empty());
}

}  // namespace

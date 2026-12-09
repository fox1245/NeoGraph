#pragma once

#include <array>
#include <string_view>

namespace neograph::test_fixtures {

struct CanonicalJsonGoldenVector {
    std::string_view name;
    std::string_view input_json;
    std::string_view expected_canonical;
    std::string_view preamble;
    std::string_view domain;
    std::string_view expected_identity;
};

inline constexpr std::array<CanonicalJsonGoldenVector, 8> kCanonicalJsonGoldenVectors{{
    {
        "empty_object",
        "{}",
        "{}",
        "neograph-test/v1",
        "empty-obj",
        "sha256:dcab18ab00fbbcad6e03147b0e2c960b96d757868b253929ea5fe7ffa5d5b051",
    },
    {
        "empty_array",
        "[ ]",
        "[]",
        "neograph-test/v1",
        "empty-arr",
        "sha256:f20bd48bbc3d2baf68cc6facec8a0124f1b2b17007063b50d9eb9e79e63e1d28",
    },
    {
        "booleans_and_null",
        R"JSON({"t":true,"f":false,"n":null,"arr":[true,false,null]})JSON",
        R"JSON({"arr":[true,false,null],"f":false,"n":null,"t":true})JSON",
        "neograph-test/v1",
        "bool-null",
        "sha256:78f3b5b60cdc72888a7bb92dfa4953d083bbabea5a87d5e42344b456d7fedaaa",
    },
    {
        "unsigned_byte_key_order",
        R"JSON({"\ud83d\ude00":8,"\uac00":7,"\u20ac":6,"\u00e9":5,"z":4,"a":3,"_":2,"Z":1})JSON",
        "{\"Z\":1,\"_\":2,\"a\":3,\"z\":4,\"\xc3\xa9\":5,\"\xe2\x82\xac\":6,\"\xea\xb0\x80\":7,\"\xf0\x9f\x98\x80\":8}",
        "neograph-test/v1",
        "byte-sort",
        "sha256:c7ebb04357d4987a30f00bd8093ab8e9a92077d3f9e85fcd1f3709f7e5b64324",
    },
    {
        "string_escapes_and_controls",
        R"JSON({"s":"a\"b\\c\b\f\n\r\t\u0001\u001f"})JSON",
        R"JSON({"s":"a\"b\\c\b\f\n\r\t\u0001\u001f"})JSON",
        "neograph-test/v1",
        "escapes",
        "sha256:15873c3ca79ac8941f542b169223c559b8e398e5742b494eab4cc21b2825eaea",
    },
    {
        "int64_uint64_edges",
        R"JSON({"zero":0,"neg_one":-1,"min_i64":-9223372036854775808,"max_i64":9223372036854775807,"max_u64":18446744073709551615})JSON",
        R"JSON({"max_i64":9223372036854775807,"max_u64":18446744073709551615,"min_i64":-9223372036854775808,"neg_one":-1,"zero":0})JSON",
        "neograph-test/v1",
        "int-edges",
        "sha256:abffb4aef659cf21f578cc1f808deff83f2fa879bfc5ae7fd077254c53e93695",
    },
    {
        "canonical_doubles",
        R"JSON({"zero_f":0.0,"neg_zero":-0.0,"half":0.5,"neg_quarter":-12.25})JSON",
        R"JSON({"half":0.5,"neg_quarter":-12.25,"neg_zero":0,"zero_f":0})JSON",
        "neograph-test/v1",
        "doubles",
        "sha256:ab53517dc0fb05533a015bb61fb6d1bffc0fba5317f4d1242b65143d15e61402",
    },
    {
        "nested_containers",
        R"JSON({"b":[{"y":2,"x":1},{}],"a":{"inner":[false,null,"\"hi\\n\""]}})JSON",
        R"JSON({"a":{"inner":[false,null,"\"hi\\n\""]},"b":[{"x":1,"y":2},{}]})JSON",
        "neograph-test/v1",
        "nested",
        "sha256:def41db332b00eeb6004391c1f93c824a70f7a9896688ffe316401ec1f292e22",
    },
}};

}  // namespace neograph::test_fixtures

// Every byte sequence of one to three bytes, and every four-byte sequence whose fourth byte is one of the
// continuation boundary values or a middle one, handed to the canonical writer and the owned copy as a string value
// and to the strict parser inside a quoted text, each behind 0 to 8 plain ASCII bytes, gives what the copy of the
// present code in canonical_json_oracle.h gives: the same bytes or value shape, or the same exception type and
// message. The sequences are split by their first byte and a quarter of their second over 1024 tests that run in
// parallel: several CPU hours in all, so the executable is built only with NEOGRAPH_BUILD_UTF8_ENUMERATION_TESTS=ON
// (a bounded enumeration in test_canonical_json_utf8_bounded.cpp runs in the default suite).
#include "canonical_json_enumeration.h"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {

using namespace neograph_canonical_json_enumeration;

// A part of the sequences: one first byte, and a quarter of the values of the second.
constexpr int kSecondByteParts = 4;
constexpr int kSecondBytesPerPart = 0x100 / kSecondByteParts;

class EverySequenceFromAFirstByte : public ::testing::TestWithParam<int> {};

std::string part_name(const ::testing::TestParamInfo<int>& info) {
    static constexpr char hex[] = "0123456789abcdef";
    const int             first = info.param / kSecondByteParts;
    const int             from  = (info.param % kSecondByteParts) * kSecondBytesPerPart;
    return std::string("first_") + hex[first >> 4] + hex[first & 0x0f] + "_second_from_" + hex[from >> 4] +
           hex[from & 0x0f];
}

}  // namespace

TEST_P(EverySequenceFromAFirstByte, GivesTheSameResultsAsThePresentCode) {
    const int                    first = GetParam() / kSecondByteParts;
    const int                    from  = (GetParam() % kSecondByteParts) * kSecondBytesPerPart;
    Comparison                   comparison;
    Enumeration                  enumeration(comparison);
    std::array<unsigned char, 4> bytes{static_cast<unsigned char>(first), 0, 0, 0};
    if (from == 0) enumeration.sequence(bytes.data(), 1, kEveryOffset);
    for (int second = from; second < from + kSecondBytesPerPart; ++second) {
        bytes[1] = static_cast<unsigned char>(second);
        enumeration.sequence(bytes.data(), 2, kEveryOffset);
        for (unsigned third = 0; third < 0x100; ++third) {
            bytes[2] = static_cast<unsigned char>(third);
            enumeration.sequence(bytes.data(), 3, kEveryOffset);
            for (const unsigned char fourth : kBoundaryBytes) {
                bytes[3] = fourth;
                enumeration.sequence(bytes.data(), 4, kEveryOffset);
            }
        }
    }
    comparison.finish(part_name(::testing::TestParamInfo<int>(GetParam(), 0)));
}

INSTANTIATE_TEST_SUITE_P(CanonicalJsonUtf8Enumeration, EverySequenceFromAFirstByte,
                         ::testing::Range(0, 0x100 * kSecondByteParts), part_name);

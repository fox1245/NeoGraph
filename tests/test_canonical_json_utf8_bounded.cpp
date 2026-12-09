// A bounded enumeration of byte sequences for the default suite (the full one is
// test_canonical_json_utf8_enumeration.cpp, built with NEOGRAPH_BUILD_UTF8_ENUMERATION_TESTS=ON): every sequence of
// one and two bytes, alone, ending at, across and right after the boundary of two words; every first and second
// byte with the boundary values for the third, and for the third and (the continuation edges and the bytes just
// outside them) the fourth, across that boundary. Each goes
// to the canonical writer (and, for one and two bytes, the owned copy) as a string value and quoted to the strict
// parse, against the copy of the present code.
#include "canonical_json_enumeration.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <initializer_list>
#include <string>

namespace {

using namespace neograph_canonical_json_enumeration;

// The sequence starts at the last byte of the first word, so that from two bytes on it crosses into the second.
constexpr std::size_t kAcrossTheWordBoundary = 7;
// Alone (no word is read), ending at the end of the first word (for two bytes), across it, and right after it.
constexpr std::initializer_list<std::size_t> kAroundTheWordBoundary{0, 6, kAcrossTheWordBoundary, 8};

// Four-byte sequences in four groups of first bytes, so that the groups run in parallel. Their fourth byte takes
// the edges of the continuation range and the bytes just outside them.
constexpr int                          kFirstByteGroups = 4;
constexpr std::array<unsigned char, 4> kFourthBytes{0x7f, 0x80, 0xbf, 0xc0};

class FourByteSequencesOfAGroupOfFirstBytes : public ::testing::TestWithParam<int> {};

}  // namespace

TEST(CanonicalJsonUtf8, EverySequenceOfOneOrTwoBytesAroundAWordBoundaryGivesTheSameResults) {
    Comparison                   comparison;
    Enumeration                  enumeration(comparison);
    std::array<unsigned char, 2> bytes{};
    for (unsigned first = 0; first < 0x100; ++first) {
        bytes[0] = static_cast<unsigned char>(first);
        enumeration.sequence(bytes.data(), 1, kAroundTheWordBoundary);
        for (unsigned second = 0; second < 0x100; ++second) {
            bytes[1] = static_cast<unsigned char>(second);
            enumeration.sequence(bytes.data(), 2, kAroundTheWordBoundary);
        }
    }
    comparison.finish("one and two bytes");
}

// Among them a valid sequence followed by a continuation byte (c3 a9 80), which the writer must refuse.
TEST(CanonicalJsonUtf8, EveryFirstAndSecondByteWithABoundaryThirdByteGivesTheSameResults) {
    Comparison                   comparison;
    Enumeration                  enumeration(comparison, false);
    std::array<unsigned char, 3> bytes{};
    for (unsigned first = 0; first < 0x100; ++first) {
        bytes[0] = static_cast<unsigned char>(first);
        for (unsigned second = 0; second < 0x100; ++second) {
            bytes[1] = static_cast<unsigned char>(second);
            for (const unsigned char third : kBoundaryBytes) {
                bytes[2] = third;
                enumeration.sequence(bytes.data(), 3, {kAcrossTheWordBoundary});
            }
        }
    }
    comparison.finish("three bytes");
}

TEST_P(FourByteSequencesOfAGroupOfFirstBytes, WithBoundaryThirdAndFourthBytesGiveTheSameResults) {
    constexpr int                firsts_per_group = 0x100 / kFirstByteGroups;
    Comparison                   comparison;
    Enumeration                  enumeration(comparison, false);
    std::array<unsigned char, 4> bytes{};
    for (int first = GetParam() * firsts_per_group; first < (GetParam() + 1) * firsts_per_group; ++first) {
        bytes[0] = static_cast<unsigned char>(first);
        for (unsigned second = 0; second < 0x100; ++second) {
            bytes[1] = static_cast<unsigned char>(second);
            for (const unsigned char third : kBoundaryBytes) {
                bytes[2] = third;
                for (const unsigned char fourth : kFourthBytes) {
                    bytes[3] = fourth;
                    enumeration.sequence(bytes.data(), 4, {kAcrossTheWordBoundary});
                }
            }
        }
    }
    comparison.finish("four bytes, first byte group " + std::to_string(GetParam()));
}

INSTANTIATE_TEST_SUITE_P(CanonicalJsonUtf8, FourByteSequencesOfAGroupOfFirstBytes,
                         ::testing::Range(0, kFirstByteGroups));

// The words the writer skips and the bytes it tests one by one must agree on which bytes are written as they are:
// every byte value repeated over two words, and alone at every position of two words of letters.
TEST(CanonicalJsonUtf8, EveryByteAtEveryPositionOfTwoWordsGivesTheSameBytes) {
    Comparison  comparison;
    StringValue string;
    for (unsigned byte = 0; byte < 0x100; ++byte) {
        std::string repeated(16, static_cast<char>(byte));
        const auto  write = [&](const std::string& bytes) {
            const json& value = string.with(bytes);
            comparison.compare(
                "canonical_json_bytes", bytes, [&](std::string& out) { out = product::canonical_json_bytes(value); },
                [&](std::string& out) { out = oracle::canonical_json_bytes(value); });
        };
        write(repeated);
        for (std::size_t position = 0; position < 16; ++position) {
            std::string letters(16, 'q');
            letters[position] = static_cast<char>(byte);
            write(letters);
        }
    }
    comparison.finish("every byte at every position of two words");
}

// Every byte directly inside a quoted text, the quote, the backslash and the control bytes among them.
TEST(CanonicalJsonUtf8, EveryByteAloneInAQuotedTextGivesTheSameResult) {
    Comparison  comparison;
    Enumeration enumeration(comparison);
    for (unsigned byte = 0; byte < 0x100; ++byte) {
        const std::string text{'"', static_cast<char>(byte), '"'};
        enumeration.as_text(text);
    }
    comparison.finish("every byte alone in a quoted text");
}

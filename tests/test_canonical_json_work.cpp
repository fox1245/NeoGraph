// The work of the canonical writer, the owned copy and the strict parser on a few shapes of value, counted: the
// heap allocations through the replaced global allocation functions (json documents take their memory from their
// own allocator, so they are not among them), the counters of canonical_json.h, and the v3 layer's counters
// (deep copies, strict tree walks, member lookups). The executable replaces the allocation functions, so it holds
// no other tests. Allocation counts depend on the standard library (a debug runtime allocates for its own checks),
// so they are printed everywhere and pinned with libstdc++ only, as the step allocation count is.
#include "../src/core/canonical_json.h"
#include "../src/core/json_tree.h"
#include "../src/core/v3_layer_work_counts.h"

#include <neograph/json.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

// Every replaceable form of new and delete goes to one allocator, so memory from any of them is released by the
// matching delete. Counting is on only inside a CountedRegion.
namespace {
std::atomic<bool>          g_counting{false};
std::atomic<std::uint64_t> g_allocations{0};

void note_allocation() {
    if (g_counting.load(std::memory_order_relaxed)) g_allocations.fetch_add(1, std::memory_order_relaxed);
}

void* allocate(std::size_t size) {
    note_allocation();
    if (void* block = std::malloc(size == 0 ? 1 : size)) return block;
    throw std::bad_alloc();
}

void* allocate_aligned(std::size_t size, std::size_t alignment) {
    note_allocation();
#if defined(_MSC_VER)
    if (void* block = _aligned_malloc(size == 0 ? 1 : size, alignment)) return block;
#else
    const std::size_t rounded = ((size == 0 ? 1 : size) + alignment - 1) / alignment * alignment;
    if (void* block = std::aligned_alloc(alignment, rounded)) return block;
#endif
    throw std::bad_alloc();
}

void release_aligned(void* block) noexcept {
#if defined(_MSC_VER)
    _aligned_free(block);
#else
    std::free(block);
#endif
}
}  // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocate(size); } catch (const std::bad_alloc&) { return nullptr; }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try { return allocate(size); } catch (const std::bad_alloc&) { return nullptr; }
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return allocate_aligned(size, static_cast<std::size_t>(alignment)); } catch (const std::bad_alloc&) { return nullptr; }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try { return allocate_aligned(size, static_cast<std::size_t>(alignment)); } catch (const std::bad_alloc&) { return nullptr; }
}

void operator delete(void* block) noexcept { std::free(block); }
void operator delete[](void* block) noexcept { std::free(block); }
void operator delete(void* block, std::size_t) noexcept { std::free(block); }
void operator delete[](void* block, std::size_t) noexcept { std::free(block); }
void operator delete(void* block, const std::nothrow_t&) noexcept { std::free(block); }
void operator delete[](void* block, const std::nothrow_t&) noexcept { std::free(block); }
void operator delete(void* block, std::align_val_t) noexcept { release_aligned(block); }
void operator delete[](void* block, std::align_val_t) noexcept { release_aligned(block); }
void operator delete(void* block, std::size_t, std::align_val_t) noexcept { release_aligned(block); }
void operator delete[](void* block, std::size_t, std::align_val_t) noexcept { release_aligned(block); }
void operator delete(void* block, std::align_val_t, const std::nothrow_t&) noexcept { release_aligned(block); }
void operator delete[](void* block, std::align_val_t, const std::nothrow_t&) noexcept { release_aligned(block); }

namespace {

using neograph::json;
using neograph::detail::CanonicalJsonWorkCounts;
using neograph::detail::MAX_JSON_DEPTH;
using neograph::detail::V3LayerWorkCountsSnapshot;

struct Work {
    std::uint64_t             allocations = 0;
    CanonicalJsonWorkCounts   counts;
    V3LayerWorkCountsSnapshot layer;
};

// The work of one call, its result kept alive until the counting stopped.
template <class Call>
Work measure(Call&& call) {
    neograph::detail::reset_canonical_json_work_counts();
    neograph::detail::reset_v3_layer_work_counts();
    Work work;
    {
        neograph::detail::V3LayerWorkScope scope;
        g_allocations.store(0);
        g_counting.store(true);
        auto result = call();
        g_counting.store(false);
        work.allocations = g_allocations.load();
        (void)result;
    }
    work.counts = neograph::detail::canonical_json_work_counts();
    work.layer  = neograph::detail::v3_layer_work_counts();
    return work;
}

// What a value holds, as the counts depend on it.
struct Stats {
    std::size_t objects          = 0;
    std::size_t members          = 0;
    std::size_t strings          = 0;  // string values and member names
    std::size_t unsorted_objects = 0;  // objects whose member names are not in strictly increasing byte order
    std::size_t members_of_unsorted_objects = 0;
};

void collect(neograph::detail::JsonNode value, Stats& stats) {
    if (value.is_string()) {
        ++stats.strings;
    } else if (value.is_array()) {
        for (const auto item : value.elements()) collect(item, stats);
    } else if (value.is_object()) {
        ++stats.objects;
        bool                             in_order = true;
        std::optional<std::string_view>  previous;
        for (const auto member : value.members()) {
            ++stats.members;
            ++stats.strings;
            const std::string_view name = member.name();
            if (previous && !(*previous < name)) in_order = false;
            previous = name;
            collect(member.value(), stats);
        }
        if (!in_order) {
            ++stats.unsorted_objects;
            stats.members_of_unsorted_objects += value.size();
        }
    }
}

struct Shape {
    std::string name;
    std::string text;
};

std::vector<Shape> shapes() {
    std::vector<Shape> result;
    result.push_back({"a long string", "\"" + std::string(4096, 'x') + "\""});
    std::string sorted   = "{";
    std::string reversed = "{";
    for (int index = 0; index < 16; ++index) {
        const std::string member  = "\"k" + std::to_string(10 + index) + "\":\"" + std::string(24, 'v') + "\"";
        const std::string mirrored = "\"k" + std::to_string(25 - index) + "\":\"" + std::string(24, 'v') + "\"";
        sorted += (index ? "," : "") + member;
        reversed += (index ? "," : "") + mirrored;
    }
    result.push_back({"sorted members", sorted + "}"});
    result.push_back({"reversed members", reversed + "}"});
    std::string records = "{\"items\":[";
    for (int index = 0; index < 20; ++index) {
        records += (index ? "," : "") + std::string("{\"id\":") + std::to_string(index) + ",\"name\":\"n" +
                   std::to_string(index) + "\",\"tags\":[\"a\",\"b\"]}";
    }
    records += "],\"meta\":{\"count\":20,\"kind\":\"list\"}}";
    result.push_back({"nested records", records});
    result.push_back({"empty containers", R"({"a":[],"b":{},"c":[{}]})"});
    result.push_back({"escapes and unicode", R"(["line\nbreak","quote\"d","é日","tab\tend","\u0001"])"});
    return result;
}

void print(const std::string& shape, const char* entry, const Work& work) {
    std::cout << "[work] " << shape << " / " << entry << ": allocations " << work.allocations << ", sorts "
              << work.counts.object_sorts << ", name sets " << work.counts.member_name_sets << ", string passes "
              << work.counts.string_byte_passes << ", text passes " << work.counts.text_byte_passes
              << ", deep copies " << work.layer.json_deep_copies << ", tree walks "
              << work.layer.strict_tree_validations << ", lookups " << work.layer.member_lookups << std::endl;
    ::testing::Test::RecordProperty(shape + " / " + entry + " allocations", std::to_string(work.allocations));
}

}  // namespace

TEST(CanonicalJsonWork, CanonicalWritingAllocatesOnceSortsOnlyObjectsOutOfOrderAndPassesTwiceOverEveryString) {
    for (const auto& shape : shapes()) {
        SCOPED_TRACE(shape.name);
        const json value = json::parse(shape.text);
        Stats      stats;
        collect(neograph::detail::JsonTree::root(value), stats);
        std::string written;
        const Work  work = measure([&] {
            written = neograph::detail::canonical_json_bytes(value);
            return 0;
        });
        print(shape.name, "canonical_json_bytes", work);
        std::cout << "[work] " << shape.name << " / canonical_json_bytes: " << written.size() << " bytes in "
                  << written.capacity() << std::endl;
        EXPECT_EQ(work.counts.object_sorts, stats.unsorted_objects);
        EXPECT_EQ(work.counts.string_byte_passes, 2 * stats.strings);
        EXPECT_EQ(work.counts.member_name_sets, 0u);
        EXPECT_EQ(work.counts.text_byte_passes, 0u);
        EXPECT_EQ(work.layer.strict_tree_validations, 1u);
        EXPECT_EQ(work.layer.json_deep_copies, 0u);
        // The output is allocated once, at the size of the limit walk, and an object out of order lists its members
        // once to sort them. No number in these shapes is long enough to need memory of its own.
#if defined(__GLIBCXX__)
        ASSERT_GT(written.size(), std::string().capacity());
        EXPECT_EQ(work.allocations, 1 + stats.unsorted_objects);
#endif
    }
}

TEST(CanonicalJsonWork, AnOwnedCopyIsOneCopyIntoOneDocumentWithoutALookupPerMember) {
    for (const auto& shape : shapes()) {
        SCOPED_TRACE(shape.name);
        const json value = json::parse(shape.text);
        Stats      stats;
        collect(neograph::detail::JsonTree::root(value), stats);
        const Work work = measure([&] { return neograph::detail::owned_json_copy(value); });
        print(shape.name, "owned_json_copy", work);
        EXPECT_EQ(work.layer.json_deep_copies, 1u);
        EXPECT_EQ(work.layer.member_lookups, 0u);
        EXPECT_EQ(work.layer.strict_tree_validations, 2u);
        EXPECT_EQ(work.counts.member_name_sets, stats.unsorted_objects);
        EXPECT_EQ(work.counts.string_byte_passes, stats.strings);
        EXPECT_EQ(work.counts.object_sorts, 0u);
        // Shared immutable COW roots avoid re-allocating string payloads on owned_json_copy,
        // leaving only unsorted-object sets on ::operator new.
#if defined(__GLIBCXX__)
        EXPECT_EQ(work.allocations, stats.members_of_unsorted_objects);
#endif
    }
}

TEST(CanonicalJsonWork, AStrictParseOfAcceptedTextWalksNeitherTheTextNorTheCanonicalBytes) {
    for (const auto& shape : shapes()) {
        SCOPED_TRACE(shape.name);
        Stats       stats;
        std::size_t root_heap_string = 0;
        {
            const json parsed    = json::parse(shape.text);
            const auto root_node = neograph::detail::JsonTree::root(parsed);
            collect(root_node, stats);
#if defined(__GLIBCXX__)
            root_heap_string = (root_node.is_string() && root_node.as_string().size() > std::string().capacity())
                                   ? 1u
                                   : 0u;
#endif
        }
        const Work work = measure([&] { return neograph::detail::parse_json_strict(shape.text); });
        print(shape.name, "parse_json_strict", work);
        EXPECT_EQ(work.counts.text_byte_passes, 0u);
        EXPECT_EQ(work.counts.member_name_sets, stats.unsorted_objects);
        EXPECT_EQ(work.counts.object_sorts, 0u);
        EXPECT_EQ(work.counts.string_byte_passes, stats.strings);
        EXPECT_EQ(work.layer.strict_tree_validations, 2u);
        EXPECT_EQ(work.layer.json_deep_copies, 0u);
        // Only the duplicate check's set and a standalone root heap string allocate via ::operator new.
#if defined(__GLIBCXX__)
        EXPECT_EQ(work.allocations, stats.members_of_unsorted_objects + root_heap_string);
#endif
    }
}

// A text the reader refuses is still scanned for its depth, so that a text too deep reports the depth whatever else
// is wrong with it.
TEST(CanonicalJsonWork, AStrictParseOfRefusedTextScansItsDepth) {
    for (const std::string& text : std::vector<std::string>{"[1,]", "{\"a\":1", std::string(MAX_JSON_DEPTH + 1, '[')}) {
        const Work work = measure([&] {
            try {
                (void)neograph::detail::parse_json_strict(text);
            } catch (const std::exception&) {
            }
            return 0;
        });
        EXPECT_EQ(work.counts.text_byte_passes, 1u) << text;
    }
}

// The output is reserved at the length the writer writes, which the limit walk gives exactly but for
// floating-point numbers (taken at their 32-byte charge): a small value fits the string's own buffer and allocates
// nothing; many one-digit numbers or newlines (charged 32 and 6 bytes, written in 1 and 2) are written into one
// allocation of their length; floating-point numbers are written into one allocation of at most twice their length,
// or shrunk to that when they are short.
TEST(CanonicalJsonWork, ASmallValueIsWrittenWithoutAnAllocation) {
    for (const json& value : {json(5), json(-12), json("abc"), json(true), json(nullptr), json::parse("[1,2]"),
                              json::parse(R"({"a":1})")}) {
        (void)neograph::detail::canonical_json_bytes(value);
        std::string written;
        const Work  work = measure([&] {
            written = neograph::detail::canonical_json_bytes(value);
            return 0;
        });
        std::cout << "[work] " << written << ": allocations " << work.allocations << std::endl;
#if defined(__GLIBCXX__)
        ASSERT_LE(written.size(), std::string().capacity()) << written;
        EXPECT_EQ(work.allocations, 0u) << written;
#endif
    }
}

TEST(CanonicalJsonWork, ACanonicalTextIsAllocatedOnceAndKeepsAtMostTwiceItsLengthInCapacity) {
    std::string digits = "[0";
    for (int index = 1; index < 10000; ++index) digits += ",0";
    digits += "]";
    json reals = json::array();
    for (int index = 1; index <= 10000; ++index) {
        reals.push_back(1.0 + index * std::numeric_limits<double>::epsilon());
    }
    json short_reals = json::array();
    for (int index = 0; index < 10000; ++index) short_reals.push_back(0.5);
    const json numbers  = json::parse(digits);
    const json controls = json(std::string(10000, '\n'));
    struct Case {
        const char* name;
        const json* value;
        bool        exact;  // the written length is known before writing
    };
    for (const Case& item : {Case{"10000 one-digit numbers", &numbers, true}, Case{"10000 newlines", &controls, true},
                             Case{"10000 floating-point numbers", &reals, false},
                             Case{"10000 short floating-point numbers", &short_reals, false}}) {
        SCOPED_TRACE(item.name);
        (void)neograph::detail::canonical_json_bytes(*item.value);
        std::string written;
        const Work  work = measure([&] {
            written = neograph::detail::canonical_json_bytes(*item.value);
            return 0;
        });
        std::cout << "[work] " << item.name << ": " << written.size() << " bytes in " << written.capacity()
                  << ", allocations " << work.allocations << std::endl;
        EXPECT_LE(written.capacity(), 2 * written.size());
#if defined(__GLIBCXX__)
        if (item.exact) {
            EXPECT_EQ(work.allocations, 1u);
            EXPECT_EQ(written.capacity(), written.size());
        } else if (item.value == &reals) {
            EXPECT_EQ(work.allocations, 1u);
        }
#endif
    }
}

// Outside a scope nothing is counted.
TEST(CanonicalJsonWork, NothingIsCountedOutsideAScope) {
    neograph::detail::reset_canonical_json_work_counts();
    for (const auto& shape : shapes()) {
        (void)neograph::detail::canonical_json_bytes(neograph::detail::parse_json_strict(shape.text));
    }
    const CanonicalJsonWorkCounts counts = neograph::detail::canonical_json_work_counts();
    EXPECT_EQ(counts.object_sorts, 0u);
    EXPECT_EQ(counts.member_name_sets, 0u);
    EXPECT_EQ(counts.string_byte_passes, 0u);
    EXPECT_EQ(counts.text_byte_passes, 0u);
}

#include "fixtures/record_v3_cases.h"
#include "memory_v3_layout.h"
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_peers.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_stream.h"
#include "record_v3_tuple.h"

#include "../src/core/canonical_json.h"
#include "../src/core/sha256.h"

#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
#define ZDICT_STATIC_LINKING_ONLY
#include "record_v3_codec.h"
#include "record_v3_dictionary.h"

#include <zdict.h>
#include <zstd.h>
#endif

#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_MSC_VER)
#include <malloc.h>
#endif

// ---------------------------------------------------------------------------------------------------------------------
// An allocation probe: every allocation of this executable is counted while a window is open, and the window may fail
// the n-th one. It shows that commit() allocates nothing and that a failed allocation at any point of a stage leaves the
// layout as it was.
// ---------------------------------------------------------------------------------------------------------------------

namespace alloc_probe {
enum class Mode { Off, Count, FailAt };
inline Mode        mode = Mode::Off;
// Count: every allocation of the executable while the window is open. FailAt: only the allocations made while a layout
// call is open (see InLayout), so the n-th of them is the one that fails and a test's own allocations never are.
inline std::size_t count = 0;
inline std::size_t fail_at = 0;
inline std::size_t in_layout = 0;  // the number of layout calls open

// One decision for every allocation form: counting, and failing the n-th allocation made inside a layout call.
inline bool count_or_fail() {
    if (mode == Mode::Count) {
        ++count;
    } else if (mode == Mode::FailAt && in_layout > 0) {
        if (++count == fail_at) {
            return true;
        }
    }
    return false;
}

// Every form allocates from the same allocator and every delete form releases to it, so memory from any new form is
// released by any delete form. Over-aligned requests take the aligned pair.
inline void* allocate_plain(std::size_t size) { return std::malloc(size == 0 ? 1 : size); }
inline void  release_plain(void* memory) noexcept { std::free(memory); }

inline void* allocate_aligned(std::size_t size, std::size_t alignment) {
    if (size == 0) {
        size = 1;
    }
#if defined(_MSC_VER)
    return _aligned_malloc(size, alignment);
#else
    // aligned_alloc wants a size that is a multiple of the alignment.
    return std::aligned_alloc(alignment, (size + alignment - 1) / alignment * alignment);
#endif
}
inline void release_aligned(void* memory) noexcept {
#if defined(_MSC_VER)
    _aligned_free(memory);
#else
    std::free(memory);
#endif
}

inline void* new_throwing(std::size_t size) {
    if (count_or_fail()) {
        throw std::bad_alloc();
    }
    if (void* memory = allocate_plain(size)) {
        return memory;
    }
    throw std::bad_alloc();
}
inline void* new_nothrow(std::size_t size) noexcept {
    if (count_or_fail()) {
        return nullptr;
    }
    return allocate_plain(size);
}
inline void* new_aligned_throwing(std::size_t size, std::align_val_t alignment) {
    if (count_or_fail()) {
        throw std::bad_alloc();
    }
    if (void* memory = allocate_aligned(size, static_cast<std::size_t>(alignment))) {
        return memory;
    }
    throw std::bad_alloc();
}
inline void* new_aligned_nothrow(std::size_t size, std::align_val_t alignment) noexcept {
    if (count_or_fail()) {
        return nullptr;
    }
    return allocate_aligned(size, static_cast<std::size_t>(alignment));
}
}  // namespace alloc_probe

// Plain, array, nothrow, aligned and aligned nothrow forms of new.
void* operator new(std::size_t size) { return alloc_probe::new_throwing(size); }
void* operator new[](std::size_t size) { return alloc_probe::new_throwing(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return alloc_probe::new_nothrow(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return alloc_probe::new_nothrow(size); }
void* operator new(std::size_t size, std::align_val_t alignment) { return alloc_probe::new_aligned_throwing(size, alignment); }
void* operator new[](std::size_t size, std::align_val_t alignment) { return alloc_probe::new_aligned_throwing(size, alignment); }
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return alloc_probe::new_aligned_nothrow(size, alignment);
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    return alloc_probe::new_aligned_nothrow(size, alignment);
}

// Plain, array, sized, nothrow, aligned, aligned sized and aligned nothrow forms of delete.
void operator delete(void* memory) noexcept { alloc_probe::release_plain(memory); }
void operator delete[](void* memory) noexcept { alloc_probe::release_plain(memory); }
void operator delete(void* memory, std::size_t) noexcept { alloc_probe::release_plain(memory); }
void operator delete[](void* memory, std::size_t) noexcept { alloc_probe::release_plain(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { alloc_probe::release_plain(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { alloc_probe::release_plain(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { alloc_probe::release_aligned(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { alloc_probe::release_aligned(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { alloc_probe::release_aligned(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { alloc_probe::release_aligned(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept { alloc_probe::release_aligned(memory); }
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept { alloc_probe::release_aligned(memory); }

namespace neograph::program::detail::memory_v3 {
namespace {

using namespace record_v3;
using neograph::json;

class AllocWindow {
public:
    AllocWindow(alloc_probe::Mode mode, std::size_t fail_at = 0) {
        alloc_probe::count = 0;
        alloc_probe::fail_at = fail_at;
        alloc_probe::mode = mode;
    }
    ~AllocWindow() { alloc_probe::mode = alloc_probe::Mode::Off; }
    AllocWindow(const AllocWindow&) = delete;
    AllocWindow& operator=(const AllocWindow&) = delete;
    [[nodiscard]] std::size_t used() const { return alloc_probe::count; }
};

// Marks a call of the layout (or of a stage) as open for as long as it lives: a FailAt window fails only allocations made
// while one is open. The arguments of a guarded call that are copied by value are copied inside the guard.
class InLayout {
public:
    InLayout() { ++alloc_probe::in_layout; }
    ~InLayout() { --alloc_probe::in_layout; }
    InLayout(const InLayout&) = delete;
    InLayout& operator=(const InLayout&) = delete;
};

// How the builders below issue a call of the layout or of a stage: Direct runs it once. Retrying runs it again, on the
// same stage, when it threw std::bad_alloc: the stage must then be as it was before the call. It allows one failure.
struct Direct {
    template <class F>
    decltype(auto) operator()(F&& f) {
        InLayout open;
        return std::forward<F>(f)();
    }
};
struct Retrying {
    std::size_t retried = 0;
    template <class F>
    decltype(auto) operator()(F&& f) {
        for (;;) {
            try {
                InLayout open;
                return f();
            } catch (const std::bad_alloc&) {
                if (++retried > 1) {
                    throw;
                }
            }
        }
    }
};

constexpr std::size_t kChunk = 3;  // the chunk size the layout tests use: small, so chains of a few segments span chunks

// ---------------------------------------------------------------------------------------------------------------------
// Builders for the layout tests. Segment bytes are arbitrary here: the layout stores and returns them.
// ---------------------------------------------------------------------------------------------------------------------

Segment fake_segment(std::string body, std::uint64_t index_in_frame = 0) {
    Segment segment;
    segment.header = encode_segment_header(SegmentHeader{0, index_in_frame, 1, body.size()});
    segment.body = std::move(body);
    return segment;
}

RefTuple tuple_of(const RunRef& ref) { return RefTuple{ref.sequence, ref.fence, ref.head_id}; }
RefTuple tuple_of(const RelationRef& ref) { return RefTuple{ref.sequence, std::nullopt, ref.head_id}; }
RefTuple tuple_of(const LineageRef& ref) { return RefTuple{ref.sequence, std::nullopt, ref.head_id}; }

RunRef make_run_ref(std::uint64_t sequence, std::uint64_t fence, std::string head) {
    RunRef ref;
    ref.sequence = sequence;
    ref.fence = fence;
    ref.head_id = std::move(head);
    return ref;
}

// One publication of a run: its ordinals, the run segment (peering the lineage segment when the run has a lineage), the
// lineage segment, the index rows and the ref moves. plan() fills what the stage is planned against from the layout;
// a test changes a field to plan something else.
struct Parts {
    std::string owner_scope = "owner";
    std::string run_id = "run-1";
    std::string lineage_id = "lineage-1";
    std::string head = "head";
    std::string lineage_head = "lineage-head";
    std::uint64_t fence = 1;
    bool          with_lineage = true;
    std::optional<std::uint64_t> generation;  // the lineage segment adds this generation
    std::vector<std::string>     effects;
    std::optional<std::string>   capsule;
    std::optional<std::string>   synthesis;
    std::optional<std::string>   lease;       // a lease id taken by this run segment

    std::optional<RefTuple> expected_run;
    std::optional<RefTuple> expected_lineage;
    std::uint64_t           run_sequence = 1;
    std::uint64_t           lineage_sequence = 1;

    // The ordinals the stage named.
    std::uint64_t owner = 0;
    std::uint64_t run = 0;
    std::uint64_t lineage = 0;
};

void plan(const MemoryV3Layout& layout, Parts& parts) {
    parts.expected_run = std::nullopt;
    parts.expected_lineage = std::nullopt;
    parts.run_sequence = 1;
    parts.lineage_sequence = 1;
    const auto owner = layout.find_owner(parts.owner_scope);
    if (!owner) {
        return;
    }
    if (const auto run = layout.find_run(*owner, parts.run_id)) {
        if (const auto ref = layout.run_ref(*run)) {
            parts.expected_run = tuple_of(*ref);
            parts.run_sequence = ref->sequence + 1;
        }
    }
    if (const auto lineage = layout.find_lineage(*owner, parts.lineage_id)) {
        if (const auto ref = layout.lineage_ref(*lineage)) {
            parts.expected_lineage = tuple_of(*ref);
            parts.lineage_sequence = ref->sequence + 1;
        }
    }
}

// Every call of the layout goes through `call`, with its arguments built before it, and is repeatable: nothing it is
// given is moved from.
template <class Call>
Stage stage_parts_with(MemoryV3Layout& layout, Parts& p, Call& call) {
    Stage stage = call([&] { return layout.begin_stage(); });
    p.owner = call([&] { return stage.owner_ordinal(p.owner_scope); });
    p.run = call([&] { return stage.run_ordinal(p.owner, p.run_id); });
    if (p.with_lineage) {
        p.lineage = call([&] { return stage.lineage_ordinal(p.owner, p.lineage_id); });
        call([&] { stage.set_run_lineage(p.run, p.lineage); });
    }
    SegmentColumns run_columns;
    if (p.with_lineage) {
        run_columns.peers = {TransactionPeer{StreamKind::Lineage, p.lineage, p.lineage_sequence}};
    }
    const Segment run_segment = fake_segment("run-" + std::to_string(p.run_sequence));
    call([&] { stage.append_segment(SegmentKey{StreamKind::Run, p.run, p.run_sequence}, run_segment, run_columns); });
    if (p.with_lineage) {
        SegmentColumns lineage_columns;
        lineage_columns.generation_ordinal = p.generation;
        const Segment lineage_segment = fake_segment("lineage-" + std::to_string(p.lineage_sequence));
        call([&] {
            stage.append_segment(SegmentKey{StreamKind::Lineage, p.lineage, p.lineage_sequence}, lineage_segment,
                                 lineage_columns);
        });
    }
    for (const std::string& effect : p.effects) {
        call([&] { stage.add_effect_id(p.owner, p.run, effect, p.run_sequence); });
    }
    if (p.capsule) {
        call([&] { stage.add_capsule(p.owner, p.run, *p.capsule, p.run_sequence); });
    }
    if (p.synthesis) {
        call([&] { stage.add_synthesis_head(p.owner, p.run, *p.synthesis, p.run_sequence); });
    }
    if (p.generation) {
        const GenerationLocator locator{p.lineage_sequence, p.run, p.run_sequence};
        call([&] { stage.add_generation(p.owner, p.lineage, *p.generation, locator); });
    }
    RunRef next = make_run_ref(p.run_sequence, p.fence, p.head);
    if (p.lease) {
        next.lease_id = *p.lease;
        next.lease_segment_sequence = p.run_sequence;
    }
    call([&] { stage.move_run_ref(p.run, p.expected_run, next); });
    if (p.with_lineage) {
        LineageRef lineage_next;
        lineage_next.sequence = p.lineage_sequence;
        lineage_next.head_id = p.lineage_head;
        call([&] { stage.move_lineage_ref(p.lineage, p.expected_lineage, lineage_next); });
    }
    return stage;
}

Stage stage_parts(MemoryV3Layout& layout, Parts& p) {
    Direct direct;
    return stage_parts_with(layout, p, direct);
}

// Plans and commits one publication, which must be accepted.
Parts commit_publication(MemoryV3Layout& layout, Parts parts) {
    plan(layout, parts);
    Stage         stage = stage_parts(layout, parts);
    StageVerdict  verdict = stage.check();
    EXPECT_TRUE(verdict.ok()) << verdict.detail;
    EXPECT_TRUE(stage.commit());
    return parts;
}

// A relation write of a parent: one relation segment holding a row of `child`, its child index row, and the ref move.
template <class Call>
void stage_relation_with(Stage& stage, const MemoryV3Layout& layout, std::uint64_t owner, RelationSubject parent,
                         std::uint64_t child, const std::string& head, Call& call) {
    const auto          current = layout.relation_ref(parent);
    const std::uint64_t sequence = current ? current->sequence + 1 : 1;
    SegmentColumns      columns;
    columns.child_run_ordinal = child;
    const Segment segment = fake_segment("relation-" + std::to_string(sequence));
    call([&] {
        stage.append_segment(SegmentKey{StreamKind::Relation, parent.ordinal, sequence}, segment, columns);
    });
    call([&] { stage.add_child(owner, parent, child, sequence); });
    RelationRef next;
    next.sequence = sequence;
    next.head_id = head;
    const std::optional<RefTuple> expected = current ? std::optional<RefTuple>(tuple_of(*current)) : std::nullopt;
    call([&] { stage.move_relation_ref(parent, expected, next); });
}

void stage_relation(Stage& stage, const MemoryV3Layout& layout, std::uint64_t owner, RelationSubject parent,
                    std::uint64_t child, const std::string& head) {
    Direct direct;
    stage_relation_with(stage, layout, owner, parent, child, head, direct);
}

// Checks that `stage` is refused with `kind`, that nothing is applied, and that the layout is as it was.
StageVerdict expect_refused(MemoryV3Layout& layout, Stage& stage, VerdictKind kind) {
    const std::string before = layout.describe();
    StageVerdict      verdict = stage.check();
    EXPECT_EQ(verdict.kind, kind) << verdict.detail;
    EXPECT_FALSE(stage.commit());
    EXPECT_EQ(layout.describe(), before);
    return verdict;
}

std::string body_of(const MemoryV3Layout& layout, StreamKind kind, std::uint64_t subject, std::uint64_t sequence) {
    const auto record = layout.stream(kind, subject).at(sequence);
    return record ? record->segment.body : std::string("<absent>");
}

// ---------------------------------------------------------------------------------------------------------------------
// Ordinal tables.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3Layout, OrdinalsContinueOneCounterPerTableAndAreStableOnceCommitted) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Owner), 1u);
    EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Run), 1u);
    EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Lineage), 1u);

    Stage stage = layout.begin_stage();
    const auto owner = stage.owner_ordinal("owner-a");
    const auto run_a = stage.run_ordinal(owner, "run-a");
    const auto run_b = stage.run_ordinal(owner, "run-b");
    const auto lineage = stage.lineage_ordinal(owner, "lineage-a");
    EXPECT_EQ(owner, 1u);
    EXPECT_EQ(run_a, 1u);
    EXPECT_EQ(run_b, 2u);
    EXPECT_EQ(lineage, 1u);
    // The same key named twice is one ordinal.
    EXPECT_EQ(stage.run_ordinal(owner, "run-a"), run_a);
    // Nothing is held before the commit.
    EXPECT_FALSE(layout.find_owner("owner-a"));
    EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Run), 1u);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());

    EXPECT_EQ(layout.find_owner("owner-a"), owner);
    EXPECT_EQ(layout.find_run(owner, "run-a"), run_a);
    EXPECT_EQ(layout.find_run(owner, "run-b"), run_b);
    EXPECT_EQ(layout.find_lineage(owner, "lineage-a"), lineage);
    EXPECT_EQ(layout.run_owner(run_a), owner);
    EXPECT_EQ(layout.lineage_owner(lineage), owner);
    EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Run), 3u);

    // A later stage names the committed ordinals again and continues the counters.
    Stage again = layout.begin_stage();
    EXPECT_EQ(again.owner_ordinal("owner-a"), owner);
    EXPECT_EQ(again.run_ordinal(owner, "run-b"), run_b);
    EXPECT_EQ(again.run_ordinal(owner, "run-c"), 3u);
    EXPECT_EQ(again.owner_ordinal("owner-b"), 2u);
}

TEST(MemoryV3Layout, ARunHasAnOrdinalBeforeItHasARunRef) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Stage          stage = layout.begin_stage();
    const auto     owner = stage.owner_ordinal("owner");
    const auto     run = stage.run_ordinal(owner, "run-1");
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
    EXPECT_EQ(layout.find_run(owner, "run-1"), run);
    // A run exists when its run ref exists, never because its run table row does.
    EXPECT_FALSE(layout.run_ref(run).has_value());
    EXPECT_FALSE(layout.head_sequence(StreamKind::Run, run).has_value());
}

TEST(MemoryV3Layout, KeysAreStructuredPairsSoAJoinedNameCannotCollide) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Stage          stage = layout.begin_stage();
    const auto     owner_a = stage.owner_ordinal(std::string("a\0b", 3));
    const auto     owner_b = stage.owner_ordinal("a");
    // The two pairs below join to the same bytes with a NUL between owner and id.
    const auto run_1 = stage.run_ordinal(owner_a, "c");
    const auto run_2 = stage.run_ordinal(owner_b, std::string("b\0c", 3));
    EXPECT_NE(owner_a, owner_b);
    EXPECT_NE(run_1, run_2);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
    EXPECT_EQ(layout.find_run(owner_a, "c"), run_1);
    EXPECT_EQ(layout.find_run(owner_b, std::string("b\0c", 3)), run_2);
    EXPECT_FALSE(layout.find_run(owner_a, std::string("b\0c", 3)));
}

TEST(MemoryV3Layout, ARunsLineageOrdinalIsSetOnce) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          first;
    first.run_id = "run-1";
    first = commit_publication(layout, first);
    ASSERT_EQ(layout.run_lineage(first.run), first.lineage);

    {  // The same ordinal again is no change.
        const std::string before = layout.describe();
        Stage             stage = layout.begin_stage();
        stage.set_run_lineage(first.run, first.lineage);
        EXPECT_TRUE(stage.check().ok());
        EXPECT_EQ(layout.describe(), before);  // the check changes nothing
        EXPECT_TRUE(stage.commit());
        EXPECT_EQ(layout.describe(), before);  // and neither does the commit
        EXPECT_EQ(layout.run_lineage(first.run), std::optional<std::uint64_t>(first.lineage));
    }
    {  // Another lineage ordinal is refused, and nothing changes.
        Stage      stage = layout.begin_stage();
        const auto other = stage.lineage_ordinal(first.owner, "lineage-2");
        stage.set_run_lineage(first.run, other);
        const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::RunLineageOrdinalSet);
        EXPECT_EQ(verdict.ordinal, first.run);
    }
    {  // A run the stage creates takes its lineage ordinal once, too.
        Stage      stage = layout.begin_stage();
        const auto run = stage.run_ordinal(first.owner, "run-2");
        const auto a = stage.lineage_ordinal(first.owner, "lineage-2");
        const auto b = stage.lineage_ordinal(first.owner, "lineage-3");
        stage.set_run_lineage(run, a);
        stage.set_run_lineage(run, a);
        EXPECT_THROW(stage.set_run_lineage(run, b), std::invalid_argument);
    }
}

TEST(MemoryV3Layout, ALineageOrdinalSetBeforeTheStageCreatesTheRunIsKeptForThatRun) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          first = commit_publication(layout, Parts{});
    {  // The call names the ordinal the stage then creates the run under: the lineage is the run's, once committed.
        const std::uint64_t coming = layout.next_ordinal(OrdinalSpace::Run);
        Stage               stage = layout.begin_stage();
        stage.set_run_lineage(coming, first.lineage);
        const auto run = stage.run_ordinal(first.owner, "run-2");
        ASSERT_EQ(run, coming);
        const StageVerdict verdict = stage.check();
        ASSERT_TRUE(verdict.ok()) << verdict.detail;
        ASSERT_TRUE(stage.commit());
        EXPECT_EQ(layout.run_lineage(run), std::optional<std::uint64_t>(first.lineage));
    }
    {  // The lineage ordinal of a run is set once whichever call came first.
        const std::uint64_t coming = layout.next_ordinal(OrdinalSpace::Run);
        Stage               stage = layout.begin_stage();
        const auto          other = stage.lineage_ordinal(first.owner, "lineage-2");
        stage.set_run_lineage(coming, first.lineage);
        const auto run = stage.run_ordinal(first.owner, "run-3");
        ASSERT_EQ(run, coming);
        EXPECT_THROW(stage.set_run_lineage(run, other), std::invalid_argument);
        EXPECT_THROW(stage.set_run_lineage(coming, other), std::invalid_argument);
        stage.set_run_lineage(run, first.lineage);  // the same ordinal again is no change
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
        EXPECT_EQ(layout.run_lineage(run), std::optional<std::uint64_t>(first.lineage));
    }
    {  // A pair for an ordinal that no table holds and the stage does not create stays refused by the check.
        const std::uint64_t never = layout.next_ordinal(OrdinalSpace::Run) + 5;
        Stage               stage = layout.begin_stage();
        (void)stage.run_ordinal(first.owner, "run-4");
        stage.set_run_lineage(never, first.lineage);
        const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::UnknownOrdinal);
        EXPECT_EQ(verdict.ordinal, never);
        EXPECT_EQ(verdict.ordinal_space, OrdinalSpace::Run);
    }
}

TEST(MemoryV3Layout, AStageThatNamesAnOrdinalNoTableHoldsIsRefused) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          first = commit_publication(layout, Parts{});
    Parts          next = first;
    plan(layout, next);
    Stage stage = stage_parts(layout, next);
    stage.add_effect_id(next.owner, 99, "effect", next.run_sequence);
    const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::UnknownOrdinal);
    EXPECT_EQ(verdict.ordinal, 99u);
    EXPECT_EQ(verdict.ordinal_space, OrdinalSpace::Run);

    Parts other = first;
    plan(layout, other);
    Stage unknown_subject = stage_parts(layout, other);
    unknown_subject.append_segment(SegmentKey{StreamKind::Lineage, 77, 1}, fake_segment("x"));
    LineageRef ref;
    ref.sequence = 1;
    ref.head_id = "x";
    unknown_subject.move_lineage_ref(77, std::nullopt, ref);
    expect_refused(layout, unknown_subject, VerdictKind::UnknownOrdinal);
}

TEST(MemoryV3Layout, AnIndexRowUnderAnotherOwnerThanTheRunsIsRefused) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          first = commit_publication(layout, Parts{});
    Parts          next = first;
    plan(layout, next);
    Stage stage = stage_parts(layout, next);
    const auto other_owner = stage.owner_ordinal("another-owner");
    stage.add_effect_id(other_owner, next.run, "effect", next.run_sequence);
    expect_refused(layout, stage, VerdictKind::OwnerMismatch);
}

TEST(MemoryV3Layout, AStageThatCreatedAnOrdinalKeyAnotherStageTookIsRefused) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Stage          a = layout.begin_stage();
    Stage          b = layout.begin_stage();
    const auto     owner_a = a.owner_ordinal("owner");
    const auto     owner_b = b.owner_ordinal("owner");
    EXPECT_EQ(owner_a, owner_b);
    ASSERT_TRUE(a.check().ok());
    ASSERT_TRUE(a.commit());
    const StageVerdict verdict = expect_refused(layout, b, VerdictKind::OrdinalKeyTaken);
    EXPECT_EQ(verdict.ordinal_space, OrdinalSpace::Owner);
}

TEST(MemoryV3Layout, AStageWhoseOrdinalCounterMovedSinceItWasPlannedIsRefused) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Stage          a = layout.begin_stage();
    Stage          b = layout.begin_stage();
    const auto     owner = a.owner_ordinal("owner");
    (void)b.owner_ordinal("other-owner");  // the same ordinal as `a` named, for a different key
    ASSERT_TRUE(a.check().ok());
    ASSERT_TRUE(a.commit());
    (void)owner;
    const StageVerdict verdict = expect_refused(layout, b, VerdictKind::OrdinalCounterMoved);
    EXPECT_EQ(verdict.ordinal_space, OrdinalSpace::Owner);
}

// ---------------------------------------------------------------------------------------------------------------------
// Refs moved by compare-and-swap.
// ---------------------------------------------------------------------------------------------------------------------

// A layout whose run has a ref at (sequence 1, fence 3, head "head-1").
struct Seeded {
    Seeded() : layout(LayoutOptions{kChunk}) {
        Parts parts;
        parts.fence = 3;
        parts.head = "head-1";
        parts = commit_publication(layout, parts);
        ids = parts;
    }
    MemoryV3Layout layout;
    Parts          ids;
    // The second publication of the run, planned against the current ref.
    Parts next() {
        Parts parts = ids;
        parts.head = "head-2";
        plan(layout, parts);
        return parts;
    }
};

TEST(MemoryV3Layout, ARefMoveWhoseExpectedSequenceIsWrongIsRefusedAndNothingChanges) {
    Seeded seeded;
    Parts  parts = seeded.next();
    parts.expected_run->sequence += 5;
    Stage              stage = stage_parts(seeded.layout, parts);
    const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 1u);
    const RefMismatch& ref = verdict.refs[0];
    EXPECT_TRUE(ref.sequence_differs);
    EXPECT_FALSE(ref.fence_differs);
    EXPECT_FALSE(ref.head_id_differs);
    EXPECT_FALSE(ref.presence_differs);
}

TEST(MemoryV3Layout, ARefMoveWhoseExpectedFenceIsWrongIsRefusedAndNothingChanges) {
    Seeded seeded;
    Parts  parts = seeded.next();
    parts.expected_run->fence = 2;
    Stage              stage = stage_parts(seeded.layout, parts);
    const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 1u);
    const RefMismatch& ref = verdict.refs[0];
    EXPECT_FALSE(ref.sequence_differs);
    EXPECT_TRUE(ref.fence_differs);
    EXPECT_FALSE(ref.head_id_differs);
    // The tuples are given whole, so the caller sees that the writer's fence is below the stored one.
    ASSERT_TRUE(ref.expected && ref.actual);
    EXPECT_EQ(ref.expected->fence, 2u);
    EXPECT_EQ(ref.actual->fence, 3u);
}

TEST(MemoryV3Layout, ARefMoveWhoseExpectedHeadIdIsWrongIsRefusedAndNothingChanges) {
    Seeded seeded;
    Parts  parts = seeded.next();
    parts.expected_run->head_id = "some-other-head";
    Stage              stage = stage_parts(seeded.layout, parts);
    const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 1u);
    const RefMismatch& ref = verdict.refs[0];
    EXPECT_FALSE(ref.sequence_differs);
    EXPECT_FALSE(ref.fence_differs);
    EXPECT_TRUE(ref.head_id_differs);
    EXPECT_EQ(ref.actual->head_id, "head-1");
}

TEST(MemoryV3Layout, AVerdictReportsEveryColumnThatDiffersNotTheFirst) {
    Seeded seeded;
    Parts  parts = seeded.next();
    // A takeover by another attempt moved the sequence and the fence together.
    parts.expected_run->sequence = 0;
    parts.expected_run->fence = 1;
    parts.expected_run->head_id = "old";
    Stage              stage = stage_parts(seeded.layout, parts);
    const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 1u);
    EXPECT_TRUE(verdict.refs[0].sequence_differs);
    EXPECT_TRUE(verdict.refs[0].fence_differs);
    EXPECT_TRUE(verdict.refs[0].head_id_differs);
}

TEST(MemoryV3Layout, ARefThatExistsWhereTheStageWasPlannedToCreateItAndTheReverseAreRefused) {
    Seeded seeded;
    {
        Parts parts = seeded.next();
        parts.expected_run = std::nullopt;
        Stage              stage = stage_parts(seeded.layout, parts);
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
        ASSERT_EQ(verdict.refs.size(), 1u);
        EXPECT_TRUE(verdict.refs[0].presence_differs);
        EXPECT_FALSE(verdict.refs[0].expected.has_value());
        EXPECT_TRUE(verdict.refs[0].actual.has_value());
    }
    {
        Parts parts;
        parts.run_id = "run-2";  // a run with no ref, planned as if it had one
        plan(seeded.layout, parts);
        parts.expected_run = RefTuple{4, 1, "x"};
        parts.run_sequence = 5;
        Stage              stage = stage_parts(seeded.layout, parts);
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
        ASSERT_GE(verdict.refs.size(), 1u);
        EXPECT_TRUE(verdict.refs[0].presence_differs);
        EXPECT_TRUE(verdict.refs[0].expected.has_value());
        EXPECT_FALSE(verdict.refs[0].actual.has_value());
    }
}

TEST(MemoryV3Layout, EveryMismatchingRefIsReportedAndNothingElseIsCheckedThen) {
    Seeded seeded;
    Parts  parts = seeded.next();
    parts.expected_run->fence = 2;
    parts.expected_lineage->head_id = "stale";
    // Also an index key that would be refused on its own.
    parts.effects = {"effect-a", "effect-a"};
    Stage              stage = stage_parts(seeded.layout, parts);
    const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
    ASSERT_EQ(verdict.refs.size(), 2u);
    std::set<StreamKind> kinds;
    for (const RefMismatch& ref : verdict.refs) {
        kinds.insert(ref.kind);
    }
    EXPECT_EQ(kinds, (std::set<StreamKind>{StreamKind::Run, StreamKind::Lineage}));
}

TEST(MemoryV3Layout, ARelationRefAndALineageRefAreComparedBySequenceAndHeadId) {
    Seeded seeded;
    const auto owner = seeded.ids.owner;
    const RelationSubject parent{seeded.ids.run};
    {  // The relation ref is created, then moved.
        Stage stage = seeded.layout.begin_stage();
        const auto child = stage.run_ordinal(owner, "child-1");
        stage_relation(stage, seeded.layout, owner, parent, child, "relation-head-1");
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    const auto child = seeded.layout.find_run(owner, "child-1");
    ASSERT_TRUE(child);
    const auto before = seeded.layout.relation_ref(parent);
    ASSERT_TRUE(before);
    EXPECT_EQ(before->sequence, 1u);

    for (int variant = 0; variant < 2; ++variant) {
        Stage bad = seeded.layout.begin_stage();
        SegmentColumns columns;
        columns.child_run_ordinal = *child;
        bad.append_segment(SegmentKey{StreamKind::Relation, parent.ordinal, 2}, fake_segment("relation-2"), columns);
        bad.add_child(owner, parent, *child, 2);
        RelationRef next;
        next.sequence = 2;
        next.head_id = "relation-head-2";
        RefTuple expected = tuple_of(*before);
        if (variant == 0) {
            expected.sequence = 9;
        } else {
            expected.head_id = "wrong";
        }
        bad.move_relation_ref(parent, expected, next);
        const StageVerdict verdict = expect_refused(seeded.layout, bad, VerdictKind::RefMismatch);
        ASSERT_EQ(verdict.refs.size(), 1u);
        EXPECT_EQ(verdict.refs[0].kind, StreamKind::Relation);
        EXPECT_EQ(verdict.refs[0].sequence_differs, variant == 0);
        EXPECT_EQ(verdict.refs[0].head_id_differs, variant == 1);
        EXPECT_FALSE(verdict.refs[0].fence_differs);
    }
    {  // A lineage ref.
        Parts parts = seeded.next();
        parts.expected_lineage->sequence = 7;
        Stage              stage = stage_parts(seeded.layout, parts);
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::RefMismatch);
        ASSERT_EQ(verdict.refs.size(), 1u);
        EXPECT_EQ(verdict.refs[0].kind, StreamKind::Lineage);
        EXPECT_TRUE(verdict.refs[0].sequence_differs);
    }
}

TEST(MemoryV3Layout, OfTwoStagesPlannedAgainstOneRefExactlyOneCommits) {
    Seeded seeded;
    Parts  a = seeded.next();
    Parts  b = seeded.next();
    a.head = "head-from-a";
    b.head = "head-from-b";
    Stage stage_a = stage_parts(seeded.layout, a);
    Stage stage_b = stage_parts(seeded.layout, b);
    ASSERT_TRUE(stage_a.check().ok());
    ASSERT_TRUE(stage_b.check().ok());  // each is fine against the layout as it is now

    ASSERT_TRUE(stage_a.commit());
    // b's check predates a's commit: it is not applied, and a check against the moved ref refuses it.
    EXPECT_FALSE(stage_b.commit());
    const StageVerdict verdict = expect_refused(seeded.layout, stage_b, VerdictKind::RefMismatch);
    EXPECT_TRUE(verdict.refs[0].sequence_differs);
    EXPECT_TRUE(verdict.refs[0].head_id_differs);

    const auto ref = seeded.layout.run_ref(seeded.ids.run);
    ASSERT_TRUE(ref);
    EXPECT_EQ(ref->sequence, 2u);
    EXPECT_EQ(ref->head_id, "head-from-a");
    EXPECT_EQ(seeded.layout.stream(StreamKind::Run, seeded.ids.run).length(), 2u);
}

TEST(MemoryV3Layout, OfTwoStagesThatCreateOneRefExactlyOneCommits) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          a;
    Parts          b;
    a.head = "head-a";
    b.head = "head-b";
    Stage stage_a = stage_parts(layout, a);
    Stage stage_b = stage_parts(layout, b);
    ASSERT_TRUE(stage_a.check().ok());
    ASSERT_TRUE(stage_a.commit());
    const StageVerdict verdict = expect_refused(layout, stage_b, VerdictKind::RefMismatch);
    ASSERT_FALSE(verdict.refs.empty());
    EXPECT_TRUE(verdict.refs[0].presence_differs);
    EXPECT_EQ(layout.run_ref(a.run)->head_id, "head-a");
}

// A stage that creates a run and its lineage and moves no ref: its ordinals are all it takes from the layout.
Stage stage_new_run(MemoryV3Layout& layout, std::uint64_t& run, std::uint64_t& lineage, const std::string& run_id,
                    const std::string& lineage_id) {
    Stage       stage = layout.begin_stage();
    const auto  owner = stage.owner_ordinal("owner");
    run = stage.run_ordinal(owner, run_id);
    lineage = stage.lineage_ordinal(owner, lineage_id);
    stage.set_run_lineage(run, lineage);
    return stage;
}

TEST(MemoryV3Layout, OfTwoStagesThatEachCreateARunExactlyOneCommits) {
    {  // Different runs: both stages draw the same provisional ordinals from one counter.
        Seeded        seeded;
        std::uint64_t run_a = 0, lineage_a = 0, run_b = 0, lineage_b = 0;
        Stage stage_a = stage_new_run(seeded.layout, run_a, lineage_a, "run-a", "lineage-a");
        Stage stage_b = stage_new_run(seeded.layout, run_b, lineage_b, "run-b", "lineage-b");
        ASSERT_EQ(run_a, run_b);
        ASSERT_EQ(lineage_a, lineage_b);
        ASSERT_TRUE(stage_a.check().ok());
        ASSERT_TRUE(stage_b.check().ok());  // each is fine against the layout as it is now
        ASSERT_TRUE(stage_a.commit());
        const std::string after_a = seeded.layout.describe();
        EXPECT_FALSE(stage_b.commit());  // b's check predates a's commit
        EXPECT_EQ(seeded.layout.describe(), after_a);
        const StageVerdict verdict = expect_refused(seeded.layout, stage_b, VerdictKind::OrdinalCounterMoved);
        EXPECT_TRUE(verdict.ordinal_space == OrdinalSpace::Run || verdict.ordinal_space == OrdinalSpace::Lineage);
        EXPECT_EQ(seeded.layout.find_run(seeded.ids.owner, "run-a"), std::optional<std::uint64_t>(run_a));
        EXPECT_FALSE(seeded.layout.find_run(seeded.ids.owner, "run-b").has_value());
        EXPECT_EQ(seeded.layout.run_lineage(run_a), std::optional<std::uint64_t>(lineage_a));
    }
    {  // The same run: the key is taken.
        Seeded        seeded;
        std::uint64_t run_a = 0, lineage_a = 0, run_b = 0, lineage_b = 0;
        Stage stage_a = stage_new_run(seeded.layout, run_a, lineage_a, "run-same", "lineage-a");
        Stage stage_b = stage_new_run(seeded.layout, run_b, lineage_b, "run-same", "lineage-b");
        ASSERT_TRUE(stage_a.check().ok());
        ASSERT_TRUE(stage_b.check().ok());
        ASSERT_TRUE(stage_a.commit());
        const std::string after_a = seeded.layout.describe();
        EXPECT_FALSE(stage_b.commit());
        EXPECT_EQ(seeded.layout.describe(), after_a);
        const StageVerdict verdict = expect_refused(seeded.layout, stage_b, VerdictKind::OrdinalKeyTaken);
        EXPECT_EQ(verdict.ordinal_space, OrdinalSpace::Run);
    }
    {  // Two stages that also move the refs of the runs they create: the ref compare-and-swap refuses the second first.
        Seeded seeded;
        Parts  a;
        Parts  b;
        a.run_id = "run-a";
        a.lineage_id = "lineage-a";
        a.head = "head-a";
        b.run_id = "run-b";
        b.lineage_id = "lineage-b";
        b.head = "head-b";
        plan(seeded.layout, a);
        plan(seeded.layout, b);
        Stage stage_a = stage_parts(seeded.layout, a);
        Stage stage_b = stage_parts(seeded.layout, b);
        ASSERT_EQ(a.run, b.run);
        ASSERT_TRUE(stage_a.check().ok());
        ASSERT_TRUE(stage_b.check().ok());
        ASSERT_TRUE(stage_a.commit());
        EXPECT_FALSE(stage_b.commit());
        const StageVerdict verdict = expect_refused(seeded.layout, stage_b, VerdictKind::RefMismatch);
        ASSERT_FALSE(verdict.refs.empty());
        EXPECT_TRUE(verdict.refs[0].presence_differs);
        EXPECT_EQ(seeded.layout.run_ref(a.run)->head_id, "head-a");
    }
}

TEST(MemoryV3Layout, ACommittedStageIsClosedAndNeverReportsOkAgain) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Stage          stage = layout.begin_stage();
    const auto     owner = stage.owner_ordinal("owner");
    const auto     run = stage.run_ordinal(owner, "run-1");
    ASSERT_TRUE(stage.check().ok());  // a stage with no ref move
    ASSERT_TRUE(stage.commit());
    const std::string after = layout.describe();

    EXPECT_FALSE(stage.commit());
    EXPECT_THROW((void)stage.check(), std::invalid_argument);
    EXPECT_THROW((void)stage.owner_ordinal("owner-2"), std::invalid_argument);
    EXPECT_THROW((void)stage.run_ordinal(owner, "run-2"), std::invalid_argument);
    EXPECT_THROW((void)stage.lineage_ordinal(owner, "lineage-1"), std::invalid_argument);
    EXPECT_THROW((void)stage.relation_subject(owner, "run-1", std::nullopt), std::invalid_argument);
    EXPECT_THROW(stage.set_run_lineage(run, 1), std::invalid_argument);
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::Run, run, 1}, fake_segment("x")), std::invalid_argument);
    EXPECT_THROW(stage.add_effect_id(owner, run, "effect", 1), std::invalid_argument);
    EXPECT_THROW(stage.add_capsule(owner, run, "capsule", 1), std::invalid_argument);
    EXPECT_THROW(stage.add_synthesis_head(owner, run, "synthesis", 1), std::invalid_argument);
    EXPECT_THROW(stage.add_generation(owner, 1, 1, GenerationLocator{1, run, 1}), std::invalid_argument);
    EXPECT_THROW(stage.add_child(owner, RelationSubject{run}, run, 1), std::invalid_argument);
    EXPECT_THROW(stage.move_run_ref(run, std::nullopt, make_run_ref(1, 1, "h")), std::invalid_argument);
    EXPECT_THROW(stage.move_relation_ref(RelationSubject{run}, std::nullopt, RelationRef{}), std::invalid_argument);
    EXPECT_THROW(stage.move_lineage_ref(1, std::nullopt, LineageRef{}), std::invalid_argument);
    EXPECT_FALSE(stage.commit());
    EXPECT_EQ(layout.describe(), after);
}

TEST(MemoryV3Layout, AStageCheckedBeforeAnotherCommitIsNotAppliedUntilCheckedAgain) {
    Seeded seeded;
    Parts  a = seeded.next();
    Parts  b;
    b.run_id = "run-2";
    b.lineage_id = "lineage-2";
    plan(seeded.layout, b);
    Stage stage_a = stage_parts(seeded.layout, a);
    Stage stage_b = stage_parts(seeded.layout, b);
    ASSERT_TRUE(stage_a.check().ok());
    ASSERT_TRUE(stage_b.check().ok());
    ASSERT_TRUE(stage_a.commit());
    EXPECT_FALSE(stage_b.commit());  // the layout changed since b's check; its new ordinals were planned before
    EXPECT_FALSE(seeded.layout.find_run(b.owner, "run-2").has_value());
    // b names ordinals that a's commit did not take, but its counters moved only if a took one: it did not.
    ASSERT_TRUE(stage_b.check().ok());
    EXPECT_TRUE(stage_b.commit());
    EXPECT_FALSE(stage_b.commit());  // a stage commits once
    EXPECT_TRUE(seeded.layout.find_run(b.owner, "run-2").has_value());
}

TEST(MemoryV3Layout, CommitBeforeAnyCheckAppliesNothing) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          parts;
    Stage          stage = stage_parts(layout, parts);
    const std::string before = layout.describe();
    EXPECT_FALSE(stage.commit());
    EXPECT_EQ(layout.describe(), before);
    ASSERT_TRUE(stage.check().ok());
    // A staging call after the check invalidates it.
    stage.add_effect_id(parts.owner, parts.run, "late", parts.run_sequence);
    EXPECT_FALSE(stage.commit());
    ASSERT_TRUE(stage.check().ok());
    EXPECT_TRUE(stage.commit());
    EXPECT_EQ(layout.effect_id_segment(parts.owner, parts.run, "late"), parts.run_sequence);
}

static_assert(noexcept(std::declval<Stage&>().commit()), "commit() is noexcept");

TEST(MemoryV3Layout, TheRefColumnsAreStoredAsPlanned) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          parts;
    parts.lease = "lease-1";
    parts = commit_publication(layout, parts);
    const auto ref = layout.run_ref(parts.run);
    ASSERT_TRUE(ref);
    EXPECT_EQ(ref->sequence, 1u);
    EXPECT_EQ(ref->fence, 1u);
    EXPECT_EQ(ref->head_id, "head");
    EXPECT_EQ(ref->lease_id, std::optional<std::string>("lease-1"));
    EXPECT_EQ(ref->lease_segment_sequence, std::optional<std::uint64_t>(1));
    EXPECT_FALSE(ref->latest_command_sequence.has_value());
    EXPECT_FALSE(ref->from_v2);
    EXPECT_EQ(layout.head_sequence(StreamKind::Run, parts.run), std::optional<std::uint64_t>(1));
    EXPECT_EQ(layout.head_sequence(StreamKind::Lineage, parts.lineage), std::optional<std::uint64_t>(1));
    EXPECT_EQ(layout.lineage_ref(parts.lineage)->head_id, "lineage-head");
}

TEST(MemoryV3Layout, ARefWhoseColumnsAreInconsistentIsRefused) {
    Seeded seeded;
    {  // A lease id without its segment sequence.
        Parts parts = seeded.next();
        RunRef bad = make_run_ref(parts.run_sequence, parts.fence, "head-2");
        bad.lease_id = "lease";
        Stage fresh = seeded.layout.begin_stage();
        const Parts ids = seeded.ids;
        fresh.append_segment(SegmentKey{StreamKind::Run, ids.run, parts.run_sequence}, fake_segment("x"));
        fresh.move_run_ref(ids.run, parts.expected_run, bad);
        expect_refused(seeded.layout, fresh, VerdictKind::BadRefColumns);
    }
    {  // A column beyond the ref's own sequence.
        Parts parts = seeded.next();
        Stage fresh = seeded.layout.begin_stage();
        RunRef bad = make_run_ref(parts.run_sequence, parts.fence, "head-2");
        bad.latest_command_sequence = parts.run_sequence + 1;
        fresh.append_segment(SegmentKey{StreamKind::Run, seeded.ids.run, parts.run_sequence}, fake_segment("x"));
        fresh.move_run_ref(seeded.ids.run, parts.expected_run, bad);
        expect_refused(seeded.layout, fresh, VerdictKind::BadRefColumns);
    }
}

TEST(MemoryV3Layout, StagingCallsRefuseWhatNoLayoutCouldTake) {
    Seeded seeded;
    Stage  stage = seeded.layout.begin_stage();
    const auto run = seeded.ids.run;
    stage.append_segment(SegmentKey{StreamKind::Run, run, 2}, fake_segment("x"));
    // One append per stream per stage.
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::Run, run, 3}, fake_segment("y")), std::invalid_argument);
    // Sequence 0 does not exist; the Core thread streams are not held here.
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::Lineage, seeded.ids.lineage, 0}, fake_segment("y")),
                 std::invalid_argument);
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::CoreThread, 1, 1}, fake_segment("y")),
                 std::invalid_argument);
    // A column belongs to its kind of segment.
    SegmentColumns child;
    child.child_run_ordinal = 1;
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::Lineage, seeded.ids.lineage, 2}, fake_segment("y"), child),
                 std::invalid_argument);
    SegmentColumns generation;
    generation.generation_ordinal = 1;
    EXPECT_THROW(stage.append_segment(SegmentKey{StreamKind::Relation, run, 1}, fake_segment("y"), generation),
                 std::invalid_argument);
    // A peers column that the product's own encoder refuses.
    SegmentColumns repeated;
    repeated.peers = {TransactionPeer{StreamKind::Lineage, 1, 1}, TransactionPeer{StreamKind::Lineage, 1, 1}};
    try {
        stage.append_segment(SegmentKey{StreamKind::Lineage, seeded.ids.lineage, 2}, fake_segment("y"), repeated);
        ADD_FAILURE() << "expected a RecordV3Error";
    } catch (const RecordV3Error& error) {
        EXPECT_EQ(error.code(), RecordV3ErrorCode::BadPeers);
    }
    // A ref takes one move per stage, and a fence belongs to a run ref only.
    stage.move_run_ref(run, tuple_of(*seeded.layout.run_ref(run)), make_run_ref(2, 3, "h"));
    EXPECT_THROW(stage.move_run_ref(run, std::nullopt, make_run_ref(2, 3, "h")), std::invalid_argument);
    RunRef no_fence_expected = make_run_ref(2, 3, "h");
    EXPECT_THROW(stage.move_run_ref(seeded.ids.run + 100, RefTuple{1, std::nullopt, "h"}, no_fence_expected),
                 std::invalid_argument);
    LineageRef lineage;
    EXPECT_THROW(stage.move_lineage_ref(seeded.ids.lineage, RefTuple{1, 5, "h"}, lineage), std::invalid_argument);
    EXPECT_THROW((void)MemoryV3Layout(LayoutOptions{0}), std::invalid_argument);
}

// ---------------------------------------------------------------------------------------------------------------------
// What a throw leaves.
// ---------------------------------------------------------------------------------------------------------------------

// A transaction that touches every kind of step: new ordinals (owner, run, lineage, a child), a set-once lineage ordinal,
// three segments, every index row, and three ref moves.
struct Scenario {
    Parts parts;
    Scenario() {
        parts.owner_scope = "owner-2";
        parts.run_id = "run-2";
        parts.lineage_id = "lineage-2";
        parts.generation = 5;
        parts.effects = {"effect-a", "effect-b"};
        parts.capsule = "capsule-a";
        parts.synthesis = "synthesis-a";
        parts.lease = "lease-a";
    }

    // Plans, stages and checks the transaction; commits it when the check is Ok. Throws what the hook or the allocator
    // throws. Returns the verdict. Every call of the layout goes through `call`.
    template <class Call>
    StageVerdict run_with(MemoryV3Layout& layout, bool commit, Call& call) {
        Parts p = parts;
        plan(layout, p);
        Stage stage = stage_parts_with(layout, p, call);
        const auto child = call([&] { return stage.run_ordinal(p.owner, "child-1"); });
        const auto subject = call([&] { return stage.relation_subject(p.owner, p.run_id, std::nullopt); });
        stage_relation_with(stage, layout, p.owner, subject, child, "relation-head", call);
        StageVerdict verdict = call([&] { return stage.check(); });
        if (commit && verdict.ok() && !call([&] { return stage.commit(); })) {
            throw std::logic_error("commit refused");
        }
        return verdict;
    }
    StageVerdict run(MemoryV3Layout& layout, bool commit) {
        Direct direct;
        return run_with(layout, commit, direct);
    }
};

MemoryV3Layout& seed_for_scenarios(MemoryV3Layout& layout) {
    Parts seed;
    seed.run_id = "run-0";
    seed.lineage_id = "lineage-0";
    (void)commit_publication(layout, seed);
    return layout;
}

TEST(MemoryV3Layout, AFailureAtAnyStagingStepLeavesTheLayoutAsItWasAndNoOrdinalBehind) {
    // The control: the same transaction on a layout nothing failed on, and how many steps the hook sees.
    MemoryV3Layout control(LayoutOptions{kChunk});
    seed_for_scenarios(control);
    std::size_t steps = 0;
    control.set_fault_hook([&](FaultStep) { ++steps; });
    const StageVerdict controlled = Scenario().run(control, true);
    ASSERT_TRUE(controlled.ok()) << controlled.detail;
    control.set_fault_hook(nullptr);
    ASSERT_GT(steps, 15u);  // new ordinals, segments, rows, ref moves and the prepare phases of check()
    const std::string expected_after = control.describe();

    for (std::size_t fail_at = 1; fail_at <= steps; ++fail_at) {
        MemoryV3Layout layout(LayoutOptions{kChunk});
        seed_for_scenarios(layout);
        const std::string before = layout.describe();
        std::size_t       seen = 0;
        layout.set_fault_hook([&](FaultStep) {
            if (++seen == fail_at) {
                throw std::bad_alloc();
            }
        });
        EXPECT_THROW((void)Scenario().run(layout, true), std::bad_alloc) << "step " << fail_at;
        EXPECT_EQ(layout.describe(), before) << "step " << fail_at;
        EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Owner), 2u) << "step " << fail_at;
        EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Run), 2u) << "step " << fail_at;
        EXPECT_EQ(layout.next_ordinal(OrdinalSpace::Lineage), 2u) << "step " << fail_at;

        // The same transaction, run again, ends exactly where the control did: no ordinal was used up by the failure.
        layout.set_fault_hook(nullptr);
        const StageVerdict again = Scenario().run(layout, true);
        EXPECT_TRUE(again.ok()) << "step " << fail_at << ": " << again.detail;
        EXPECT_EQ(layout.describe(), expected_after) << "step " << fail_at;
    }
}

TEST(MemoryV3Layout, AFailedAllocationAnywhereInAStageAndItsCheckLeavesTheLayoutAsItWas) {
    // The probe sees the library's allocations: a guarded call whose arguments copy nothing allocates in the library only.
    {
        MemoryV3Layout layout(LayoutOptions{kChunk});
        Stage          stage = layout.begin_stage();
        AllocWindow    window(alloc_probe::Mode::Count);
        (void)stage.owner_ordinal("an-owner-scope-longer-than-any-small-string-buffer");
        EXPECT_GT(window.used(), 0u);
    }

    MemoryV3Layout control(LayoutOptions{kChunk});
    seed_for_scenarios(control);
    ASSERT_TRUE(Scenario().run(control, true).ok());
    const std::string expected_after = control.describe();

    // A FailAt window counts only the allocations made while a layout call is open, so every failure below was injected
    // into a call of the layout and none into the test's own builders.
    std::size_t failures = 0;
    for (std::size_t fail_at = 1; fail_at < 4000; ++fail_at) {
        MemoryV3Layout layout(LayoutOptions{kChunk});
        seed_for_scenarios(layout);
        const std::string before = layout.describe();
        bool              failed = false;
        {
            AllocWindow window(alloc_probe::Mode::FailAt, fail_at);
            try {
                (void)Scenario().run(layout, false);
            } catch (const std::bad_alloc&) {
                failed = true;
            }
        }
        EXPECT_EQ(layout.describe(), before) << "allocation " << fail_at;
        if (!failed) {
            // The transaction fits in fewer allocations than fail_at: every earlier allocation was failed in turn.
            break;
        }
        ++failures;
        const StageVerdict again = Scenario().run(layout, true);
        EXPECT_TRUE(again.ok()) << "allocation " << fail_at;
        EXPECT_EQ(layout.describe(), expected_after) << "allocation " << fail_at;
    }
    EXPECT_GT(failures, 30u);
    EXPECT_LT(failures, 3999u);
}

TEST(MemoryV3Layout, AStageGoesOnAfterAFailedAllocationInAStagingCallAndEndsWhereAnUninterruptedOneDoes) {
    MemoryV3Layout control(LayoutOptions{kChunk});
    seed_for_scenarios(control);
    ASSERT_TRUE(Scenario().run(control, true).ok());
    const std::string expected_after = control.describe();

    std::size_t failures = 0;
    for (std::size_t fail_at = 1; fail_at < 4000; ++fail_at) {
        MemoryV3Layout layout(LayoutOptions{kChunk});
        seed_for_scenarios(layout);
        Retrying     retrying;  // repeats the call that failed, on the same stage
        StageVerdict verdict;
        {
            AllocWindow window(alloc_probe::Mode::FailAt, fail_at);
            try {
                verdict = Scenario().run_with(layout, true, retrying);
            } catch (const std::bad_alloc&) {
                ADD_FAILURE() << "allocation " << fail_at << ": a second failure";
                break;
            }
        }
        if (retrying.retried == 0) {
            break;  // the transaction fits in fewer allocations than fail_at
        }
        ++failures;
        EXPECT_TRUE(verdict.ok()) << "allocation " << fail_at << ": " << verdict.detail;
        EXPECT_EQ(layout.describe(), expected_after) << "allocation " << fail_at;
    }
    EXPECT_GT(failures, 30u);
    EXPECT_LT(failures, 3999u);
}

TEST(MemoryV3Layout, AStageGoesOnAfterAStepFailedAtTheFaultHook) {
    MemoryV3Layout control(LayoutOptions{kChunk});
    seed_for_scenarios(control);
    std::size_t steps = 0;
    control.set_fault_hook([&](FaultStep) { ++steps; });
    ASSERT_TRUE(Scenario().run(control, true).ok());
    control.set_fault_hook(nullptr);
    ASSERT_GT(steps, 15u);
    const std::string expected_after = control.describe();

    for (std::size_t fail_at = 1; fail_at <= steps; ++fail_at) {
        MemoryV3Layout layout(LayoutOptions{kChunk});
        seed_for_scenarios(layout);
        std::size_t seen = 0;
        layout.set_fault_hook([&](FaultStep) {
            if (++seen == fail_at) {
                throw std::bad_alloc();
            }
        });
        Retrying retrying;
        const StageVerdict verdict = Scenario().run_with(layout, true, retrying);
        EXPECT_EQ(retrying.retried, 1u) << "step " << fail_at;
        EXPECT_TRUE(verdict.ok()) << "step " << fail_at << ": " << verdict.detail;
        EXPECT_EQ(layout.describe(), expected_after) << "step " << fail_at;
    }
}

TEST(MemoryV3Layout, CommitAllocatesNothing) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    seed_for_scenarios(layout);
    Scenario scenario;
    Parts    p = scenario.parts;
    plan(layout, p);
    Stage stage = stage_parts(layout, p);
    const auto child = stage.run_ordinal(p.owner, "child-1");
    stage_relation(stage, layout, p.owner, stage.relation_subject(p.owner, p.run_id, std::nullopt), child, "relation-head");
    ASSERT_TRUE(stage.check().ok());
    bool committed = false;
    std::size_t allocations = 0;
    {
        AllocWindow window(alloc_probe::Mode::Count);
        committed = stage.commit();
        allocations = window.used();
    }
    EXPECT_TRUE(committed);
    EXPECT_EQ(allocations, 0u);

    // The same for a transaction that only moves existing refs and appends to existing streams.
    Parts next = p;
    plan(layout, next);
    next.generation.reset();
    next.effects = {"effect-c"};
    next.capsule.reset();
    next.synthesis.reset();
    next.lease.reset();
    Stage second = stage_parts(layout, next);
    ASSERT_TRUE(second.check().ok());
    {
        AllocWindow window(alloc_probe::Mode::Count);
        committed = second.commit();
        allocations = window.used();
    }
    EXPECT_TRUE(committed);
    EXPECT_EQ(allocations, 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// Unique keys.
// ---------------------------------------------------------------------------------------------------------------------

struct UniqueCase {
    const char* name;
    IndexKind   index;
    std::function<void(Parts&)> first;   // the rows the first publication writes
    std::function<void(Parts&)> second;  // the same key again, in the second publication
};

std::vector<UniqueCase> unique_cases() {
    return {
        {"effect_id", IndexKind::EffectId, [](Parts& p) { p.effects = {"effect-1"}; },
         [](Parts& p) { p.effects = {"effect-2", "effect-1"}; }},
        {"capsule", IndexKind::Capsule, [](Parts& p) { p.capsule = "capsule-1"; },
         [](Parts& p) { p.capsule = "capsule-1"; }},
        {"synthesis_head", IndexKind::SynthesisHead, [](Parts& p) { p.synthesis = "synthesis-1"; },
         [](Parts& p) { p.synthesis = "synthesis-1"; }},
        {"generation", IndexKind::Generation, [](Parts& p) { p.generation = 4; }, [](Parts& p) { p.generation = 4; }},
    };
}

class MemoryV3LayoutUnique : public ::testing::TestWithParam<UniqueCase> {};
INSTANTIATE_TEST_SUITE_P(Indexes, MemoryV3LayoutUnique, ::testing::ValuesIn(unique_cases()),
                         [](const ::testing::TestParamInfo<UniqueCase>& info) { return std::string(info.param.name); });

TEST_P(MemoryV3LayoutUnique, ARepeatedKeyRefusesTheWholeStage) {
    const UniqueCase& c = GetParam();
    MemoryV3Layout    layout(LayoutOptions{kChunk});
    Parts             first;
    c.first(first);
    first = commit_publication(layout, first);

    Parts second = first;
    second.generation.reset();
    second.effects.clear();
    second.capsule.reset();
    second.synthesis.reset();
    second.head = "head-2";
    c.second(second);
    plan(layout, second);
    Stage              stage = stage_parts(layout, second);
    const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::UniqueKeyTaken);
    EXPECT_EQ(verdict.index, c.index);
    // Nothing of the stage was applied: not its other rows, not its segments, not its ref moves.
    EXPECT_EQ(layout.run_ref(first.run)->sequence, 1u);
    EXPECT_EQ(layout.stream(StreamKind::Run, first.run).length(), 1u);
}

TEST_P(MemoryV3LayoutUnique, ARepeatedKeyWithinOneStageIsRefused) {
    const UniqueCase& c = GetParam();
    MemoryV3Layout    layout(LayoutOptions{kChunk});
    Parts             parts;
    c.first(parts);
    c.second(parts);  // for the lists the second case names the key twice; for the others it sets the same value
    plan(layout, parts);
    Stage stage = stage_parts(layout, parts);
    // Name the first key a second time.
    switch (c.index) {
        case IndexKind::EffectId:
            stage.add_effect_id(parts.owner, parts.run, "effect-1", parts.run_sequence);
            break;
        case IndexKind::Capsule:
            stage.add_capsule(parts.owner, parts.run, "capsule-1", parts.run_sequence);
            break;
        case IndexKind::SynthesisHead:
            stage.add_synthesis_head(parts.owner, parts.run, "synthesis-1", parts.run_sequence);
            break;
        case IndexKind::Generation:
            stage.add_generation(parts.owner, parts.lineage, 4, GenerationLocator{1, parts.run, 1});
            break;
        case IndexKind::Child:
            break;
    }
    const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::UniqueKeyTaken);
    EXPECT_EQ(verdict.index, c.index);
}

TEST(MemoryV3Layout, AnIndexKeyIsUniquePerOwnerAndRunNotAcrossThem) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          a;
    a.effects = {"effect"};
    a.capsule = "capsule";
    a.synthesis = "synthesis";
    a = commit_publication(layout, a);
    Parts b = a;
    b.run_id = "run-2";
    b.lineage_id = "lineage-2";
    b = commit_publication(layout, b);  // the same digests under another run
    Parts c = a;
    c.owner_scope = "owner-2";
    c = commit_publication(layout, c);  // and under another owner
    EXPECT_TRUE(layout.effect_id_segment(a.owner, a.run, "effect"));
    EXPECT_TRUE(layout.effect_id_segment(b.owner, b.run, "effect"));
    EXPECT_TRUE(layout.effect_id_segment(c.owner, c.run, "effect"));
    EXPECT_NE(a.run, b.run);
    EXPECT_NE(a.owner, c.owner);
}

TEST(MemoryV3Layout, TheGenerationIndexKeyIsLineageAndGenerationAndItsValueRoundTrips) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          first;
    first.generation = 7;
    first = commit_publication(layout, first);
    const auto locator = layout.generation(first.owner, first.lineage, 7);
    ASSERT_TRUE(locator);
    EXPECT_EQ(locator->lineage_segment_sequence, 1u);
    EXPECT_EQ(locator->run_ordinal, first.run);
    EXPECT_EQ(locator->run_segment_sequence, 1u);
    // The locator names the segments that hold the generation: the lineage segment (carrying the generation column)
    // and the run segment of the publication.
    const auto lineage_record = layout.stream(StreamKind::Lineage, first.lineage).at(locator->lineage_segment_sequence);
    ASSERT_TRUE(lineage_record);
    EXPECT_EQ(lineage_record->generation_ordinal, std::optional<std::uint64_t>(7));
    EXPECT_TRUE(layout.stream(StreamKind::Run, locator->run_ordinal).at(locator->run_segment_sequence));

    // Other generations of the lineage, and the same generation of another lineage, are other keys.
    EXPECT_FALSE(layout.generation(first.owner, first.lineage, 8));
    EXPECT_FALSE(layout.generation(first.owner, first.lineage + 1, 7));
    Parts successor = first;
    successor.generation = 8;
    successor.head = "head-2";
    successor.lineage_head = "lineage-head-2";
    successor = commit_publication(layout, successor);
    const auto second = layout.generation(first.owner, first.lineage, 8);
    ASSERT_TRUE(second);
    EXPECT_EQ(second->lineage_segment_sequence, 2u);
    EXPECT_EQ(second->run_segment_sequence, 2u);
    EXPECT_EQ(layout.generation(first.owner, first.lineage, 7), locator);

    Parts other_lineage = first;
    other_lineage.run_id = "run-2";
    other_lineage.lineage_id = "lineage-2";
    other_lineage.generation = 7;  // generation 7 of another lineage is a different key
    other_lineage = commit_publication(layout, other_lineage);
    EXPECT_TRUE(layout.generation(first.owner, other_lineage.lineage, 7));
}

TEST(MemoryV3Layout, AnIndexRowThatNamesASegmentTheStageDoesNotAppendIsRefused) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          seed = commit_publication(layout, Parts{});
    {
        Parts parts = seed;
        parts.head = "head-2";
        plan(layout, parts);
        Stage stage = stage_parts(layout, parts);
        stage.add_effect_id(parts.owner, parts.run, "effect", parts.run_sequence + 4);
        const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::DanglingIndexRow);
        EXPECT_EQ(verdict.index, IndexKind::EffectId);
    }
    {  // A generation whose lineage segment carries another generation in its column.
        Parts parts = seed;
        parts.head = "head-2";
        parts.generation = 3;
        plan(layout, parts);
        Stage stage = stage_parts(layout, parts);
        stage.add_generation(parts.owner, parts.lineage, 9, GenerationLocator{parts.lineage_sequence, parts.run,
                                                                              parts.run_sequence});
        const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::DanglingIndexRow);
        EXPECT_EQ(verdict.index, IndexKind::Generation);
    }
    {  // A generation column with no index row.
        Stage hand = layout.begin_stage();
        SegmentColumns columns;
        columns.generation_ordinal = 5;
        hand.append_segment(SegmentKey{StreamKind::Lineage, seed.lineage, 2}, fake_segment("l"), columns);
        LineageRef next;
        next.sequence = 2;
        next.head_id = "l2";
        hand.move_lineage_ref(seed.lineage, tuple_of(*layout.lineage_ref(seed.lineage)), next);
        const StageVerdict verdict = expect_refused(layout, hand, VerdictKind::DanglingIndexRow);
        EXPECT_EQ(verdict.index, IndexKind::Generation);
    }
}

TEST(MemoryV3Layout, TheChildIndexKeepsOneRowPerRelationSegmentAndAnswersTheLatest) {
    Seeded seeded;
    const auto          owner = seeded.ids.owner;
    const RelationSubject parent{seeded.ids.run};
    std::uint64_t child_a = 0;
    std::uint64_t child_b = 0;
    {
        Stage stage = seeded.layout.begin_stage();
        child_a = stage.run_ordinal(owner, "child-a");
        child_b = stage.run_ordinal(owner, "child-b");
        stage_relation(stage, seeded.layout, owner, parent, child_a, "r1");
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    for (const auto& [child, head] : std::vector<std::pair<std::uint64_t, std::string>>{{child_b, "r2"}, {child_a, "r3"}}) {
        Stage stage = seeded.layout.begin_stage();
        stage_relation(stage, seeded.layout, owner, parent, child, head);
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    EXPECT_EQ(seeded.layout.child_segment(owner, parent, child_a), std::optional<std::uint64_t>(3));
    EXPECT_EQ(seeded.layout.child_segment(owner, parent, child_b), std::optional<std::uint64_t>(2));
    EXPECT_FALSE(seeded.layout.child_segment(owner, parent, child_b + 10).has_value());
    // The index answers for each relation segment that holds a child, not only for the latest.
    EXPECT_TRUE(seeded.layout.has_child_row(owner, parent, child_a, 1)) << "an earlier row, which child_segment no longer answers";
    EXPECT_FALSE(seeded.layout.has_child_row(owner, parent, child_a, 2));
    EXPECT_TRUE(seeded.layout.has_child_row(owner, parent, child_a, 3));
    EXPECT_TRUE(seeded.layout.has_child_row(owner, parent, child_b, 2));
    EXPECT_FALSE(seeded.layout.has_child_row(owner, parent, child_b, 3));
    EXPECT_FALSE(seeded.layout.has_child_row(owner, parent, child_b + 10, 2));
    EXPECT_EQ(seeded.layout.children_of(owner, parent),
              (std::vector<std::pair<std::uint64_t, std::uint64_t>>{{child_a, 3}, {child_b, 2}}));
    // The segment a row names holds that child in its column.
    EXPECT_EQ(seeded.layout.stream(StreamKind::Relation, parent.ordinal).at(3)->child_run_ordinal,
              std::optional<std::uint64_t>(child_a));
}

TEST(MemoryV3Layout, AChildRowAndTheColumnOfTheSegmentItNamesMustAgree) {
    Seeded seeded;
    const auto            owner = seeded.ids.owner;
    const RelationSubject parent{seeded.ids.run};
    Stage                 setup = seeded.layout.begin_stage();
    const auto            child = setup.run_ordinal(owner, "child-a");
    const auto            other = setup.run_ordinal(owner, "child-b");
    ASSERT_TRUE(setup.check().ok());
    ASSERT_TRUE(setup.commit());
    {  // The row names child-b; the segment's column says child-a.
        Stage          stage = seeded.layout.begin_stage();
        SegmentColumns columns;
        columns.child_run_ordinal = child;
        stage.append_segment(SegmentKey{StreamKind::Relation, parent.ordinal, 1}, fake_segment("r"), columns);
        stage.add_child(owner, parent, other, 1);
        RelationRef next;
        next.sequence = 1;
        next.head_id = "r1";
        stage.move_relation_ref(parent, std::nullopt, next);
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::DanglingIndexRow);
        EXPECT_EQ(verdict.index, IndexKind::Child);
    }
    {  // A segment that holds a row of a child, with no child index row.
        Stage          stage = seeded.layout.begin_stage();
        SegmentColumns columns;
        columns.child_run_ordinal = child;
        stage.append_segment(SegmentKey{StreamKind::Relation, parent.ordinal, 1}, fake_segment("r"), columns);
        RelationRef next;
        next.sequence = 1;
        next.head_id = "r1";
        stage.move_relation_ref(parent, std::nullopt, next);
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::DanglingIndexRow);
        EXPECT_EQ(verdict.index, IndexKind::Child);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Density, and the segment key.
// ---------------------------------------------------------------------------------------------------------------------

// A one-segment append to an existing stream of each kind, at `sequence`, with a ref move to the same sequence.
Stage append_at(MemoryV3Layout& layout, const Parts& ids, StreamKind kind, std::uint64_t sequence,
                bool move_ref = true) {
    Stage stage = layout.begin_stage();
    switch (kind) {
        case StreamKind::Run: {
            stage.append_segment(SegmentKey{kind, ids.run, sequence}, fake_segment("a"));
            if (move_ref) {
                stage.move_run_ref(ids.run, tuple_of(*layout.run_ref(ids.run)), make_run_ref(sequence, ids.fence, "h"));
            }
            break;
        }
        case StreamKind::Lineage: {
            stage.append_segment(SegmentKey{kind, ids.lineage, sequence}, fake_segment("a"));
            if (move_ref) {
                LineageRef next;
                next.sequence = sequence;
                next.head_id = "h";
                stage.move_lineage_ref(ids.lineage, tuple_of(*layout.lineage_ref(ids.lineage)), next);
            }
            break;
        }
        case StreamKind::Relation: {
            stage.append_segment(SegmentKey{kind, ids.run, sequence}, fake_segment("a"));
            if (move_ref) {
                RelationRef next;
                next.sequence = sequence;
                next.head_id = "h";
                stage.move_relation_ref(RelationSubject{ids.run},
                                        tuple_of(*layout.relation_ref(RelationSubject{ids.run})), next);
            }
            break;
        }
        case StreamKind::CoreThread:
            break;
    }
    return stage;
}

// A layout with each of the three kinds of stream at sequence 2.
struct Dense {
    Dense() : layout(LayoutOptions{kChunk}) {
        Parts parts;
        ids = commit_publication(layout, parts);
        parts.head = "head-2";
        ids = commit_publication(layout, parts);
        Stage stage = layout.begin_stage();
        const auto child = stage.run_ordinal(ids.owner, "child");
        stage_relation(stage, layout, ids.owner, RelationSubject{ids.run}, child, "r1");
        EXPECT_TRUE(stage.check().ok());
        EXPECT_TRUE(stage.commit());
        child_run = child;
        Stage second = layout.begin_stage();
        stage_relation(second, layout, ids.owner, RelationSubject{ids.run}, child, "r2");
        EXPECT_TRUE(second.check().ok());
        EXPECT_TRUE(second.commit());
    }
    MemoryV3Layout layout;
    Parts          ids;
    std::uint64_t  child_run = 0;
};

class MemoryV3LayoutDensity : public ::testing::TestWithParam<StreamKind> {};
INSTANTIATE_TEST_SUITE_P(Streams, MemoryV3LayoutDensity,
                         ::testing::Values(StreamKind::Run, StreamKind::Lineage, StreamKind::Relation),
                         [](const ::testing::TestParamInfo<StreamKind>& info) {
                             switch (info.param) {
                                 case StreamKind::Run: return std::string("run");
                                 case StreamKind::Relation: return std::string("relation");
                                 case StreamKind::Lineage: return std::string("lineage");
                                 case StreamKind::CoreThread: return std::string("core");
                             }
                             return std::string("unknown");
                         });

TEST_P(MemoryV3LayoutDensity, AnAppendAtTheRefsSequencePlusOneIsAccepted) {
    Dense dense;
    Stage stage = append_at(dense.layout, dense.ids, GetParam(), 3);
    EXPECT_TRUE(stage.check().ok());
    EXPECT_TRUE(stage.commit());
    EXPECT_EQ(dense.layout.head_sequence(GetParam(), GetParam() == StreamKind::Lineage ? dense.ids.lineage : dense.ids.run),
              std::optional<std::uint64_t>(3));
}

TEST_P(MemoryV3LayoutDensity, AnAppendBeyondTheNextSequenceIsRefused) {
    Dense dense;
    Stage stage = append_at(dense.layout, dense.ids, GetParam(), 4);
    const StageVerdict verdict = expect_refused(dense.layout, stage, VerdictKind::NotDense);
    EXPECT_EQ(verdict.expected_sequence, 3u);
    ASSERT_TRUE(verdict.segment);
    EXPECT_EQ(verdict.segment->sequence, 4u);
}

TEST_P(MemoryV3LayoutDensity, AnAppendAtASequenceThatIsHeldIsRefusedAsTheSegmentKey) {
    for (const std::uint64_t held : {1u, 2u}) {
        Dense dense;
        Stage stage = append_at(dense.layout, dense.ids, GetParam(), held);
        const StageVerdict verdict = expect_refused(dense.layout, stage, VerdictKind::SegmentKeyTaken);
        ASSERT_TRUE(verdict.segment);
        EXPECT_EQ(verdict.segment->sequence, held);
    }
}

TEST_P(MemoryV3LayoutDensity, AnAppendWithoutItsRefMoveIsRefused) {
    Dense dense;
    Stage stage = append_at(dense.layout, dense.ids, GetParam(), 3, false);
    expect_refused(dense.layout, stage, VerdictKind::AppendRefMismatch);
}

TEST(MemoryV3Layout, ARefMoveMustReachTheSequenceOfTheSegmentAppended) {
    Dense dense;
    {  // The ref moves by 2 over an append of 1.
        Stage stage = dense.layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Run, dense.ids.run, 3}, fake_segment("a"));
        stage.move_run_ref(dense.ids.run, tuple_of(*dense.layout.run_ref(dense.ids.run)),
                           make_run_ref(4, dense.ids.fence, "h"));
        expect_refused(dense.layout, stage, VerdictKind::AppendRefMismatch);
    }
    {  // A ref move with no append at all.
        Stage stage = dense.layout.begin_stage();
        stage.move_run_ref(dense.ids.run, tuple_of(*dense.layout.run_ref(dense.ids.run)),
                           make_run_ref(3, dense.ids.fence, "h"));
        expect_refused(dense.layout, stage, VerdictKind::AppendRefMismatch);
    }
}

TEST(MemoryV3Layout, AFirstAppendOfANewStreamIsAtSequenceOne) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    for (const std::uint64_t sequence : {2u, 1u}) {
        Stage      stage = layout.begin_stage();
        const auto owner = stage.owner_ordinal("owner");
        const auto run = stage.run_ordinal(owner, "run");
        stage.append_segment(SegmentKey{StreamKind::Run, run, sequence}, fake_segment("a"));
        stage.move_run_ref(run, std::nullopt, make_run_ref(sequence, 1, "h"));
        if (sequence == 2) {
            const StageVerdict verdict = expect_refused(layout, stage, VerdictKind::NotDense);
            EXPECT_EQ(verdict.expected_sequence, 1u);
        } else {
            EXPECT_TRUE(stage.check().ok());
            EXPECT_TRUE(stage.commit());
        }
    }
}

TEST(MemoryV3Layout, ARelationAppendIsAtTheEpochPlusOne) {
    Dense dense;
    const RelationSubject parent{dense.ids.run};
    ASSERT_EQ(dense.layout.relation_ref(parent)->sequence, 2u);  // the epoch
    Stage stage = dense.layout.begin_stage();
    stage_relation(stage, dense.layout, dense.ids.owner, parent, dense.child_run, "r3");
    EXPECT_TRUE(stage.check().ok());
    EXPECT_TRUE(stage.commit());
    EXPECT_EQ(dense.layout.relation_ref(parent)->sequence, 3u);
    EXPECT_EQ(dense.layout.stream(StreamKind::Relation, parent.ordinal).length(), 3u);
}

TEST(MemoryV3Layout, APeerMustBeAnotherSegmentOfTheSameTransaction) {
    Seeded seeded;
    for (int variant = 0; variant < 3; ++variant) {
        Parts parts = seeded.next();
        Stage stage = seeded.layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Lineage, seeded.ids.lineage, parts.lineage_sequence},
                             fake_segment("l"));
        LineageRef lineage_next;
        lineage_next.sequence = parts.lineage_sequence;
        lineage_next.head_id = "l";
        stage.move_lineage_ref(seeded.ids.lineage, parts.expected_lineage, lineage_next);
        SegmentColumns columns;
        switch (variant) {
            case 0:  // a segment that is not in the transaction
                columns.peers = {TransactionPeer{StreamKind::Lineage, seeded.ids.lineage, parts.lineage_sequence + 3}};
                break;
            case 1:  // the segment's own stream
                columns.peers = {TransactionPeer{StreamKind::Run, seeded.ids.run, parts.run_sequence}};
                break;
            default:  // a stream of the transaction under another subject
                columns.peers = {TransactionPeer{StreamKind::Lineage, seeded.ids.lineage + 5, parts.lineage_sequence}};
                break;
        }
        stage.append_segment(SegmentKey{StreamKind::Run, seeded.ids.run, parts.run_sequence}, fake_segment("r"), columns);
        stage.move_run_ref(seeded.ids.run, parts.expected_run, make_run_ref(parts.run_sequence, parts.fence, "h"));
        const StageVerdict verdict = expect_refused(seeded.layout, stage, VerdictKind::BadPeer);
        ASSERT_TRUE(verdict.segment) << variant;
        EXPECT_EQ(verdict.segment->kind, StreamKind::Run) << variant;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Streams: shared persistent storage.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3Layout, AStreamHoldsEverySegmentAcrossChunksAndTheFirstIsAlwaysAtHand) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          parts;
    parts.with_lineage = false;
    constexpr std::uint64_t kSegments = 10;  // three full chunks and one more
    for (std::uint64_t n = 1; n <= kSegments; ++n) {
        parts.head = "head-" + std::to_string(n);
        parts = commit_publication(layout, parts);
    }
    const StreamHandle handle = layout.stream(StreamKind::Run, parts.run);
    EXPECT_EQ(handle.length(), kSegments);
    for (std::uint64_t n = 1; n <= kSegments; ++n) {
        const auto record = handle.at(n);
        ASSERT_TRUE(record) << n;
        EXPECT_EQ(record->segment.body, "run-" + std::to_string(n));
        EXPECT_EQ(decode_segment_header(record->segment.header).body_length, record->segment.body.size());
    }
    EXPECT_FALSE(handle.at(0));
    EXPECT_FALSE(handle.at(kSegments + 1));
    EXPECT_TRUE(layout.stream(StreamKind::Run, parts.run + 50).empty());
    EXPECT_EQ(layout.stream(StreamKind::Run, parts.run + 50).length(), 0u);
}

TEST(MemoryV3Layout, AHandleTakenBeforeACommitKeepsAnsweringTheStreamAsItWas) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          parts;
    parts.with_lineage = false;
    std::vector<StreamHandle> handles;
    for (std::uint64_t n = 1; n <= 8; ++n) {
        parts.head = "head-" + std::to_string(n);
        parts = commit_publication(layout, parts);
        handles.push_back(layout.stream(StreamKind::Run, parts.run));
    }
    // The first handle shares chunks with the later ones; none of them changed when the stream grew.
    for (std::uint64_t n = 1; n <= 8; ++n) {
        const StreamHandle& handle = handles[n - 1];
        EXPECT_EQ(handle.length(), n);
        EXPECT_FALSE(handle.at(n + 1)) << "handle " << n;
        for (std::uint64_t s = 1; s <= n; ++s) {
            ASSERT_TRUE(handle.at(s));
            EXPECT_EQ(handle.at(s)->segment.body, "run-" + std::to_string(s)) << "handle " << n << " segment " << s;
        }
    }
    // The segments are shared between handles, not copied.
    EXPECT_EQ(handles[0].at(1), handles[7].at(1));
    EXPECT_EQ(handles[4].at(5), handles[7].at(5));
}

TEST(MemoryV3Layout, ASnapshotAnswersTheStateItWasTakenInAfterLaterCommits) {
    Seeded seeded;
    const SegmentKey key{StreamKind::Run, seeded.ids.run, 1};
    StreamSnapshotSource snapshot = seeded.layout.capture_point_read(key);
    Parts                next = seeded.next();
    Stage                stage = stage_parts(seeded.layout, next);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());

    const SegmentKey later{StreamKind::Run, seeded.ids.run, 2};
    const std::vector<SegmentKey> keys{key, later};
    const auto answers = snapshot.fetch(keys);
    ASSERT_EQ(answers.size(), 2u);
    EXPECT_TRUE(answers[0].has_value());
    EXPECT_FALSE(answers[1].has_value());  // committed after the snapshot
    EXPECT_EQ(snapshot.head_sequence(StreamKind::Run, seeded.ids.run), std::optional<std::uint64_t>(1));
    // A snapshot taken now sees both.
    StreamSnapshotSource fresh = seeded.layout.capture_point_read(later);
    EXPECT_EQ(fresh.head_sequence(StreamKind::Run, seeded.ids.run), std::optional<std::uint64_t>(2));
    EXPECT_TRUE(fresh.fetch(std::vector<SegmentKey>{later})[0].has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// The segment source.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3Layout, TheSourceEchoesEachKeyAnswersAbsentSegmentsAbsentAndTakesSeveralKeysInOneCall) {
    Seeded seeded;
    Parts  second = seeded.next();
    Stage  stage = stage_parts(seeded.layout, second);
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
    const auto run = seeded.ids.run;

    StreamSnapshotSource source = seeded.layout.capture({StreamId{StreamKind::Run, run}});
    const std::vector<SegmentKey> keys{
        SegmentKey{StreamKind::Run, run, 2},
        SegmentKey{StreamKind::Run, run, 7},   // beyond the head
        SegmentKey{StreamKind::Run, run, 0},   // no such sequence
        SegmentKey{StreamKind::Run, run, 1},
        SegmentKey{StreamKind::Run, run, 2},   // asked twice
    };
    const auto answers = source.fetch(keys);
    ASSERT_EQ(answers.size(), keys.size());
    ASSERT_TRUE(answers[0]);
    EXPECT_EQ(answers[0]->key, keys[0]);
    EXPECT_EQ(answers[0]->segment.body, "run-2");
    EXPECT_FALSE(answers[1]);
    EXPECT_FALSE(answers[2]);
    ASSERT_TRUE(answers[3]);
    EXPECT_EQ(answers[3]->key, keys[3]);
    EXPECT_EQ(answers[3]->segment.body, "run-1");
    ASSERT_TRUE(answers[4]);
    EXPECT_EQ(answers[4]->key, keys[4]);
    EXPECT_EQ(answers[4]->segment, answers[0]->segment);
    EXPECT_TRUE(source.fetch({}).empty());
}

TEST(MemoryV3Layout, TheSourceServesThePeersColumnAsTheBytesTheEncoderGives) {
    Seeded seeded;
    const auto run = seeded.ids.run;
    const auto lineage = seeded.ids.lineage;
    StreamSnapshotSource source = seeded.layout.capture_point_read(SegmentKey{StreamKind::Run, run, 1});
    const auto answers = source.fetch(std::vector<SegmentKey>{SegmentKey{StreamKind::Run, run, 1},
                                                              SegmentKey{StreamKind::Lineage, lineage, 1}});
    ASSERT_TRUE(answers[0] && answers[1]);
    const std::vector<TransactionPeer> peers{TransactionPeer{StreamKind::Lineage, lineage, 1}};
    ASSERT_TRUE(answers[0]->peers.has_value());
    EXPECT_EQ(*answers[0]->peers, encode_transaction_peers(peers));
    EXPECT_EQ(decode_transaction_peers(*answers[0]->peers), peers);
    EXPECT_FALSE(answers[1]->peers.has_value());  // a segment without a tagged reference has no column

    // The record keeps the peers sorted, whatever order they were given in.
    Stage stage = seeded.layout.begin_stage();
    const auto owner = stage.owner_ordinal("owner");
    const auto run_2 = stage.run_ordinal(owner, "run-2");
    const auto l_hi = stage.lineage_ordinal(owner, "lineage-hi");
    const auto l_lo = stage.lineage_ordinal(owner, "lineage-lo");
    ASSERT_LT(l_hi, l_lo);
    SegmentColumns columns;
    columns.peers = {TransactionPeer{StreamKind::Lineage, l_lo, 1}, TransactionPeer{StreamKind::Lineage, l_hi, 1}};
    stage.append_segment(SegmentKey{StreamKind::Run, run_2, 1}, fake_segment("r"), columns);
    for (const auto l : {l_hi, l_lo}) {
        stage.append_segment(SegmentKey{StreamKind::Lineage, l, 1}, fake_segment("l"));
        LineageRef ref;
        ref.sequence = 1;
        ref.head_id = "l";
        stage.move_lineage_ref(l, std::nullopt, ref);
    }
    stage.move_run_ref(run_2, std::nullopt, make_run_ref(1, 1, "h"));
    ASSERT_TRUE(stage.check().ok());
    ASSERT_TRUE(stage.commit());
    const auto record = seeded.layout.stream(StreamKind::Run, run_2).at(1);
    ASSERT_TRUE(record);
    EXPECT_EQ(record->peers, (std::vector<TransactionPeer>{TransactionPeer{StreamKind::Lineage, l_hi, 1},
                                                           TransactionPeer{StreamKind::Lineage, l_lo, 1}}));
    EXPECT_EQ(record->peers_column, std::optional<std::string>(encode_transaction_peers(record->peers)));
}

TEST(MemoryV3Layout, ASnapshotForAPointReadHoldsTheTargetsStreamAndThePeersStreamsOnly) {
    Seeded seeded;
    const auto run = seeded.ids.run;
    const auto lineage = seeded.ids.lineage;
    StreamSnapshotSource source = seeded.layout.capture_point_read(SegmentKey{StreamKind::Run, run, 1});
    EXPECT_TRUE(source.captured(StreamKind::Run, run));
    EXPECT_TRUE(source.captured(StreamKind::Lineage, lineage));
    EXPECT_FALSE(source.captured(StreamKind::Relation, run));
    // A stream the snapshot did not capture is a logic error, not an absent segment.
    EXPECT_THROW((void)source.fetch(std::vector<SegmentKey>{SegmentKey{StreamKind::Relation, run, 1}}),
                 std::logic_error);
    EXPECT_THROW((void)source.head_sequence(StreamKind::Relation, run), std::logic_error);
    EXPECT_THROW((void)source.head(StreamKind::Lineage, lineage + 9), std::logic_error);
    // A target the layout does not hold captures its own stream, which answers absent.
    StreamSnapshotSource missing = seeded.layout.capture_point_read(SegmentKey{StreamKind::Run, run + 40, 1});
    EXPECT_TRUE(missing.captured(StreamKind::Run, run + 40));
    EXPECT_FALSE(missing.fetch(std::vector<SegmentKey>{SegmentKey{StreamKind::Run, run + 40, 1}})[0].has_value());
    EXPECT_FALSE(missing.head_sequence(StreamKind::Run, run + 40).has_value());
    EXPECT_FALSE(missing.head(StreamKind::Run, run + 40).has_value());
}

TEST(MemoryV3Layout, TheHeadOfAStreamIsItsRefSequenceWithTheHeadSegmentsHeader) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          parts;
    parts.with_lineage = false;
    parts = commit_publication(layout, parts);
    const auto head = layout.head(StreamKind::Run, parts.run);
    ASSERT_TRUE(head);
    EXPECT_EQ(head->sequence, 1u);
    EXPECT_EQ(head->header, decode_segment_header(layout.stream(StreamKind::Run, parts.run).at(1)->segment.header));
    StreamSnapshotSource source = layout.capture({StreamId{StreamKind::Run, parts.run}});
    EXPECT_EQ(source.head(StreamKind::Run, parts.run)->sequence, 1u);
    EXPECT_FALSE(layout.head(StreamKind::Lineage, 1).has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// The budget ledger's key: a parent's physical runs share one relation stream.
// ---------------------------------------------------------------------------------------------------------------------

TEST(MemoryV3Layout, TwoPhysicalRunsOfOneLogicalRunReachTheSameRelationRef) {
    MemoryV3Layout layout(LayoutOptions{kChunk});
    Parts          run_a;
    run_a.run_id = "run-a";
    run_a = commit_publication(layout, run_a);
    // run-b replaces run-a: its own run id, the logical run id of run-a.
    Parts run_b;
    run_b.run_id = "run-b";
    run_b.lineage_id = "lineage-b";
    run_b = commit_publication(layout, run_b);
    ASSERT_NE(run_a.run, run_b.run);

    std::uint64_t child_1 = 0;
    {  // run-a spawns a child.
        Stage stage = layout.begin_stage();
        child_1 = stage.run_ordinal(run_a.owner, "child-1");
        const RelationSubject subject = stage.relation_subject(run_a.owner, "run-a", std::nullopt);
        EXPECT_EQ(subject.ordinal, run_a.run);
        stage_relation(stage, layout, run_a.owner, subject, child_1, "relation-1");
        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    {  // run-b spawns another: it reaches the relation ref run-a wrote, and moves it from the epoch run-a left.
        Stage stage = layout.begin_stage();
        const auto child_2 = stage.run_ordinal(run_a.owner, "child-2");
        const RelationSubject subject = stage.relation_subject(run_a.owner, "run-b", std::string_view("run-a"));
        EXPECT_EQ(subject.ordinal, run_a.run);
        EXPECT_NE(subject.ordinal, run_b.run);
        stage_relation(stage, layout, run_a.owner, subject, child_2, "relation-2");
        const StageVerdict verdict = stage.check();
        ASSERT_TRUE(verdict.ok()) << verdict.detail;
        ASSERT_TRUE(stage.commit());
    }
    const RelationSubject logical{run_a.run};
    EXPECT_EQ(layout.relation_ref(logical)->sequence, 2u);
    EXPECT_EQ(layout.relation_ref(logical)->head_id, "relation-2");
    EXPECT_EQ(layout.stream(StreamKind::Relation, logical.ordinal).length(), 2u);
    // No relation stream exists under the physical run.
    EXPECT_FALSE(layout.relation_ref(RelationSubject{run_b.run}).has_value());
    EXPECT_TRUE(layout.stream(StreamKind::Relation, run_b.run).empty());
    EXPECT_EQ(layout.children_of(run_a.owner, logical).size(), 2u);
    // A run is its own logical run when its record sets none; the parent's own run ref and its relation ref coexist.
    EXPECT_TRUE(layout.run_ref(run_a.run).has_value());
    (void)child_1;
}

// ---------------------------------------------------------------------------------------------------------------------
// Segments produced by the product's own encoder, stored through a Stage and read back by the product's readers.
// ---------------------------------------------------------------------------------------------------------------------

constexpr RecordLimits kLimits{300};

struct CodecChoice {
    bool          streamed = false;
    std::uint64_t k = 1;
};

std::string codec_name(const CodecChoice& choice) {
    return std::string(choice.streamed ? "streamed" : "none") + "_k" + std::to_string(choice.k);
}

#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)

std::string sha256_lower_hex(std::string_view bytes) {
    const auto digest = neograph::detail::sha256_digest(bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4u]);
        out.push_back(kHex[byte & 0x0fu]);
    }
    return out;
}

// A dictionary trained on small event-shaped samples; the frames the tests write are small.
const std::vector<std::uint8_t>& trained_dictionary_bytes(std::uint32_t id) {
    static const std::vector<std::uint8_t> bytes = [id] {
        std::string              buffer;
        std::vector<std::size_t> sizes;
        for (std::size_t i = 0; i < 96; ++i) {
            const std::string sample = "{\"format\":\"neograph-program-event\",\"version\":2,\"seq\":" +
                                       std::to_string(i) + ",\"run_id\":\"run-" + std::to_string(i % 17) +
                                       "\",\"payload\":{\"node\":\"worker_" + std::to_string(i % 5) +
                                       "\",\"attempt\":1,\"tokens\":" + std::to_string(120 + (i * 37) % 400) + "}}";
            sizes.push_back(sample.size());
            buffer.append(sample);
        }
        ZDICT_fastCover_params_t parameters{};
        parameters.d = 8;
        parameters.steps = 4;
        parameters.f = 20;
        parameters.accel = 1;
        parameters.nbThreads = 1;
        parameters.zParams.compressionLevel = 3;
        parameters.zParams.notificationLevel = 0;
        parameters.zParams.dictID = id;
        std::vector<std::uint8_t> dictionary(2048);
        const std::size_t         size = ZDICT_optimizeTrainFromBuffer_fastCover(
            dictionary.data(), dictionary.size(), buffer.data(), sizes.data(), static_cast<unsigned>(sizes.size()),
            &parameters);
        if (ZDICT_isError(size)) {
            throw std::runtime_error("dictionary training failed");
        }
        dictionary.resize(size);
        return dictionary;
    }();
    return bytes;
}

constexpr std::uint32_t kDictionaryId = 4242;
constexpr int           kLevel = 3;
constexpr std::uint64_t kWindowLog = 17;

#endif

struct Spec {
    StreamKind    kind;
    std::uint64_t subject;
};

struct WrittenTxn {
    std::vector<SegmentKey>                   keys;
    std::vector<std::vector<SegmentEntry>>    entries;
    std::vector<std::vector<std::string>>     texts;  // each segment's entries rebuilt by the transaction's decoder
    std::vector<std::vector<TransactionPeer>> peers;
};

using Fill = std::function<void(TransactionEncoder&, const std::vector<std::size_t>&)>;

// The writer of the end-to-end tests: the product's encoder in the scopes the layout's own head gives, the product's
// segment encoders for the chosen construction, and a Stage that stores the segments and moves the refs.
class StoredWriter {
public:
    explicit StoredWriter(CodecChoice choice)
        : layout(LayoutOptions{kChunk}), choice_(choice), rules_(container_rules(1u << 24, 300)) {
        profile_none_ = profiles_.intern(
            CodecProfile{rules_.container_versions.front(), rules_.write_field_table_version, 0, std::nullopt,
                         std::nullopt, std::nullopt, choice.k},
            rules_);
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
        const auto&            bytes = trained_dictionary_bytes(kDictionaryId);
        const std::string_view text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        dictionaries_.add(DictionaryEntry{kDictionaryId, sha256_lower_hex(text), bytes.size()}, text);
        profile_streamed_ = profiles_.intern(
            CodecProfile{rules_.container_versions.front(), rules_.write_field_table_version, 1, kDictionaryId,
                         kWindowLog, std::int64_t{kLevel}, choice.k},
            rules_);
#endif
        // The subjects the tests write to: one run, three lineages.
        Stage stage = layout.begin_stage();
        owner = stage.owner_ordinal("owner");
        run = stage.run_ordinal(owner, "run");
        for (const char* id : {"lineage-own", "lineage-source", "lineage-plain"}) {
            lineages.push_back(stage.lineage_ordinal(owner, id));
        }
        if (!stage.check().ok() || !stage.commit()) {
            throw std::runtime_error("the subjects were not created");
        }
    }

    [[nodiscard]] StreamReadEnv env() {
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
        return StreamReadEnv(profiles_, rules_, &dictionaries_);
#else
        return StreamReadEnv(profiles_, rules_);
#endif
    }

    [[nodiscard]] std::uint64_t write_profile() const {
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
        if (choice_.streamed) {
            return profile_streamed_;
        }
#endif
        return profile_none_;
    }

    WrittenTxn txn(const std::vector<Spec>& specs, const Fill& fill) {
        std::vector<StreamId> ids;
        for (const Spec& spec : specs) {
            ids.push_back(StreamId{spec.kind, spec.subject});
        }
        StreamSnapshotSource source = layout.capture(ids);

        TransactionEncoder       encoder(kLimits);
        std::vector<std::size_t> segments;
        std::vector<std::uint64_t> indexes;
        WrittenTxn               out;
        for (const Spec& spec : specs) {
            WriteScope written = build_write_scope(env(), source, spec.kind, spec.subject,
                                                   source.head(spec.kind, spec.subject), write_profile(), false);
            out.keys.push_back(SegmentKey{spec.kind, spec.subject, written.sequence});
            indexes.push_back(written.index_in_frame);
            segments.push_back(encoder.add_segment(std::move(written.scope)));
        }
        fill(encoder, segments);
        out.entries = encoder.finish();

        TransactionDecoder model(kLimits);
        for (std::size_t s = 0; s < segments.size(); ++s) {
            (void)model.add_segment(encoder.scope(s), out.entries[s], encoder.peers(s));
        }
        for (std::size_t s = 0; s < segments.size(); ++s) {
            out.texts.push_back(model.rebuild_segment(s));
            std::vector<TransactionPeer> peers;
            for (const std::size_t peer : encoder.peers(s)) {
                peers.push_back(TransactionPeer{specs[peer].kind, specs[peer].subject, out.keys[peer].sequence});
            }
            out.peers.push_back(std::move(peers));
        }

        Stage stage = layout.begin_stage();
        for (std::size_t s = 0; s < segments.size(); ++s) {
            SegmentColumns columns;
            columns.peers = out.peers[s];
            stage.append_segment(out.keys[s], encode(specs[s], indexes[s], out.entries[s]), std::move(columns));
            move_ref(stage, specs[s], out.keys[s].sequence);
        }
        const StageVerdict verdict = stage.check();
        if (!verdict.ok() || !stage.commit()) {
            throw std::runtime_error("the transaction was refused: " + verdict.detail);
        }
        return out;
    }

    MemoryV3Layout             layout;
    std::uint64_t              owner = 0;
    std::uint64_t              run = 0;
    std::vector<std::uint64_t> lineages;

private:
    Segment encode(const Spec& spec, std::uint64_t index, const std::vector<SegmentEntry>& entries) {
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
        if (choice_.streamed) {
            std::optional<FrameCompressor>& frame = frames_[{spec.kind, spec.subject}];
            if (index == 0) {
                frame.emplace(dictionaries_, kDictionaryId, CodecSettings{kLevel, kWindowLog, choice_.k});
            }
            return encode_streamed_segment(*frame, profile_streamed_, index, entries, profiles_, rules_);
        }
#endif
        (void)spec;
        return encode_segment(profile_none_, index, entries, profiles_, rules_);
    }

    void move_ref(Stage& stage, const Spec& spec, std::uint64_t sequence) {
        switch (spec.kind) {
            case StreamKind::Run: {
                const auto current = layout.run_ref(spec.subject);
                stage.move_run_ref(spec.subject, current ? std::optional<RefTuple>(tuple_of(*current)) : std::nullopt,
                                   make_run_ref(sequence, 1, "head-" + std::to_string(sequence)));
                break;
            }
            case StreamKind::Lineage: {
                const auto current = layout.lineage_ref(spec.subject);
                LineageRef next;
                next.sequence = sequence;
                next.head_id = "head-" + std::to_string(sequence);
                stage.move_lineage_ref(spec.subject, current ? std::optional<RefTuple>(tuple_of(*current)) : std::nullopt,
                                       std::move(next));
                break;
            }
            case StreamKind::Relation:
            case StreamKind::CoreThread:
                throw std::logic_error("the end-to-end tests write run and lineage streams");
        }
    }

    CodecChoice       choice_;
    ContainerRules    rules_;
    CodecProfileTable profiles_;
    std::uint64_t     profile_none_ = 0;
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
    DictionarySet                                                        dictionaries_;
    std::uint64_t                                                        profile_streamed_ = 0;
    std::map<std::pair<StreamKind, std::uint64_t>, std::optional<FrameCompressor>> frames_;
#endif
};

std::string event_text(std::uint64_t sequence) {
    for (const auto& [name, event] : record_v3_cases::events()) {
        if (name == "terminal") {
            return record_v3_cases::crafted(event.serialize_canonical(), [&](json& v) { v["sequence"] = sequence; });
        }
    }
    ADD_FAILURE() << "no terminal event fixture";
    return {};
}

std::string lineage_head_text(std::uint64_t updated_at_ms) {
    const auto lineage = record_v3_cases::generation_and_lineage().second;
    return record_v3_cases::crafted(lineage.serialize_canonical(),
                                    [&](json& v) { v["updated_at_ms"] = updated_at_ms; });
}

std::string result_text(const std::string& child) {
    return record_v3_cases::relation_child_result(child).serialize_canonical();
}

std::string run_record_ended_by(const std::string& child) {
    return record_v3_cases::crafted(
        record_v3_cases::run_record(record_v3_cases::first_journal()).serialize_canonical(),
        [&](json& v) { v["terminal_result"] = json::parse(result_text(child)); });
}

// What segment `n` of the run stream holds: the first the run invocation and the result of child-1; the fifth the result
// of child-2; the sixth a run record ended by child-2; the ninth one ended by child-1 (named from the first segment);
// every segment one event.
Fill run_fill(std::uint64_t n) {
    return [n](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        if (n == 1) {
            (void)encoder.add_record(s[0], record_v3_cases::invocation().serialize_canonical());
            (void)encoder.add_record(s[0], result_text("child-1"));
        }
        (void)encoder.add_record(s[0], event_text(n));
        if (n == 5) {
            (void)encoder.add_record(s[0], result_text("child-2"));
        }
        if (n == 6) {
            (void)encoder.add_record(s[0], run_record_ended_by("child-2"));
        }
        if (n == 9) {
            (void)encoder.add_record(s[0], run_record_ended_by("child-1"));
        }
    };
}

std::vector<CodecChoice> codec_choices() {
    std::vector<CodecChoice> choices;
    for (const std::uint64_t k : {1u, 2u, 8u}) {
        choices.push_back(CodecChoice{false, k});
    }
#if defined(NEOGRAPH_MEMORY_V3_TESTS_HAVE_ZSTD)
    for (const std::uint64_t k : {1u, 2u, 8u}) {
        choices.push_back(CodecChoice{true, k});
    }
#endif
    return choices;
}

class MemoryV3LayoutCodecs : public ::testing::TestWithParam<CodecChoice> {};
INSTANTIATE_TEST_SUITE_P(Codecs, MemoryV3LayoutCodecs, ::testing::ValuesIn(codec_choices()),
                         [](const ::testing::TestParamInfo<CodecChoice>& info) { return codec_name(info.param); });

// Reads every segment of the stream through a point read over the layout, and the whole stream through a replay, and
// compares both with what the encoder produced.
void expect_stream_reads_back(StoredWriter& writer, const Spec& spec, const std::vector<WrittenTxn>& written,
                              std::size_t segment_in_txn, const std::string& label) {
    const StreamReadEnv env = writer.env();
    for (const WrittenTxn& txn : written) {
        const SegmentKey key = txn.keys[segment_in_txn];
        StreamSnapshotSource source = writer.layout.capture_point_read(key);
        PointRead            read = assemble_point_read(env, source, key);
        EXPECT_EQ(read.decoder.rebuild_segment(read.target), txn.texts[segment_in_txn]) << label << " " << key.sequence;
        EXPECT_EQ(read.peers, txn.peers[segment_in_txn]) << label << " " << key.sequence;
    }

    StreamSnapshotSource source = writer.layout.capture({StreamId{spec.kind, spec.subject}});
    const auto head_sequence = source.head_sequence(spec.kind, spec.subject);
    ASSERT_TRUE(head_sequence) << label;
    EXPECT_EQ(*head_sequence, written.size()) << label;
    StreamReplay replay(env, source, spec.kind, spec.subject, *head_sequence);
    std::uint64_t seen = 0;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        ++seen;
        ASSERT_LE(seen, written.size()) << label;
        const WrittenTxn& want = written[static_cast<std::size_t>(seen - 1)];
        EXPECT_EQ(next->sequence, seen) << label;
        EXPECT_EQ(next->entries, want.entries[segment_in_txn]) << label << " " << seen;
        EXPECT_EQ(next->peers, want.peers[segment_in_txn]) << label << " " << seen;
    }
    EXPECT_EQ(seen, written.size()) << label;
}

TEST_P(MemoryV3LayoutCodecs, ARunStreamStoredThroughStagesReadsBackByPointReadAndByReplay) {
    const CodecChoice choice = GetParam();
    StoredWriter      writer(choice);
    const Spec        run{StreamKind::Run, writer.run};
    std::vector<WrittenTxn> written;
    for (std::uint64_t n = 1; n <= 11; ++n) {
        written.push_back(writer.txn({run}, run_fill(n)));
    }
    EXPECT_EQ(writer.layout.head_sequence(StreamKind::Run, writer.run), std::optional<std::uint64_t>(11));
    expect_stream_reads_back(writer, run, written, 0, codec_name(choice));
}

TEST_P(MemoryV3LayoutCodecs, ARunSegmentAndItsLineagePeerStoredInOneStageReadBack) {
    const CodecChoice choice = GetParam();
    StoredWriter      writer(choice);
    const Spec        run{StreamKind::Run, writer.run};
    const Spec        lineage{StreamKind::Lineage, writer.lineages[2]};
    std::vector<WrittenTxn> run_written;
    for (std::uint64_t n = 1; n <= 5; ++n) {
        run_written.push_back(writer.txn({run}, run_fill(n)));
    }
    for (std::uint64_t n = 1; n <= 3; ++n) {
        (void)writer.txn({lineage}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
            (void)encoder.add_record(s[0], lineage_head_text(100 + n));
        });
    }
    const std::string head_text = lineage_head_text(104);
    const std::string pub_text = record_v3_cases::crafted(
        record_v3_cases::publication_v8_lineage().serialize_canonical(),
        [&](json& v) { v["run_lineage"] = json::parse(head_text); });
    EntryRef root{};
    const WrittenTxn both = writer.txn({lineage, run}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], head_text);
        root = encoder.add_record_tree(s[1], pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Lineage ? s[0] : s[1];
        });
    });
    ASSERT_EQ(both.keys[0].sequence, 4u);
    ASSERT_EQ(both.keys[1].sequence, 6u);
    ASSERT_EQ(both.peers[1].size(), 1u);

    const StreamReadEnv env = writer.env();
    StreamSnapshotSource source = writer.layout.capture_point_read(both.keys[1]);
    EXPECT_TRUE(source.captured(StreamKind::Lineage, lineage.subject));
    PointRead read = assemble_point_read(env, source, both.keys[1]);
    ASSERT_EQ(read.peers.size(), 1u);
    EXPECT_EQ(read.peers[0], (TransactionPeer{StreamKind::Lineage, lineage.subject, 4}));
    EXPECT_EQ(read.decoder.rebuild_and_verify(read.target, root.index), pub_text);
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), both.texts[1]);
    // The stored peers column is the bytes the product's encoder gives for the transaction's peers.
    EXPECT_EQ(*writer.layout.stream(StreamKind::Run, writer.run).at(6)->peers_column,
              encode_transaction_peers(both.peers[1]));
}

TEST_P(MemoryV3LayoutCodecs, AForkWithTwoLineagePeersStoredInOneStageReadsBackWithBothPeers) {
    const CodecChoice choice = GetParam();
    StoredWriter      writer(choice);
    const Spec        run{StreamKind::Run, writer.run};
    const Spec        own{StreamKind::Lineage, writer.lineages[0]};
    const Spec        source_stream{StreamKind::Lineage, writer.lineages[1]};
    for (std::uint64_t n = 1; n <= 2; ++n) {
        (void)writer.txn({run}, run_fill(n));
        (void)writer.txn({own}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
            (void)encoder.add_record(s[0], lineage_head_text(200 + n));
        });
    }
    (void)writer.txn({source_stream}, [&](TransactionEncoder& encoder, const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], lineage_head_text(300));
    });

    const std::string pub_text = record_v3_cases::publication_fork_text();
    const json        pub = neograph::detail::parse_json_strict(pub_text);
    const std::string generation_text =
        neograph::detail::canonical_json_bytes(pub[std::string("run_generation")]);
    const std::string own_head_text = neograph::detail::canonical_json_bytes(pub[std::string("run_lineage")]);
    const std::string source_head_text =
        neograph::detail::canonical_json_bytes(pub[std::string("fork_source_lineage")]);
    EntryRef root{};
    const WrittenTxn fork = writer.txn({own, source_stream, run}, [&](TransactionEncoder& encoder,
                                                                      const std::vector<std::size_t>& s) {
        (void)encoder.add_record(s[0], generation_text);
        (void)encoder.add_record(s[0], own_head_text);
        (void)encoder.add_record(s[1], source_head_text);
        root = encoder.add_record_tree(s[2], pub_text, [&](StreamKind kind) -> std::optional<std::size_t> {
            return kind == StreamKind::Lineage ? s[0] : s[2];
        });
    });
    ASSERT_EQ(fork.peers[2].size(), 2u);

    const StreamReadEnv env = writer.env();
    StreamSnapshotSource source = writer.layout.capture_point_read(fork.keys[2]);
    EXPECT_TRUE(source.captured(StreamKind::Lineage, own.subject));
    EXPECT_TRUE(source.captured(StreamKind::Lineage, source_stream.subject));
    PointRead read = assemble_point_read(env, source, fork.keys[2]);
    ASSERT_EQ(read.peers.size(), 2u);
    EXPECT_EQ(read.decoder.rebuild_and_verify(read.target, root.index), pub_text);
    EXPECT_EQ(read.decoder.rebuild_segment(read.target), fork.texts[2]);

    // The run stream replays with the column of every segment; the fork's own segment lists both peers.
    StreamSnapshotSource replay_source = writer.layout.capture({StreamId{StreamKind::Run, writer.run}});
    StreamReplay         replay(env, replay_source, StreamKind::Run, writer.run,
                                *replay_source.head_sequence(StreamKind::Run, writer.run));
    std::uint64_t seen = 0;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        ++seen;
        if (next->sequence == fork.keys[2].sequence) {
            EXPECT_EQ(next->peers.size(), 2u);
        } else {
            EXPECT_TRUE(next->peers.empty());
        }
    }
    EXPECT_EQ(seen, fork.keys[2].sequence);
}

TEST_P(MemoryV3LayoutCodecs, AReaderThatTookItsSnapshotBeforeLaterCommitsReadsTheStreamAsItWas) {
    const CodecChoice choice = GetParam();
    StoredWriter      writer(choice);
    const Spec        run{StreamKind::Run, writer.run};
    std::vector<WrittenTxn> written;
    for (std::uint64_t n = 1; n <= 5; ++n) {
        written.push_back(writer.txn({run}, run_fill(n)));
    }
    StreamSnapshotSource snapshot = writer.layout.capture({StreamId{StreamKind::Run, writer.run}});
    for (std::uint64_t n = 6; n <= 9; ++n) {
        (void)writer.txn({run}, run_fill(n));
    }
    const StreamReadEnv env = writer.env();
    StreamReplay        replay(env, snapshot, StreamKind::Run, writer.run, *snapshot.head_sequence(StreamKind::Run, writer.run));
    std::uint64_t seen = 0;
    while (std::optional<ReplayedSegment> next = replay.next()) {
        ++seen;
        EXPECT_EQ(next->entries, written[static_cast<std::size_t>(seen - 1)].entries[0]);
    }
    EXPECT_EQ(seen, 5u);
    // The snapshot holds no segment past its head, while the layout does.
    EXPECT_FALSE(snapshot.fetch(std::vector<SegmentKey>{SegmentKey{StreamKind::Run, writer.run, 6}})[0].has_value());
    EXPECT_EQ(writer.layout.stream(StreamKind::Run, writer.run).length(), 9u);
}

TEST(MemoryV3Layout, ASeededStreamStartsAtFirstSequenceAndHoldsFromV2Immutable) {
    MemoryV3Layout layout(LayoutOptions{kChunk});

    std::uint64_t owner = 0;
    std::uint64_t run = 0;
    std::uint64_t lineage = 0;
    RelationSubject relation{0};
    {
        Stage stage = layout.begin_stage();
        owner       = stage.owner_ordinal("owner-seeded");
        run         = stage.run_ordinal(owner, "run-seeded");
        lineage     = stage.lineage_ordinal(owner, "lin-seeded");
        relation    = stage.relation_subject(owner, "parent-seeded", std::nullopt);
        stage.set_run_lineage(run, lineage);

        stage.append_segment(SegmentKey{StreamKind::Run, run, 5}, fake_segment("run-5"));
        stage.append_segment(SegmentKey{StreamKind::Lineage, lineage, 3}, fake_segment("lin-3"));
        stage.append_segment(SegmentKey{StreamKind::Relation, relation.ordinal, 4}, fake_segment("rel-4"));

        RunRef run_ref = make_run_ref(5, 2, "run-head-5");
        run_ref.from_v2 = true;
        stage.move_run_ref(run, std::nullopt, run_ref);

        LineageRef lin_ref;
        lin_ref.sequence = 3;
        lin_ref.head_id  = "lin-head-3";
        lin_ref.from_v2  = true;
        stage.move_lineage_ref(lineage, std::nullopt, lin_ref);

        RelationRef rel_ref;
        rel_ref.sequence = 4;
        rel_ref.head_id  = "rel-head-4";
        rel_ref.from_v2  = true;
        stage.move_relation_ref(relation, std::nullopt, rel_ref);

        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }

    EXPECT_EQ(layout.first_sequence(StreamKind::Run, run), std::optional<std::uint64_t>(5u));
    EXPECT_EQ(layout.first_sequence(StreamKind::Lineage, lineage), std::optional<std::uint64_t>(3u));
    EXPECT_EQ(layout.first_sequence(StreamKind::Relation, relation.ordinal), std::optional<std::uint64_t>(4u));
    EXPECT_EQ(layout.head_sequence(StreamKind::Run, run), std::optional<std::uint64_t>(5u));
    EXPECT_EQ(layout.head_sequence(StreamKind::Lineage, lineage), std::optional<std::uint64_t>(3u));
    EXPECT_EQ(layout.head_sequence(StreamKind::Relation, relation.ordinal), std::optional<std::uint64_t>(4u));
    EXPECT_TRUE(layout.run_ref(run)->from_v2);
    EXPECT_TRUE(layout.lineage_ref(lineage)->from_v2);
    EXPECT_TRUE(layout.relation_ref(relation)->from_v2);

    const auto& run_chain = layout.stream(StreamKind::Run, run);
    EXPECT_EQ(run_chain.first_sequence(), 5u);
    EXPECT_EQ(run_chain.length(), 5u);
    for (std::uint64_t seq = 1; seq < 5; ++seq) {
        EXPECT_EQ(run_chain.at(seq), nullptr);
    }
    EXPECT_NE(run_chain.at(5), nullptr);

    {
        const StreamSnapshotSource snapshot = layout.capture({StreamId{StreamKind::Run, run},
                                                             StreamId{StreamKind::Lineage, lineage},
                                                             StreamId{StreamKind::Relation, relation.ordinal}});
        EXPECT_EQ(snapshot.stream_first_sequence(StreamKind::Run, run), 5u);
        EXPECT_EQ(snapshot.stream_first_sequence(StreamKind::Lineage, lineage), 3u);
        EXPECT_EQ(snapshot.stream_first_sequence(StreamKind::Relation, relation.ordinal), 4u);
    }

    // Dense continuations keeping from_v2=true advance head_sequence while keeping first_sequence fixed.
    {
        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Run, run, 6}, fake_segment("run-6", 1));
        RunRef run_ref = make_run_ref(6, 2, "run-head-6");
        run_ref.from_v2 = true;
        stage.move_run_ref(run, tuple_of(*layout.run_ref(run)), run_ref);

        stage.append_segment(SegmentKey{StreamKind::Lineage, lineage, 4}, fake_segment("lin-4", 1));
        LineageRef lin_ref;
        lin_ref.sequence = 4;
        lin_ref.head_id  = "lin-head-4";
        lin_ref.from_v2  = true;
        stage.move_lineage_ref(lineage, tuple_of(*layout.lineage_ref(lineage)), lin_ref);

        stage.append_segment(SegmentKey{StreamKind::Relation, relation.ordinal, 5}, fake_segment("rel-5", 1));
        RelationRef rel_ref;
        rel_ref.sequence = 5;
        rel_ref.head_id  = "rel-head-5";
        rel_ref.from_v2  = true;
        stage.move_relation_ref(relation, tuple_of(*layout.relation_ref(relation)), rel_ref);

        ASSERT_TRUE(stage.check().ok());
        ASSERT_TRUE(stage.commit());
    }
    EXPECT_EQ(layout.first_sequence(StreamKind::Run, run), std::optional<std::uint64_t>(5u));
    EXPECT_EQ(layout.head_sequence(StreamKind::Run, run), std::optional<std::uint64_t>(6u));

    // CAS immutability of from_v2 (both true->false on seeded and false->true on unseeded) and initial sequence rules.
    {
        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Run, run, 7}, fake_segment("run-7", 2));
        stage.move_run_ref(run, tuple_of(*layout.run_ref(run)), make_run_ref(7, 2, "run-head-7"));
        (void)expect_refused(layout, stage, VerdictKind::BadRefColumns);
    }
    {
        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Lineage, lineage, 5}, fake_segment("lin-5", 2));
        LineageRef bad;
        bad.sequence = 5;
        bad.head_id  = "lin-head-5";
        bad.from_v2  = false;
        stage.move_lineage_ref(lineage, tuple_of(*layout.lineage_ref(lineage)), bad);
        (void)expect_refused(layout, stage, VerdictKind::BadRefColumns);
    }
    {
        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Relation, relation.ordinal, 6}, fake_segment("rel-6", 2));
        RelationRef bad;
        bad.sequence = 6;
        bad.head_id  = "rel-head-6";
        bad.from_v2  = false;
        stage.move_relation_ref(relation, tuple_of(*layout.relation_ref(relation)), bad);
        (void)expect_refused(layout, stage, VerdictKind::BadRefColumns);
    }
    {
        Parts unseeded;
        unseeded.owner_scope = "owner-unseeded";
        unseeded.run_id      = "run-unseeded";
        unseeded.lineage_id  = "lin-unseeded";
        unseeded             = commit_publication(layout, unseeded);

        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Run, unseeded.run, 2}, fake_segment("u-2", 1));
        RunRef flip = make_run_ref(2, 1, "u-head-2");
        flip.from_v2 = true;
        stage.move_run_ref(unseeded.run, tuple_of(*layout.run_ref(unseeded.run)), flip);
        (void)expect_refused(layout, stage, VerdictKind::BadRefColumns);
    }
    {
        Stage      stage  = layout.begin_stage();
        const auto bad_run = stage.run_ordinal(owner, "bad-seed-seq1");
        stage.append_segment(SegmentKey{StreamKind::Run, bad_run, 1}, fake_segment("bad-1"));
        RunRef bad = make_run_ref(1, 1, "bad-head-1");
        bad.from_v2 = true;
        stage.move_run_ref(bad_run, std::nullopt, bad);
        (void)expect_refused(layout, stage, VerdictKind::BadRefColumns);
    }
    {
        Stage stage = layout.begin_stage();
        stage.append_segment(SegmentKey{StreamKind::Run, run, 8}, fake_segment("run-8"));
        RunRef gap = make_run_ref(8, 2, "run-head-8");
        gap.from_v2 = true;
        stage.move_run_ref(run, tuple_of(*layout.run_ref(run)), gap);
        (void)expect_refused(layout, stage, VerdictKind::NotDense);
    }
}

TEST(MemoryV3Layout, ReservedCoreThreadAndUnknownStreamKindsAreRefusedFailClosed) {
    const auto* core_thread = find_stream_kind(StreamKind::CoreThread);
    ASSERT_NE(core_thread, nullptr);
    EXPECT_EQ(core_thread->code, 4u);
    EXPECT_EQ(find_stream_kind_code(99), nullptr);

    MemoryV3Layout layout(LayoutOptions{4});
    for (const StreamKind bad_kind : {StreamKind::CoreThread, static_cast<StreamKind>(99)}) {
        Stage stage = layout.begin_stage();
        EXPECT_THROW(stage.append_segment(SegmentKey{bad_kind, 1, 1}, fake_segment("bad")), std::invalid_argument);
        EXPECT_THROW((void)layout.head(bad_kind, 1), std::invalid_argument);
        EXPECT_THROW((void)layout.head_sequence(bad_kind, 1), std::invalid_argument);
        EXPECT_THROW((void)layout.first_sequence(bad_kind, 1), std::invalid_argument);
    }
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

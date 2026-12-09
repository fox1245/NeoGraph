// The cost structure of one step of the engine on the in-memory checkpoint store.
//
// A step of a chain of one-node steps commits one checkpoint and clears the parent's pending writes. The cost that is
// pinned here is the number of heap allocations a step makes (counted through the replaced global allocation
// functions), never a duration: a copy of the step's checkpoint handed to the store, or a lookup that builds a
// string, shows up as an allocation per step long before it shows up in a timing.

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/registry.h>
#include <neograph/graph/types.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <utility>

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

using namespace neograph;
using namespace neograph::graph;

namespace {

class CountedRegion {
public:
    CountedRegion() {
        g_allocations.store(0);
        g_counting.store(true);
    }
    ~CountedRegion() { g_counting.store(false); }
    CountedRegion(const CountedRegion&)            = delete;
    CountedRegion& operator=(const CountedRegion&) = delete;
    [[nodiscard]] std::uint64_t allocations() const { return g_allocations.load(); }
};

// Adds one to the channel `counter`; a step does nothing else.
class AddOneNode final : public GraphNode {
public:
    explicit AddOneNode(std::string name) : name_(std::move(name)) {}
    asio::awaitable<NodeOutput> run(NodeInput in) override {
        const long long count = in.state.get("counter").get<long long>();
        NodeOutput out;
        out.writes.push_back(ChannelWrite{"counter", json(count + 1)});
        co_return out;
    }
    std::string get_name() const override { return name_; }

private:
    std::string name_;
};

std::unique_ptr<GraphEngine> make_chain_engine(std::size_t steps, std::shared_ptr<CheckpointStore> store) {
    GraphRegistry registry(GraphRegistry::Fallback::BuiltinsOnly);
    registry.register_type(
        "step_hot_path.add_one",
        [](const std::string& name, const json&, const NodeContext&) { return std::make_unique<AddOneNode>(name); },
        json{{"type", "object"}});
    json nodes = json::object();
    json edges = json::array();
    for (std::size_t i = 0; i < steps; ++i) nodes["n" + std::to_string(i)] = json{{"type", "step_hot_path.add_one"}};
    edges.push_back(json{{"from", "__start__"}, {"to", "n0"}});
    for (std::size_t i = 0; i + 1 < steps; ++i)
        edges.push_back(json{{"from", "n" + std::to_string(i)}, {"to", "n" + std::to_string(i + 1)}});
    edges.push_back(json{{"from", "n" + std::to_string(steps - 1)}, {"to", "__end__"}});
    const json definition = {
        {"schema_version", 1},
        {"name", "step_hot_path_chain"},
        {"channels", json{{"counter", json{{"reducer", "overwrite"}}}}},
        {"nodes", std::move(nodes)},
        {"edges", std::move(edges)},
    };
    EngineConfig config;
    config.checkpoint_store = std::move(store);
    config.stderr_notices   = false;
    return GraphEngine::build(definition, std::move(config), EngineResources{{}, registry.snapshot()});
}

RunResult run_chain(GraphEngine& engine, std::size_t steps) {
    RunConfig cfg;
    cfg.thread_id = "hot-path";
    cfg.max_steps = static_cast<int>(steps) + 10;
    cfg.input     = json{{"counter", 0}};
    return engine.run(cfg);
}

// The allocations of one run of a chain of `steps` steps on a fresh engine and a fresh store. A run on an engine
// of the same shape comes first, so that what a first run builds once per process is not counted.
std::uint64_t allocations_of_chain_run(std::size_t steps, const std::function<std::shared_ptr<CheckpointStore>()>& make_store) {
    {
        auto warm = make_chain_engine(steps, make_store());
        (void)run_chain(*warm, steps);
    }
    auto engine = make_chain_engine(steps, make_store());
    RunResult result;
    std::uint64_t allocations = 0;
    {
        CountedRegion region;
        result = run_chain(*engine, steps);
        allocations = region.allocations();
    }
    EXPECT_FALSE(result.interrupted);
    EXPECT_EQ(result.output.at("channels").at("counter").at("value").get<long long>(), static_cast<long long>(steps));
    return allocations;
}

// Allocations per step: two chains of different length, the difference per extra step. What a run costs once
// (the first checkpoint, the result) cancels.
double allocations_per_step(const std::function<std::shared_ptr<CheckpointStore>()>& make_store) {
    constexpr std::size_t short_chain = 16;
    constexpr std::size_t long_chain  = 48;
    const auto            few         = allocations_of_chain_run(short_chain, make_store);
    const auto            many        = allocations_of_chain_run(long_chain, make_store);
    EXPECT_GE(many, few);
    return static_cast<double>(many - few) / static_cast<double>(long_chain - short_chain);
}

}  // namespace

// The in-memory store's step costs what it cost before a step was committed as one unit: the checkpoint is built
// once and handed to the store, with no second copy of it and no copy of the parent's id. The figure is the
// count per step measured on the step before the commit change, with libstdc++ (the figures differ with another
// standard library's string and container sizes, so it is only pinned there).
TEST(StepHotPath, AStepOnTheInMemoryStoreMakesNoMoreAllocationsThanBeforeTheStepCommit) {
#if defined(__GLIBCXX__)
    constexpr double kAllocationsPerStep = 32.5;
    const double     per_step = allocations_per_step([] { return std::make_shared<InMemoryCheckpointStore>(); });
    EXPECT_LE(per_step, kAllocationsPerStep) << "allocations per step: " << per_step;
#else
    GTEST_SKIP() << "the allocation count per step is pinned for libstdc++ only";
#endif
}

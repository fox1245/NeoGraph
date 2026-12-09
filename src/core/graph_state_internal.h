#pragma once

// Internal; not installed. Direct GraphState access helpers used by
// CheckpointCoordinator and NodeExecutor ([8.O-K1], [8.O-C6]).

#include <neograph/api.h>
#include <neograph/graph/state.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace neograph::graph::detail {

struct DurableChannelRevision {
    std::string   name;
    std::uint64_t version  = 0;
    std::uint64_t revision = 0;
};

// Sorted ascending by channel name; avoids per-channel map node allocations on hot
// single/small-channel runs, and only constructs inline elements that are populated.
class DurableChannelRevisions {
public:
    static constexpr std::size_t kInlineCap = 8;

    DurableChannelRevisions() noexcept = default;
    ~DurableChannelRevisions() noexcept { clear(); }

    DurableChannelRevisions(const DurableChannelRevisions& other) {
        try {
            for (std::size_t i = 0; i < other.inline_count_; ++i) {
                std::construct_at(raw_slot_ptr(i), *other.slot_ptr(i));
                ++inline_count_;
            }
            overflow_ = other.overflow_;
        } catch (...) {
            clear();
            throw;
        }
    }

    DurableChannelRevisions& operator=(const DurableChannelRevisions& other) {
        if (this == &other) return *this;
        DurableChannelRevisions copy(other);
        *this = std::move(copy);
        return *this;
    }

    DurableChannelRevisions(DurableChannelRevisions&& other) noexcept {
        for (std::size_t i = 0; i < other.inline_count_; ++i) {
            std::construct_at(raw_slot_ptr(i), std::move(*other.slot_ptr(i)));
            ++inline_count_;
        }
        overflow_ = std::move(other.overflow_);
        other.clear();
    }

    DurableChannelRevisions& operator=(DurableChannelRevisions&& other) noexcept {
        if (this == &other) return *this;
        clear();
        for (std::size_t i = 0; i < other.inline_count_; ++i) {
            std::construct_at(raw_slot_ptr(i), std::move(*other.slot_ptr(i)));
            ++inline_count_;
        }
        overflow_ = std::move(other.overflow_);
        other.clear();
        return *this;
    }

    void clear() noexcept {
        while (inline_count_ > 0) {
            --inline_count_;
            std::destroy_at(slot_ptr(inline_count_));
        }
        overflow_.clear();
    }
    [[nodiscard]] bool empty() const noexcept {
        return inline_count_ == 0 && overflow_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return inline_count_ + overflow_.size();
    }
    [[nodiscard]] const DurableChannelRevision& operator[](std::size_t i) const noexcept {
        return i < inline_count_ ? *slot_ptr(i) : overflow_[i - inline_count_];
    }
    void push_back(std::string name, std::uint64_t version, std::uint64_t revision) {
        if (inline_count_ < kInlineCap) {
            std::construct_at(raw_slot_ptr(inline_count_),
                              DurableChannelRevision{std::move(name), version, revision});
            ++inline_count_;
        } else {
            overflow_.push_back(DurableChannelRevision{std::move(name), version, revision});
        }
    }

private:
    [[nodiscard]] DurableChannelRevision* raw_slot_ptr(std::size_t i) noexcept {
        return reinterpret_cast<DurableChannelRevision*>(inline_storage_ + i * sizeof(DurableChannelRevision));
    }
    [[nodiscard]] const DurableChannelRevision* raw_slot_ptr(std::size_t i) const noexcept {
        return reinterpret_cast<const DurableChannelRevision*>(inline_storage_ + i * sizeof(DurableChannelRevision));
    }
    [[nodiscard]] DurableChannelRevision* slot_ptr(std::size_t i) noexcept {
        return std::launder(raw_slot_ptr(i));
    }
    [[nodiscard]] const DurableChannelRevision* slot_ptr(std::size_t i) const noexcept {
        return std::launder(raw_slot_ptr(i));
    }

    alignas(DurableChannelRevision) std::byte inline_storage_[kInlineCap * sizeof(DurableChannelRevision)];
    std::size_t                         inline_count_ = 0;
    std::vector<DurableChannelRevision> overflow_;
};

struct NEOGRAPH_API GraphStateInternalAccess {
    struct ResolvedChannelSpec {
        std::string            name;
        ReducerType            type = ReducerType::OVERWRITE;
        ReducerFn              reducer;
        ChannelLifecyclePolicy lifecycle;
        json                   initial_value;
    };

    static json prepare_initial_value(const json& value, const ChannelLifecyclePolicy& lifecycle);

    static void init_channels_resolved(
        GraphState& state,
        const std::vector<ResolvedChannelSpec>& specs);

    static void clone_runtime_from(GraphState& dst, const GraphState& src);

    static void apply_input_known(GraphState& state, const json& input);

    static void capture_checkpoint_snapshot(
        const GraphState& state,
        bool native_custody,
        json& out_channel_values,
        std::shared_ptr<const NativeGraphCheckpoint>& out_native_history,
        std::uint64_t& out_state_id,
        DurableChannelRevisions& out_durable_revisions);

    static void capture_restored_revisions(
        const GraphState& state,
        const json& restored_channel_values,
        std::uint64_t& out_state_id,
        DurableChannelRevisions& out_durable_revisions);
};

}  // namespace neograph::graph::detail

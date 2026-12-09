#pragma once

// Internal; not installed. Coordinator-side parent lineage tracking between
// GraphEngine resume/multi-turn restore and CheckpointCoordinator ([8.O-K1]).

#include <neograph/api.h>
#include <neograph/graph/coordinator.h>

#include <cstdint>
#include <string>

namespace neograph::graph::detail {

struct NEOGRAPH_API CoordinatorDeltaAccess {
    static std::uint64_t last_loaded_token(
        const CheckpointCoordinator& coordinator,
        const std::string& checkpoint_id) noexcept;

    static void note_restored_checkpoint(
        const CheckpointCoordinator& coordinator,
        const GraphState& state,
        const std::string& checkpoint_id,
        std::uint64_t token,
        const json& restored_channel_values);
};

}  // namespace neograph::graph::detail

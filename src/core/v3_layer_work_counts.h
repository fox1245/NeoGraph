#pragma once

#include <neograph/api.h>

#include <cstdint>

namespace neograph::detail {

struct V3LayerWorkCountsSnapshot {
    std::uint64_t json_deep_copies        = 0;
    std::uint64_t strict_tree_validations = 0;
    std::uint64_t member_lookups          = 0;
};

NEOGRAPH_API void                      enter_v3_layer_work_scope() noexcept;
NEOGRAPH_API void                      leave_v3_layer_work_scope() noexcept;
NEOGRAPH_API void                      note_v3_json_deep_copy() noexcept;
NEOGRAPH_API void                      note_v3_strict_tree_validation() noexcept;
NEOGRAPH_API void                      note_v3_member_lookup() noexcept;
NEOGRAPH_API V3LayerWorkCountsSnapshot v3_layer_work_counts() noexcept;
NEOGRAPH_API void                      reset_v3_layer_work_counts() noexcept;

class V3LayerWorkScope {
public:
    V3LayerWorkScope() noexcept { enter_v3_layer_work_scope(); }
    ~V3LayerWorkScope() { leave_v3_layer_work_scope(); }
    V3LayerWorkScope(const V3LayerWorkScope&)            = delete;
    V3LayerWorkScope& operator=(const V3LayerWorkScope&) = delete;
};

}  // namespace neograph::detail

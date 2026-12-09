#pragma once

#include <neograph/graph/types.h>

namespace neograph::graph::detail {

/** Built-in overwrite reducer stored by address so GraphState can inspect identity. */
inline json builtin_reducer_overwrite(const json& /*current*/, const json& incoming) {
    return incoming;
}

/** Built-in append reducer stored by address so GraphState can skip redundant O(H) prefix checks. */
inline json builtin_reducer_append(const json& current, const json& incoming) {
    json result = current.is_array() ? current : json::array();
    if (incoming.is_array()) {
        for (const auto& item : incoming)
            result.push_back(item);
    } else {
        result.push_back(incoming);
    }
    return result;
}

/** Returns true iff `fn` wraps the canonical built-in append function pointer. */
inline bool is_builtin_append_reducer(const ReducerFn& fn) noexcept {
    using FnPtr = json (*)(const json&, const json&);
    const auto* target = fn.target<FnPtr>();
    return target != nullptr && *target == &builtin_reducer_append;
}

}  // namespace neograph::graph::detail

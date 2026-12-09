#pragma once

#include <runtime/client.h>

#include <type_traits>
#include <variant>
#include <vector>

namespace neograph::graph::detail {

template <class>
inline constexpr bool kAlwaysFalse = false;

inline bool tool_result_part_is_strictly_portable(const sp::ToolResult& result) noexcept {
    for (const auto& part : result.content_parts) {
        const bool ok = std::visit(
            [](const auto& item) -> bool {
                using T = std::decay_t<decltype(item)>;
                if constexpr (std::is_same_v<T, sp::Text> || std::is_same_v<T, sp::Media>) {
                    return true;
                } else if constexpr (std::is_same_v<T, sp::Opaque>) {
                    return false;
                } else {
                    static_assert(kAlwaysFalse<T>, "Unhandled sp::ToolResult content_parts variant alternative");
                }
            },
            part);
        if (!ok) return false;
    }
    return true;
}

inline bool part_is_strictly_portable(const sp::Part& part) noexcept {
    return std::visit(
        [](const auto& item) -> bool {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, sp::Text> || std::is_same_v<T, sp::Refusal> ||
                          std::is_same_v<T, sp::Media>) {
                return true;
            } else if constexpr (std::is_same_v<T, sp::Thinking>) {
                return !item.signature.has_value();
            } else if constexpr (std::is_same_v<T, sp::ToolCall> ||
                                 std::is_same_v<T, sp::InvalidToolCall>) {
                return item.kind == sp::ToolCallKind::ClientExecuted && item.wire_type.empty() &&
                       !item.wire_metadata;
            } else if constexpr (std::is_same_v<T, sp::ToolResult>) {
                return tool_result_part_is_strictly_portable(item);
            } else if constexpr (std::is_same_v<T, sp::RedactedThinking> ||
                                 std::is_same_v<T, sp::ServerToolResult> ||
                                 std::is_same_v<T, sp::Reasoning> ||
                                 std::is_same_v<T, sp::Opaque> ||
                                 std::is_same_v<T, sp::Thought>) {
                return false;
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled sp::Part variant alternative");
            }
        },
        part);
}

inline bool message_is_strictly_portable(const sp::Message& message) noexcept {
    if (message.wire_output) return false;
    for (const auto& part : message.parts) {
        if (!part_is_strictly_portable(part)) return false;
    }
    return true;
}

/// Clears `message.native` ONLY when the message is strictly portable; leaves
/// non-portable messages' native seals intact so durable encoders fail closed.
inline bool strip_portable_native_state(sp::Message& message) {
    if (!message.native || !message_is_strictly_portable(message)) return false;
    message.native.reset();
    return true;
}

inline bool strip_portable_native_state(std::vector<sp::Message>& messages) {
    bool stripped = false;
    for (auto& message : messages) {
        if (strip_portable_native_state(message)) stripped = true;
    }
    return stripped;
}

inline sp::Outcome strip_portable_native_state(sp::Outcome outcome, bool& stripped) {
    std::visit(
        [&stripped](auto& item) {
            using Item = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<Item, sp::Completion>) {
                if (strip_portable_native_state(item.messages)) stripped = true;
            } else if constexpr (std::is_same_v<Item, sp::Failure>) {
                if (strip_portable_native_state(item.partial.messages)) stripped = true;
            } else {
                static_assert(kAlwaysFalse<Item>, "Unhandled sp::Outcome variant alternative");
            }
        },
        outcome);
    return outcome;
}

}  // namespace neograph::graph::detail

// The shape of a JSON value as the canonical JSON differential tests compare it: the value kind (including bool and
// number sign/float distinctions), string bytes, number bits, sizes and the stored member order, and for an owned
// copy whether it has a document of its own with the copy as its root.
#pragma once

#include "../src/core/json_tree.h"

#include <neograph/json.h>

#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace neograph_canonical_json_shape {

using neograph::json;
using neograph::detail::JsonNode;
using neograph::detail::JsonTree;

inline void append_word(std::string& out, std::uint64_t word) {
    for (int byte = 0; byte < 8; ++byte) out.push_back(static_cast<char>((word >> (8 * byte)) & 0xffu));
}

inline void append_text(std::string& out, char tag, std::string_view text) {
    out.push_back(tag);
    append_word(out, text.size());
    out.append(text);
}

// Everything the canonical bytes, a dump and the json accessors of a value can depend on: the kind, string bytes,
// number bits, sizes and the stored member order.
template <class Node>
inline void append_shape(std::string& out, Node value) {
    if (!value.is_valid()) {
        out.push_back('-');
        return;
    }
    switch (value.kind()) {
        case Node::Kind::Null:
            out.push_back('N');
            return;
        case Node::Kind::Bool:
            out.push_back(value.as_bool() ? 'T' : 'F');
            return;
        case Node::Kind::Unsigned:
            out.push_back('U');
            append_word(out, value.as_unsigned());
            return;
        case Node::Kind::Signed:
            out.push_back('S');
            append_word(out, static_cast<std::uint64_t>(value.as_signed()));
            return;
        case Node::Kind::Real: {
            out.push_back('R');
            const double  real = value.as_real();
            std::uint64_t bits = 0;
            std::memcpy(&bits, &real, sizeof(bits));
            append_word(out, bits);
            return;
        }
        case Node::Kind::String:
            append_text(out, 's', value.as_string());
            return;
        case Node::Kind::RawText:
            append_text(out, 'r', value.as_raw());
            return;
        case Node::Kind::Array:
            out.push_back('A');
            append_word(out, value.size());
            for (const auto item : value.elements()) append_shape(out, item);
            return;
        case Node::Kind::Object:
            out.push_back('O');
            append_word(out, value.size());
            for (const auto member : value.members()) {
                append_text(out, 's', member.name());
                append_shape(out, member.value());
            }
            return;
    }
}

template <class Node>
inline std::string shape(Node value) {
    std::string out;
    append_shape(out, value);
    return out;
}

inline std::string shape(const json& value) {
    return shape(JsonTree::root(value));
}

// The owned copy's shape, and whether it lives in a document of its own with the copy as its root.
inline std::string owned_shape(const json& source, const json& copy) {
    std::string    out;
    const JsonNode copy_root = JsonTree::root(copy);
    out.push_back(copy_root.is_valid() && !JsonTree::same_document(copy, source) ? 'O' : 'S');
    out.push_back(copy_root.is_valid() && JsonTree::holds_document_root(copy) ? 'R' : 'V');
    append_shape(out, copy_root);
    return out;
}

}  // namespace neograph_canonical_json_shape

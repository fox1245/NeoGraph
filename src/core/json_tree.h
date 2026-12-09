// Internal: typed, read-only and controlled tree access to neograph::json values.
//
// Keeps backend headers out of core and downstream translation units: canonical
// serialization, strict validation, graph state snapshots, and record encoding
// read and manipulate neojson trees strictly through JsonNode, JsonTree, and
// JsonBuilder.
#pragma once

#include <neograph/api.h>
#include <neograph/json.h>

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace neograph::detail {

struct CanonicalJsonWorkCounts;
class JsonBuilder;
struct JsonImmDoc;
struct JsonMutBox;

struct ImmutableNodeIdentity {
    std::uint64_t imm_id   = 0;
    const void*   node_ptr = nullptr;
    explicit operator bool() const noexcept { return imm_id != 0 && node_ptr != nullptr; }
    auto operator<=>(const ImmutableNodeIdentity&) const = default;
};

struct CanonicalMeasureResult {
    std::size_t charged     = 0;
    std::size_t written     = 0;
    std::size_t deepest     = 0;
    bool        has_part    = false;
    std::size_t part_charge = 0;
};

// One value, read only. A node without a value (the value of a handle that holds none) reads as null.
class NEOGRAPH_API JsonNode {
public:
    enum class Kind { Null, Bool, Unsigned, Signed, Real, String, RawText, Array, Object };

    constexpr JsonNode() noexcept = default;
    explicit constexpr JsonNode(const void* raw, const JsonMutBox* box = nullptr,
                                bool all_native = false, const JsonImmDoc* owner_imm = nullptr) noexcept
        : raw_(raw), box_(box), all_native_(all_native), owner_imm_(owner_imm) {}

    bool     is_valid() const noexcept { return raw_ != nullptr; }
    explicit operator bool() const noexcept { return is_valid(); }

    Kind     kind() const noexcept;
    bool     is_null() const noexcept { return !raw_ || kind() == Kind::Null; }
    bool     is_bool() const noexcept { return kind() == Kind::Bool; }
    bool     is_number() const noexcept {
        const Kind k = kind();
        return k == Kind::Unsigned || k == Kind::Signed || k == Kind::Real;
    }
    bool     is_unsigned() const noexcept { return kind() == Kind::Unsigned; }
    bool     is_signed() const noexcept { return kind() == Kind::Signed; }
    bool     is_real() const noexcept { return kind() == Kind::Real; }
    bool     is_string() const noexcept { return kind() == Kind::String; }
    bool     is_raw() const noexcept { return kind() == Kind::RawText; }
    bool     is_array() const noexcept { return kind() == Kind::Array; }
    bool     is_object() const noexcept { return kind() == Kind::Object; }
    bool     is_container() const noexcept {
        const Kind k = kind();
        return k == Kind::Array || k == Kind::Object;
    }

    // Each read below is defined for a node of its kind.
    bool             as_bool() const noexcept;
    std::uint64_t    as_unsigned() const noexcept;
    std::int64_t     as_signed() const noexcept;
    double           as_real() const noexcept;
    std::string_view as_string() const noexcept;
    std::string_view as_raw() const noexcept;
    // Looks up member `key` when the node is an object; returns an invalid node otherwise.
    JsonNode         member(std::string_view key) const noexcept;
    // The elements of an array, the members of an object, the bytes of a string; 0 for any other kind.
    std::size_t      size() const noexcept;

    // Whether two nodes are the same value of the same tree (not whether their contents are equal).
    const void* identity() const noexcept { return raw_; }
    // Monotonic immutable-document identity + node pointer when this node resolves into a proven-immutable JsonImmDoc.
    ImmutableNodeIdentity immutable_identity() const noexcept;

    struct End {};

    // Trivially copyable cursors for iterative walks across arrays and objects.
    class NEOGRAPH_API ArrayCursor {
    public:
        ArrayCursor() noexcept = default;
        explicit ArrayCursor(JsonNode array) noexcept;
        JsonNode next() noexcept;

    private:
        friend class JsonNode;
        const void*       container_;
        const JsonMutBox* box_;
        const JsonImmDoc* owner_imm_;
        std::uint64_t     iter_state_[2];
        std::size_t       remaining_;
        bool              native_mode_;
    };

    class NEOGRAPH_API ObjectCursor {
    public:
        ObjectCursor() noexcept = default;
        explicit ObjectCursor(JsonNode object) noexcept;
        bool next(std::string_view& key_out, JsonNode& value_out) noexcept;

    private:
        friend class JsonNode;
        const void*       container_;
        const JsonMutBox* box_;
        const JsonImmDoc* owner_imm_;
        std::uint64_t     iter_state_[2];
        std::size_t       remaining_;
        bool              native_mode_;
    };

    // One member of an object: its name and its value.
    class Member;
    class ElementIterator;
    class MemberIterator;

    template <class Iterator>
    class Range {
    public:
        explicit Range(const JsonNode& container) noexcept : container_(&container) {}
        Iterator begin() const noexcept { return Iterator(*container_); }
        End      end() const noexcept { return {}; }

    private:
        const JsonNode* container_;
    };

    // In stored order; empty for a node of another kind.
    inline Range<ElementIterator> elements() const noexcept;
    inline Range<MemberIterator>  members() const noexcept;

private:
    friend class JsonBuilder;
    friend struct JsonAccess;
    friend struct JsonTree;
    const void*       raw_        = nullptr;
    const JsonMutBox* box_        = nullptr;
    bool              all_native_ = false;
    const JsonImmDoc* owner_imm_  = nullptr;
};

class JsonNode::Member {
public:
    constexpr Member() noexcept = default;
    constexpr Member(std::string_view name, JsonNode value) noexcept
        : name_(name), value_(value) {}
    std::string_view name() const noexcept { return name_; }
    JsonNode         value() const noexcept { return value_; }

private:
    std::string_view name_;
    JsonNode         value_;
};

class JsonNode::ElementIterator {
public:
    explicit ElementIterator(JsonNode array) noexcept : cursor_(array), current_(cursor_.next()) {}
    JsonNode         operator*() const noexcept { return current_; }
    ElementIterator& operator++() noexcept {
        current_ = cursor_.next();
        return *this;
    }
    bool operator!=(End) const noexcept { return current_.is_valid(); }

private:
    ArrayCursor cursor_;
    JsonNode    current_;
};

class JsonNode::MemberIterator {
public:
    explicit MemberIterator(JsonNode object) noexcept : cursor_(object) {
        at_end_ = !cursor_.next(key_, val_);
    }
    Member          operator*() const noexcept { return Member(key_, val_); }
    MemberIterator& operator++() noexcept {
        at_end_ = !cursor_.next(key_, val_);
        return *this;
    }
    bool operator!=(End) const noexcept { return !at_end_; }

private:
    ObjectCursor     cursor_;
    std::string_view key_;
    JsonNode         val_;
    bool             at_end_ = true;
};

inline JsonNode::Range<JsonNode::ElementIterator> JsonNode::elements() const noexcept {
    return Range<ElementIterator>(*this);
}

inline JsonNode::Range<JsonNode::MemberIterator> JsonNode::members() const noexcept {
    return Range<MemberIterator>(*this);
}

// What the readers above see of a json handle, and what they ask of its tree.
struct NEOGRAPH_API JsonTree {
    // The value a handle holds (read-only view).
    static JsonNode root(const json& value) noexcept;
    // Ensures `value` and any nested containers under it are privately owned (not shared lazy/COW) before mutation.
    static JsonNode mutable_root(json& value);
    // Whether both handles originate from the same document or mutation box.
    static bool     same_document(const json& left, const json& right) noexcept;
    // Whether both handles are un-aliased roots backed by the exact same immutable document.
    static bool     same_immutable_root(const json& left, const json& right) noexcept;
    // Whether the handle holds the root of its own value (so keeping it aliases no parent container).
    static bool     holds_document_root(const json& value) noexcept;
    // Whether both handles hold a value and the values are equal (objects compared by member lookup, int != float).
    static bool     equal(const json& left, const json& right) noexcept;

    // Backing storage estimate in bytes (0 when empty/uninitialized).
    static constexpr std::size_t kNodeStorageBytes = 16;
    static std::size_t           allocated_bytes(const json& value) noexcept;
    // Subview / COW handle sharing `owner`'s box when present, pointing at `value`.
    static json                  view(const json& owner, JsonNode value);
    // Standalone COW/independent handle holding `value`, never aliasing `owner`'s mutable box.
    static json                  detached_view(const json& owner, JsonNode value);
    // Converts a uniquely-owned or immutable-backed container handle to a standalone immutable doc in place (O(1) when already unique/imm).
    static void                  freeze_immutable(json& value);
    // Appends `incoming` (each element if array, else `incoming` itself) onto `target` in place, resetting non-array
    // targets to [] and preserving 2x amortized geometric growth.
    static void                  append_array_in_place(json& target, const json& incoming);
    // Allocates temporary/tree nodes attached to `owner`'s mutation box.
    static JsonNode              make_null(json& owner);
    static JsonNode              make_bool(json& owner, bool value);
    static JsonNode              make_uint(json& owner, std::uint64_t value);
    static JsonNode              make_sint(json& owner, std::int64_t value);
    static JsonNode              make_real(json& owner, double value);
    static JsonNode              make_string(json& owner, std::string_view value);
    static JsonNode              make_cstring(json& owner, const char* value);
    static JsonNode              make_raw(json& owner, std::string_view value);
    static JsonNode              make_array(json& owner);
    static JsonNode              make_object(json& owner);
    static void                  arr_append(JsonNode array, JsonNode item);
    // Adds a member to `object` inside `owner`'s box.
    static void                  obj_add(json& owner, JsonNode object, std::string_view key, JsonNode value);
    // Replaces a present member in `object` or appends it inside `owner`'s box.
    static void                  put_member(json& owner, JsonNode object, std::string_view key, JsonNode value);
    static void                  put_string(json& owner, JsonNode object, std::string_view key, std::string_view value);
    static bool                  erase_member(JsonNode object, std::string_view key) noexcept;
    // Inserts `value` under `key` into `object` (an unshared mutable object).
    static void                  append_member(json& object, std::string_view key, const json& value);
    static void                  set_string_ref(JsonNode node, std::string_view value) noexcept;

    // Parses `text` as json::parse(text, max_depth) does, rejecting UTF-8 BOMs and (when `check_duplicates` is true)
    // checking every object member name in exact left-to-right document order before deduplicating containers.
    static json                  parse_checked(std::string_view text, std::size_t max_depth,
                                               bool check_duplicates = true,
                                               void (*on_unsorted_object)() noexcept = nullptr);

    // Direct backend-native canonical JSON helpers (isolating neojson types inside json.cpp).
    static CanonicalMeasureResult measure_canonical(const json& value, std::size_t max_depth,
                                                    std::size_t max_bytes, bool compute_written,
                                                    const void* watch_part,
                                                    CanonicalJsonWorkCounts* counts);
    static void                   append_canonical(std::string& out, const json& value,
                                                   CanonicalJsonWorkCounts* counts);
    static std::size_t            append_canonical_string(std::string& out, std::string_view value,
                                                          std::size_t current_charge, std::size_t max_bytes,
                                                          CanonicalJsonWorkCounts* counts);
    static void                   validate_strict_unique_keys(const json& value,
                                                              CanonicalJsonWorkCounts* counts);
    static json                   clone_owned_root(const json& value);
};

}  // namespace neograph::detail

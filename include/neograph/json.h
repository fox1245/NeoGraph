/**
 * @file json.h
 * @brief Value-semantic JSON handle with lazy copy-on-write storage.
 *
 * Preserves NeoGraph's public nlohmann-compatible surface without exposing any
 * parser or backend header in the public API:
 *
 *   - Type queries: is_null / is_bool / is_number / is_string / is_array / is_object
 *   - Factories: json::object(), json::array(), json::parse(), initializer-list ctor
 *   - Access: operator[], at(), value(), get<T>(), contains(), size(), empty()
 *   - Mutation: operator[] assignment, push_back(), erase()
 *   - Iteration: range-based for, find(), items() (for structured bindings)
 *   - Serialization: dump()
 *   - ADL helpers: to_json / from_json
 *
 * Copy construction yields an independent copy (backed by copy-on-write for
 * parsed values). Non-const operator[]/at()/front()/back() return reference
 * handles that write through to the owning document; const accessors return
 * independent read views.
 */
#pragma once

#include <neograph/api.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <map>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph {

namespace detail {
class JsonBuilder;
struct JsonImmDoc;
class JsonNode;
struct JsonAccess;
struct JsonMutBox;
struct JsonMutPath;
struct JsonTree;
}  // namespace detail

class NEOGRAPH_API json {
public:
    // ----- Exceptions -----
#if !defined(NEOGRAPH_STATIC_BUILD) && !defined(_WIN32) && !defined(__CYGWIN__) && defined(__GNUC__) && __GNUC__ >= 4
#define NEOGRAPH_JSON_EXC_API __attribute__((visibility("default")))
#else
#define NEOGRAPH_JSON_EXC_API
#endif
    class NEOGRAPH_JSON_EXC_API exception : public std::runtime_error {
    public:
        using std::runtime_error::runtime_error;
    };
    class NEOGRAPH_JSON_EXC_API parse_error : public exception {
    public:
        using exception::exception;
    };
    class NEOGRAPH_JSON_EXC_API type_error : public exception {
    public:
        using exception::exception;
    };
    class NEOGRAPH_JSON_EXC_API out_of_range : public exception {
    public:
        using exception::exception;
    };
#undef NEOGRAPH_JSON_EXC_API

    // ----- Construction -----
    json();                                      // null
    json(std::nullptr_t);
    json(bool b);
    json(int i);
    json(unsigned i);
    json(long i);
    json(unsigned long i);
    json(long long i);
    json(unsigned long long i);
    json(double d);
    json(float f);
    json(const char* s);
    json(const std::string& s);
    json(std::string_view s);
    json(const std::vector<std::string>& v);

    json(std::initializer_list<json> il);

    // ----- Copy / move -----
    json(const json& other);
    json(json&& other) noexcept;
    json& operator=(const json& other) &;
    json& operator=(json&& other) & noexcept;

    // rvalue assignment: write-through to parent if this handle came from operator[]
    json& operator=(const json& other) &&;
    json& operator=(json&& other) && noexcept;

    ~json();

    // ----- Factories -----
    static json object();
    static json array();
    static json array(std::initializer_list<json> il);

    // parse() refuses text that nests arrays and objects deeper than this.
    // Copying and comparing a value recurse once per level, as do some of
    // NeoGraph's own walks over values. At this depth they all fit the 512 KiB
    // stack of a macOS secondary thread.
    static constexpr std::size_t max_parse_depth = 256;

    // Throws parse_error for text that is not JSON or that nests arrays and
    // objects deeper than max_parse_depth.
    static json parse(std::string_view s);
    static json parse(std::istream& in);

    // The same with a limit of max_depth levels; 0 admits only scalars. A
    // limit above max_parse_depth is for text the caller trusts, on a thread
    // whose stack can copy and compare a value that deep.
    static json parse(std::string_view s, std::size_t max_depth);
    static json parse(std::istream& in, std::size_t max_depth);

    // ----- Type queries -----
    bool is_null() const noexcept;
    bool is_boolean() const noexcept;
    bool is_bool() const noexcept { return is_boolean(); }
    bool is_number() const noexcept;
    bool is_number_integer() const noexcept;
    bool is_number_unsigned() const noexcept;
    bool is_number_float() const noexcept;
    bool is_string() const noexcept;
    bool is_array() const noexcept;
    bool is_object() const noexcept;
    bool is_primitive() const noexcept;  // not null and not container

    // ----- Size -----
    size_t size() const noexcept;
    bool empty() const noexcept;

    // ----- Access (mutable — get-or-create) -----
    json operator[](const char* key);
    json operator[](const std::string& key);
    json operator[](size_t idx);
    json operator[](int idx) { return (*this)[static_cast<size_t>(idx)]; }

    // ----- Access (const — read-only) -----
    json operator[](const char* key) const;
    json operator[](const std::string& key) const;
    json operator[](size_t idx) const;
    json operator[](int idx) const { return (*this)[static_cast<size_t>(idx)]; }

    // ----- at (throws on missing) -----
    json at(const char* key);
    json at(const std::string& key);
    json at(size_t idx);
    json at(int idx) { return at(static_cast<size_t>(idx)); }
    json at(const char* key) const;
    json at(const std::string& key) const;
    json at(size_t idx) const;
    json at(int idx) const { return at(static_cast<size_t>(idx)); }

    // ----- Array endpoints (nlohmann-compat shorthand for arr[0] / arr[size-1]) -----
    // Throws std::out_of_range if !is_array() or empty(); matches at()'s contract.
    json front();
    json back();
    json front() const;
    json back() const;

    // ----- Membership -----
    bool contains(const char* key) const;
    bool contains(const std::string& key) const;
    // Removes the member `key` of an object and returns how many were removed (0 or 1), like nlohmann's
    // erase(key). On a value that is not an object it removes nothing and returns 0, as contains() is false there.
    std::size_t erase(const std::string& key);

    // ----- Extraction -----
    template <typename T> T get() const;

    // ----- Safe get with default (object-scoped) -----
    template <typename T> T value(const std::string& key, const T& default_val) const;
    std::string value(const std::string& key, const char* default_val) const;

    // ----- Mutation -----
    void push_back(const json& v);
    void push_back(json&& v);

    // ----- Serialization -----
    std::string dump(int indent = -1) const;

    // ----- Equality -----
    bool operator==(const json& other) const;
    bool operator!=(const json& other) const { return !(*this == other); }

    // ----- Iteration -----
    class NEOGRAPH_API iterator {
    public:
        iterator() noexcept;
        iterator(const iterator& other);
        iterator(iterator&& other) noexcept;
        iterator& operator=(const iterator& other);
        iterator& operator=(iterator&& other) noexcept;
        ~iterator();

        json operator*() const;
        iterator& operator++();
        bool operator!=(const iterator& o) const { return !(*this == o); }
        bool operator==(const iterator& o) const;

        // For .items() structured binding support
        std::string key() const;
        json value() const;

    private:
        friend class json;
        friend struct detail::JsonAccess;
        // Placement storage for the backend const iterator (keepalive_ keeps any heap/COW container alive).
        std::shared_ptr<const void>                   keepalive_;
        std::shared_ptr<const detail::JsonImmDoc>     imm_keepalive_;
        const void*                                   node_ = nullptr;
        alignas(8) unsigned char                      iter_[16]{};
        std::shared_ptr<detail::JsonMutBox>           mut_box_;
        std::shared_ptr<const detail::JsonMutPath>    base_path_;
        std::shared_ptr<const std::vector<std::string>> keys_;
        std::uint64_t                                 doc_id_ = 0;
        std::uint64_t                                 base_epoch_ = 0;
        const void*                                   parent_id_ = nullptr;
        size_t                                        idx_ = 0;
        size_t                                        count_ = 0;
        bool                                          is_object_ = false;
        bool                                          done_ = true;
        bool                                          native_fast_ = false;
    };

    iterator begin();
    iterator end();
    iterator begin() const;
    iterator end() const;

    // find (for .find(key) != .end() idiom)
    iterator find(const std::string& key);
    iterator find(const char* key);
    iterator find(const std::string& key) const;
    iterator find(const char* key) const;

    // items() for structured binding iteration — defined after class body.
    class items_proxy;
    items_proxy items() &;
    items_proxy items() const &;
    items_proxy items() &&;
    items_proxy items() const &&;

private:
    struct cow_share_tag {};
    struct mut_share_tag {};

    // Inline placement storage for the backend JSON value (16 bytes, alignof 8).
    // Holds the value whenever box_ == nullptr; when box_ != nullptr and
    // path_ == nullptr and view_node_ == nullptr, the value lives in box_->root.
    alignas(8) unsigned char storage_[16]{};
    std::shared_ptr<const detail::JsonImmDoc> imm_;
    std::shared_ptr<detail::JsonMutBox> box_;
    mutable std::atomic<detail::JsonMutBox*> box_raw_{nullptr};
    std::shared_ptr<const detail::JsonMutPath> path_;
    void* view_node_ = nullptr;
    std::uint64_t doc_id_ = 0;
    std::uint64_t handle_epoch_ = 0;
    std::uint8_t path_depth_ = 0;
    bool is_subview_ = false;
    bool write_through_assign_ = false;
    bool inline_native_ = true;

    json(cow_share_tag, const json& other);
    json(mut_share_tag, json& other);

    friend void to_json_forwarding(json& j, const json& v);
    friend struct detail::JsonAccess;
    friend class detail::JsonBuilder;
    friend class detail::JsonNode;
    friend struct detail::JsonTree;
    friend class items_proxy;
};

// ----- items() proxy (defined outside json so it can hold a json member) -----
class NEOGRAPH_API json::items_proxy {
public:
    explicit items_proxy(json owned, bool is_mutable = false) noexcept
        : owned_(std::move(owned)), is_mutable_(is_mutable) {}
    class NEOGRAPH_API iterator {
    public:
        iterator() = default;
        std::pair<std::string, json> operator*() const {
            return {it_.key(), it_.value()};
        }
        iterator& operator++() { ++it_; return *this; }
        bool operator!=(const iterator& o) const { return it_ != o.it_; }
        bool operator==(const iterator& o) const { return it_ == o.it_; }
    private:
        friend class items_proxy;
        json::iterator it_;
    };
    iterator begin() const {
        iterator it;
        it.it_ = is_mutable_ ? owned_.begin() : static_cast<const json&>(owned_).begin();
        return it;
    }
    iterator end() const {
        iterator it;
        it.it_ = is_mutable_ ? owned_.end() : static_cast<const json&>(owned_).end();
        return it;
    }
private:
    mutable json owned_;
    bool is_mutable_ = false;
};

inline json::items_proxy json::items() &        { return items_proxy{json(mut_share_tag{}, *this), !is_subview_}; }
inline json::items_proxy json::items() const &  { return items_proxy{json(cow_share_tag{}, *this), false}; }
inline json::items_proxy json::items() && {
    const bool mut = (box_raw_.load(std::memory_order_acquire) != nullptr && !is_subview_);
    return items_proxy{std::move(*this), mut};
}
inline json::items_proxy json::items() const && { return items_proxy{json(cow_share_tag{}, *this), false}; }

// ----- ADL-style helpers used in types.h — extensible via argument-dependent lookup -----
inline void to_json(json& j, const json& v) { j = v; }
inline void from_json(const json& j, json& v) { v = j; }

// ----- Stream output (via dump()) -----
inline std::ostream& operator<<(std::ostream& os, const json& j) {
    return os << j.dump();
}

// ===========================================================================
// Explicit specializations declared here so template `value<T>()` sees them.
//
// NEOGRAPH_API on each one is required for MSVC: explicit specializations
// declared at namespace scope (outside the class body) don't inherit the
// class's dllexport. The implementations live in src/core/json.cpp;
// without per-specialization annotation, neograph_llm and other downstream
// libraries hit `LNK2019: unresolved external symbol json::get<T>` even
// though the symbols are present in neograph_core.dll.
// ===========================================================================

template <> NEOGRAPH_API json        json::get<json>() const;
template <> NEOGRAPH_API std::string json::get<std::string>() const;
// Borrowed UTF-8 bytes; valid while the owning document lives and is not mutated.
template <> NEOGRAPH_API std::string_view json::get<std::string_view>() const;
template <> NEOGRAPH_API bool        json::get<bool>() const;
template <> NEOGRAPH_API int         json::get<int>() const;
template <> NEOGRAPH_API unsigned    json::get<unsigned>() const;
template <> NEOGRAPH_API long        json::get<long>() const;
template <> NEOGRAPH_API unsigned long json::get<unsigned long>() const;
template <> NEOGRAPH_API long long   json::get<long long>() const;
template <> NEOGRAPH_API unsigned long long json::get<unsigned long long>() const;
template <> NEOGRAPH_API double      json::get<double>() const;
template <> NEOGRAPH_API float       json::get<float>() const;
template <> NEOGRAPH_API std::vector<std::string> json::get<std::vector<std::string>>() const;

template <typename T>
T json::value(const std::string& key, const T& default_val) const {
    if (!is_object()) return default_val;
    auto child = (*this)[key];
    if (child.is_null()) return default_val;
    try {
        return child.get<T>();
    } catch (...) {
        return default_val;
    }
}

inline std::string json::value(const std::string& key, const char* default_val) const {
    return value<std::string>(key, std::string(default_val));
}

}  // namespace neograph

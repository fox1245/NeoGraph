#include <neograph/json.h>

#include "canonical_json.h"
#include "json_builder.h"
#include "json_tree.h"
#include "text_safety.h"
#include "v3_layer_work_counts.h"

#include <neojson/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define NEOGRAPH_JSON_HAS_SSE2 1
#include <emmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#elif defined(__ARM_NEON) || defined(__aarch64__)
#define NEOGRAPH_JSON_HAS_NEON 1
#include <arm_neon.h>
#endif
#if defined(_MSC_VER)
#define NEOGRAPH_FORCE_INLINE __forceinline
#define NEOGRAPH_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define NEOGRAPH_FORCE_INLINE __attribute__((always_inline)) inline
#define NEOGRAPH_NOINLINE __attribute__((noinline))
#else
#define NEOGRAPH_FORCE_INLINE inline
#define NEOGRAPH_NOINLINE
#endif
#include <deque>
#if defined(__EMSCRIPTEN__)
#include <iomanip>
#include <locale>
#include <sstream>
#endif
#include <istream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace neograph {

namespace detail {

struct JsonImmDoc;
struct JsonBuilderChunk;

struct BorrowedImmHold {
    std::shared_ptr<const JsonImmDoc> imm;
    BorrowedImmHold*                  next = nullptr;
};

struct JsonBuilderNode {
    enum class Kind : std::uint8_t {
        Null,
        Bool,
        Unsigned,
        Signed,
        Real,
        String,
        RawText,
        OwnedJson,
        BorrowedImm,
        Array,
        Object,
    };

    struct Member {
        std::string_view name;
        JsonBuilderNode* value = nullptr;
        Member*          next  = nullptr;
    };

    struct Item {
        JsonBuilderNode* value = nullptr;
        Item*            next  = nullptr;
    };

    Kind kind = Kind::Null;
    union {
        bool             b;
        std::uint64_t    u;
        std::int64_t     s;
        double           r;
        std::string_view sv;
        neojson::json    owned;
        struct {
            const JsonBuilderNode* bnode;
            const neojson::json*   jptr;
            const BorrowedImmHold* hold;
            const JsonImmDoc*      owner_imm;
            bool                   all_native;
        } borrowed;
        struct {
            Item*         head;
            Item*         tail;
            std::uint32_t count;
        } arr;
        struct {
            Member*       head;
            Member*       tail;
            std::uint32_t count;
            std::uint64_t seen_bloom;
        } obj;
    };
    JsonBuilderNode* owned_next = nullptr;

    JsonBuilderNode() noexcept : kind(Kind::Null), b(false) {}
    ~JsonBuilderNode() noexcept {
        if (kind == Kind::OwnedJson) owned.~json();
    }
};

struct JsonBuilderChunk {
    JsonBuilderChunk* next       = nullptr;
    std::size_t       alloc_size = 0;
    std::size_t       capacity   = 0;
    std::size_t       used       = 0;
    alignas(std::max_align_t) unsigned char data[1];
};

inline void release_builder_arena(JsonBuilderNode* nodes_head, BorrowedImmHold* borrowed_head,
                                  JsonBuilderChunk* chunks_head) noexcept {
    for (JsonBuilderNode* n = nodes_head; n;) {
        JsonBuilderNode* next = n->owned_next;
        n->~JsonBuilderNode();
        n = next;
    }
    for (BorrowedImmHold* h = borrowed_head; h;) {
        BorrowedImmHold* next = h->next;
        h->~BorrowedImmHold();
        h = next;
    }
    for (JsonBuilderChunk* c = chunks_head; c;) {
        JsonBuilderChunk* next = c->next;
        neojson::detail::tcache_free(c, c->alloc_size);
        c = next;
    }
}

struct JsonImmPairState {
    std::shared_ptr<const JsonImmDoc>         val_imm;
    const neojson::json*                      val_ptr   = nullptr;
    const JsonBuilderNode*                    val_bnode = nullptr;
    mutable std::atomic<const neojson::json*> materialized{nullptr};
    mutable neojson::json                     materialized_owner;
};

struct JsonImmBuilderState {
    JsonBuilderNode*                          root          = nullptr;
    JsonBuilderNode*                          nodes_head    = nullptr;
    BorrowedImmHold*                          borrowed_head = nullptr;
    JsonBuilderChunk*                         chunks_head   = nullptr;
    mutable std::atomic<const neojson::json*> materialized{nullptr};
    mutable neojson::json                     materialized_owner;

    ~JsonImmBuilderState() noexcept;
};

inline std::uint64_t next_imm_doc_id() noexcept {
    constexpr std::uint64_t       kBatch = 64;
    static std::atomic<std::uint64_t> counter{1};
    thread_local std::uint64_t        next_id = 0;
    thread_local std::uint64_t        limit   = 0;
    if (next_id == limit) [[unlikely]] {
        const std::uint64_t base = counter.fetch_add(kBatch, std::memory_order_relaxed);
        next_id                  = base;
        limit                    = base + kBatch;
    }
    return next_id++;
}

struct JsonImmDoc {
    const std::uint64_t       imm_id{next_imm_doc_id()};
    neojson::json             value;
    mutable std::atomic<bool> shared_ever{false};
    bool                      all_native_containers = false;
    JsonImmPairState*         pair_state            = nullptr;
    JsonImmBuilderState*      builder_state         = nullptr;

    JsonImmDoc(neojson::json v, bool all_native) noexcept
        : value(std::move(v)), all_native_containers(all_native) {}

    JsonImmDoc(neojson::json key_str, std::shared_ptr<const JsonImmDoc> val_imm,
               const neojson::json* val_ptr, const JsonBuilderNode* val_bnode = nullptr)
        : value(std::move(key_str)), all_native_containers(val_imm->all_native_containers) {
        neojson::detail::pool_allocator<JsonImmPairState> alloc;
        JsonImmPairState* ps = alloc.allocate(1);
        try {
            ::new (static_cast<void*>(ps)) JsonImmPairState{std::move(val_imm), val_ptr, val_bnode};
        } catch (...) {
            alloc.deallocate(ps, 1);
            throw;
        }
        pair_state = ps;
    }

    JsonImmDoc(JsonBuilderNode* root, JsonBuilderNode* nodes_head, BorrowedImmHold* borrowed_head,
               JsonBuilderChunk* chunks_head, bool all_native)
        : all_native_containers(all_native) {
        neojson::detail::pool_allocator<JsonImmBuilderState> alloc;
        JsonImmBuilderState* bs = alloc.allocate(1);
        try {
            ::new (static_cast<void*>(bs)) JsonImmBuilderState{root, nodes_head, borrowed_head, chunks_head};
        } catch (...) {
            alloc.deallocate(bs, 1);
            throw;
        }
        builder_state = bs;
    }

    JsonImmDoc(const JsonImmDoc&)            = delete;
    JsonImmDoc(JsonImmDoc&&)                 = delete;
    JsonImmDoc& operator=(const JsonImmDoc&) = delete;
    JsonImmDoc& operator=(JsonImmDoc&&)      = delete;

    ~JsonImmDoc() noexcept {
        if (pair_state) {
            pair_state->~JsonImmPairState();
            neojson::detail::pool_allocator<JsonImmPairState> alloc;
            alloc.deallocate(pair_state, 1);
        }
        if (builder_state) {
            builder_state->~JsonImmBuilderState();
            neojson::detail::pool_allocator<JsonImmBuilderState> alloc;
            alloc.deallocate(builder_state, 1);
        }
    }
};

inline JsonImmBuilderState::~JsonImmBuilderState() noexcept {
    release_builder_arena(nodes_head, borrowed_head, chunks_head);
}

struct JsonMutPath {
    std::shared_ptr<const JsonMutPath> parent;
    std::string                        key;
    std::size_t                        index    = 0;
    bool                               is_index = false;
    std::uint8_t                       depth    = 1;
};

struct ReplacedSlot {
    std::uint64_t                      epoch = 0;
    std::shared_ptr<const JsonMutPath> path;
    neojson::json                      old_value;
};

struct JsonMutBox {
    neojson::json                              root;
    std::shared_ptr<const JsonImmDoc>          imm;
    const neojson::json*                       imm_root = nullptr;
    std::unique_ptr<std::deque<neojson::json>> pool;
    std::unique_ptr<std::deque<std::string>>   raw_texts;
    std::unique_ptr<std::deque<ReplacedSlot>>  replaced;
    std::atomic<std::uint64_t>                 replace_epoch{0};
    std::atomic<std::uint32_t>                 total_path_handles{0};
    std::array<std::atomic<std::uint32_t>, 16> depth_handles;
    bool                                       has_raw               = false;
    bool                                       all_native_containers = false;

    JsonMutBox() noexcept {
        for (auto& d : depth_handles) d.store(0, std::memory_order_relaxed);
    }
};

static_assert(sizeof(neojson::json) == 16 && alignof(neojson::json) <= 8,
              "neojson::json must fit in neograph::json inline storage");
static_assert(std::is_nothrow_move_constructible_v<neojson::json> &&
                  std::is_nothrow_move_assignable_v<neojson::json>,
              "neojson::json move must stay noexcept for exception-safe inline slot replacement");
static_assert(sizeof(neojson::json::const_iterator) <= 16 &&
                  alignof(neojson::json::const_iterator) <= 8 &&
                  std::is_trivially_copyable_v<neojson::json::const_iterator>,
              "neojson::json::const_iterator must fit in neograph::json::iterator storage");
static_assert(std::is_trivially_copyable_v<JsonNode::ArrayCursor>,
              "ArrayCursor must stay trivially copyable for union storage");
static_assert(std::is_trivially_destructible_v<JsonNode::ArrayCursor>,
              "ArrayCursor must stay trivially destructible");
static_assert(std::is_trivially_copyable_v<JsonNode::ObjectCursor>,
              "ObjectCursor must stay trivially copyable for union storage");
static_assert(std::is_trivially_destructible_v<JsonNode::ObjectCursor>,
              "ObjectCursor must stay trivially destructible");
static_assert(alignof(JsonBuilderNode) >= 2 && alignof(neojson::json) >= 2,
              "Low-bit tagged JsonBuilderNode pointers require >= 2-byte alignment");

struct JsonAccess {
    static const neojson::json* resolve_const_full(const json& j, const JsonMutBox*& box_out,
                                                   const JsonImmDoc*& imm_out,
                                                   bool& all_native_out) noexcept;
    static const neojson::json* resolve_const_with_box(const json& j, const JsonMutBox*& box_out) noexcept;
    static const neojson::json* resolve_const(const json& j) noexcept;
    static const JsonMutBox*    resolve_box(const json& j) noexcept;
    static JsonMutBox*          ensure_shared_box(json& j);
    static void                 set_box_exclusive(json& j, std::shared_ptr<JsonMutBox> b) noexcept;
    static void                 clear_box_exclusive(json& j) noexcept;
    static neojson::json*       resolve_mutable(json& j, bool create_missing);
    static neojson::json*       resolve_direct_mutable(json& j, bool create_missing);
    static json                 make_standalone(neojson::json value);
    static json                 make_owned_value(neojson::json value, bool all_native);
    static json                 make_subview(const neojson::json& value, std::uint64_t doc_id);
    static json                 make_subview_from_owner(const neojson::json& child, std::uint64_t doc_id,
                                                        const std::shared_ptr<const JsonImmDoc>& imm);
    static json                 make_path_handle(std::shared_ptr<JsonMutBox> box,
                                                 std::shared_ptr<const JsonMutPath> path, std::uint64_t doc_id,
                                                 std::uint64_t handle_epoch, bool write_through_assign);
    static JsonMutBox*          clone_node_for_box(const JsonNode& src, JsonMutBox& dst_box,
                                                   neojson::json& dst_val);
    static JsonNode             alloc_pool_node(json& owner, neojson::json val);
    static json                 index_mut_sv(json& self, std::string_view key);
    static json                 index_const_sv(const json& self, std::string_view key);
    static json                 at_mut_sv(json& self, std::string_view key);
    static json                 at_const_sv(const json& self, std::string_view key);
    static json::iterator       find_mut_sv(json& self, std::string_view key);
    static json::iterator       find_const_sv(const json& self, std::string_view key);
    static const std::shared_ptr<const JsonImmDoc>& owner_imm_ptr(const json& j, const JsonMutBox* b) noexcept {
        return b ? b->imm : j.imm_;
    }
    static bool is_borrowed_box_view(const json& j) noexcept {
        return j.view_node_ != nullptr && !j.imm_;
    }
    static const JsonImmBuilderState* fast_builder_state(const json& j) noexcept {
        if (j.doc_id_ == 0 || j.view_node_ || !j.imm_) return nullptr;
        if (j.box_raw_.load(std::memory_order_acquire)) return nullptr;
        return j.imm_->builder_state;
    }
    static const JsonBuilderNode* fast_builder_root(const json& j) noexcept {
        const JsonImmBuilderState* bs = fast_builder_state(j);
        return bs ? bs->root : nullptr;
    }
    static json make_subview_standalone(neojson::json value, std::uint64_t doc_id) {
        json out = make_standalone(std::move(value));
        if (doc_id) out.doc_id_ = doc_id;
        out.is_subview_ = true;
        return out;
    }
    static bool try_make_builder_scalar_subview(const JsonBuilderNode* child, bool default_native,
                                                std::uint64_t doc_id, json& out);
};

}  // namespace detail

namespace {

using detail::JsonAccess;
using detail::JsonBuilder;
using detail::JsonBuilderNode;
using detail::JsonImmDoc;
using detail::JsonMutBox;
using detail::JsonMutPath;
using detail::JsonNode;
using detail::JsonTree;

inline neojson::json& inline_slot(unsigned char (&buf)[16]) noexcept {
    return *std::launder(reinterpret_cast<neojson::json*>(buf));
}

inline const neojson::json& inline_slot(const unsigned char (&buf)[16]) noexcept {
    return *std::launder(reinterpret_cast<const neojson::json*>(buf));
}

inline neojson::json::const_iterator* iter_slot(unsigned char (&buf)[16]) noexcept {
    return std::launder(reinterpret_cast<neojson::json::const_iterator*>(buf));
}

inline const neojson::json::const_iterator* iter_slot(const unsigned char (&buf)[16]) noexcept {
    return std::launder(reinterpret_cast<const neojson::json::const_iterator*>(buf));
}

std::uint64_t next_doc_id() noexcept {
    static constexpr std::uint64_t        kBatch = 4096;
    static std::atomic<std::uint64_t>     counter{1};
    thread_local std::uint64_t            next_id = 0;
    thread_local std::uint64_t            limit   = 0;
    if (next_id == limit) [[unlikely]] {
        const std::uint64_t base = counter.fetch_add(kBatch, std::memory_order_relaxed);
        next_id                  = base;
        limit                    = base + kBatch;
    }
    return next_id++;
}

inline std::shared_ptr<JsonMutBox> make_json_box() {
    return std::allocate_shared<JsonMutBox>(neojson::detail::pool_allocator<JsonMutBox>{});
}

inline std::shared_ptr<const JsonImmDoc> make_imm_doc(neojson::json v, bool all_native) {
    return std::allocate_shared<JsonImmDoc>(neojson::detail::pool_allocator<JsonImmDoc>{}, std::move(v),
                                            all_native);
}

inline std::shared_ptr<const JsonImmDoc> make_imm_pair(neojson::json key_str,
                                                       std::shared_ptr<const JsonImmDoc> val_imm,
                                                       const neojson::json* val_ptr,
                                                       const detail::JsonBuilderNode* val_bnode = nullptr) {
    return std::allocate_shared<JsonImmDoc>(neojson::detail::pool_allocator<JsonImmDoc>{},
                                            std::move(key_str), std::move(val_imm), val_ptr, val_bnode);
}

inline std::shared_ptr<const JsonImmDoc> make_imm_builder(detail::JsonBuilderNode* root,
                                                          detail::JsonBuilderNode* nodes_head,
                                                          detail::BorrowedImmHold* borrowed_head,
                                                          detail::JsonBuilderChunk* chunks_head,
                                                          bool all_native) {
    return std::allocate_shared<JsonImmDoc>(neojson::detail::pool_allocator<JsonImmDoc>{}, root,
                                            nodes_head, borrowed_head, chunks_head, all_native);
}

inline const void* tag_builder_node(const detail::JsonBuilderNode* n) noexcept {
    return reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(n) | std::uintptr_t{1u});
}

inline bool is_tagged_builder_node(const void* p) noexcept {
    return (reinterpret_cast<std::uintptr_t>(p) & std::uintptr_t{1u}) != 0;
}

inline const detail::JsonBuilderNode* untag_builder_node(const void* p) noexcept {
    return reinterpret_cast<const detail::JsonBuilderNode*>(reinterpret_cast<std::uintptr_t>(p) &
                                                            ~std::uintptr_t{1u});
}

struct UnwrappedBuilderTarget {
    const detail::JsonBuilderNode* bnode      = nullptr;
    const neojson::json*           jptr       = nullptr;
    const JsonImmDoc*              owner_imm  = nullptr;
    bool                           all_native = false;
};

inline UnwrappedBuilderTarget unwrap_builder_node(const detail::JsonBuilderNode* n,
                                                  bool default_native,
                                                  const JsonImmDoc* owner_imm = nullptr) noexcept {
    bool native = default_native;
    while (n) {
        if (n->kind == detail::JsonBuilderNode::Kind::BorrowedImm) {
            native = native && n->borrowed.all_native;
            if (n->borrowed.owner_imm) owner_imm = n->borrowed.owner_imm;
            if (n->borrowed.bnode) {
                n = n->borrowed.bnode;
                continue;
            }
            return {nullptr, n->borrowed.jptr, owner_imm, n->borrowed.all_native};
        }
        if (n->kind == detail::JsonBuilderNode::Kind::OwnedJson) {
            return {nullptr, &n->owned, owner_imm, default_native};
        }
        return {n, nullptr, owner_imm, native};
    }
    return {};
}

inline const detail::JsonBuilderNode* find_builder_member(const detail::JsonBuilderNode* obj,
                                                          std::string_view key,
                                                          std::uint64_t bloom_bit) noexcept {
    if ((obj->obj.seen_bloom & bloom_bit) != bloom_bit) return nullptr;
    for (const detail::JsonBuilderNode::Member* cur = obj->obj.head; cur; cur = cur->next) {
        if (cur->name == key) return cur->value;
    }
    return nullptr;
}

inline void mark_imm_shared(const JsonImmDoc* imm) noexcept {
    if (imm && !imm->shared_ever.load(std::memory_order_acquire)) {
        imm->shared_ever.store(true, std::memory_order_release);
    }
}

inline bool is_nonempty_container(const neojson::json& v) noexcept {
    return (v.is_object() || v.is_array()) && !v.empty();
}

inline neojson::json copy_leaf_or_empty(const neojson::json& v) {
    if (v.is_object()) return neojson::json::object();
    if (v.is_array()) return neojson::json::array();
    return neojson::json(v);
}

inline unsigned ctz32(unsigned mask) noexcept {
#if defined(_MSC_VER)
    unsigned long idx = 0;
    _BitScanForward(&idx, mask);
    return static_cast<unsigned>(idx);
#else
    return static_cast<unsigned>(__builtin_ctz(mask));
#endif
}

inline std::uint64_t key_bloom_mask(std::string_view k) noexcept {
    const std::size_t n = k.size();
    std::uint64_t     x = static_cast<std::uint64_t>(n) * 0xD6E8FEB86659FD93ULL;
    if (n > 0) {
        x ^= static_cast<std::uint64_t>(static_cast<unsigned char>(k[0]));
        x ^= static_cast<std::uint64_t>(static_cast<unsigned char>(k[n - 1])) << 8;
        x ^= static_cast<std::uint64_t>(static_cast<unsigned char>(k[n >> 1])) << 16;
        if (n >= 4) {
            x ^= static_cast<std::uint64_t>(static_cast<unsigned char>(k[1])) << 24;
            x ^= static_cast<std::uint64_t>(static_cast<unsigned char>(k[n - 2])) << 32;
        }
    }
    const std::uint64_t h = x * 0x9E3779B97F4A7C15ULL;
    return (1ULL << (h >> 58)) | (1ULL << ((h >> 52) & 63u));
}

bool is_small_container_tree_rec(const neojson::json& v, std::size_t depth, std::size_t& remaining) noexcept {
    if (!v.is_object() && !v.is_array()) return true;
    const std::size_t n = v.size();
    if (n == 0) return true;
    if (depth == 0 || n > remaining) return false;
    remaining -= n;
    if (v.is_object()) {
        for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
            if (!is_small_container_tree_rec(it.value(), depth - 1, remaining)) return false;
        }
    } else {
        for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
            if (!is_small_container_tree_rec(*it, depth - 1, remaining)) return false;
        }
    }
    return true;
}

bool is_small_container_tree(const neojson::json& v) noexcept {
    if (!v.is_object() && !v.is_array()) return false;
    const std::size_t n = v.size();
    if (n == 0 || n > 48) return false;
    std::size_t remaining = 64;
    return is_small_container_tree_rec(v, 6, remaining);
}

void set_native_member_map(neojson::json::object_t* map, std::string_view key, neojson::json&& val) {
    if (!map) return;
    const std::size_t n = map->size();
    if (n <= neojson::detail::kOrderedMapHashThreshold) {
        auto* elems = map->data();
        for (std::size_t i = 0; i < n; ++i) {
            if (elems[i].first == key) {
                elems[i].second = std::move(val);
                return;
            }
        }
        if (n < map->capacity()) {
            map->emplace_back_unindexed(key, std::move(val));
            return;
        }
    }
    if (!key.empty() && n > 0) {
        const auto* raw_beg = reinterpret_cast<const char*>(map->data());
        const auto* raw_end = reinterpret_cast<const char*>(map->data() + n);
        if (!std::less<const char*>{}(key.data(), raw_beg) &&
            std::less<const char*>{}(key.data(), raw_end)) {
            std::string key_copy(key);
            map->emplace_or_assign_key(key_copy, std::move(val));
            return;
        }
    }
    map->emplace_or_assign_key(key, std::move(val));
}

NEOGRAPH_FORCE_INLINE void insert_unique_or_set(neojson::json::object_t* map, std::uint64_t& seen_bloom,
                                 bool& may_have_index, std::string_view key, neojson::json&& val) {
    const std::uint64_t bit = key_bloom_mask(key);
    if (!may_have_index && (seen_bloom & bit) != bit && map->size() < map->capacity()) {
        seen_bloom |= bit;
        map->emplace_back_unindexed(key, std::move(val));
        return;
    }
    seen_bloom |= bit;
    set_native_member_map(map, key, std::move(val));
    if (map->size() >= neojson::detail::kOrderedMapHashThreshold) {
        may_have_index = true;
    }
}

inline void set_native_member(neojson::json& obj, std::string_view key, neojson::json&& val) {
    set_native_member_map(obj.get_ptr<neojson::json::object_t*>(), key, std::move(val));
}

neojson::json clone_to_native_iterative(const neojson::json& root, bool src_all_native) {
    if (!is_nonempty_container(root)) {
        if (root.is_object()) return neojson::json::object();
        if (root.is_array()) return neojson::json::array();
        return neojson::json(root);
    }

    using obj_iter = neojson::json::object_t::const_iterator;
    using arr_iter = neojson::json::array_t::const_iterator;
    struct CloneFrame {
        neojson::json                dst;
        neojson::json::object_t*     dst_obj     = nullptr;
        neojson::json::array_t*      dst_arr     = nullptr;
        const neojson::json*         src         = nullptr;
        bool                         is_object   = false;
        bool                         fast_native = false;
        std::string_view             pending_key;
        obj_iter                     obj_it{};
        obj_iter                     obj_end{};
        arr_iter                     arr_it{};
        arr_iter                     arr_end{};
        neojson::json::const_iterator gen_it{};
        neojson::json::const_iterator gen_end{};
    };
    struct FrameStack {
        enum : std::size_t { kInlineCap = 12 };
        alignas(CloneFrame) unsigned char inline_buf[kInlineCap * sizeof(CloneFrame)];
        std::size_t             inline_size = 0;
        std::vector<CloneFrame> overflow;

        FrameStack() = default;
        FrameStack(const FrameStack&)            = delete;
        FrameStack& operator=(const FrameStack&) = delete;
        ~FrameStack() noexcept {
            overflow.clear();
            while (inline_size > 0) pop_back();
        }
        bool empty() const noexcept { return inline_size == 0; }
        CloneFrame& back() noexcept {
            if (!overflow.empty()) return overflow.back();
            return *std::launder(reinterpret_cast<CloneFrame*>(inline_buf) + (inline_size - 1));
        }
        void push_back(CloneFrame&& f) {
            if (inline_size < kInlineCap) {
                ::new (static_cast<void*>(inline_buf + inline_size * sizeof(CloneFrame)))
                    CloneFrame(std::move(f));
                ++inline_size;
            } else {
                overflow.push_back(std::move(f));
            }
        }
        void pop_back() noexcept {
            if (!overflow.empty()) {
                overflow.pop_back();
            } else if (inline_size > 0) {
                --inline_size;
                std::launder(reinterpret_cast<CloneFrame*>(inline_buf) + inline_size)->~CloneFrame();
            }
        }
    };

    // Use const_iterator on non-native objects/arrays to avoid allocating compat containers.
    const auto init_frame = [src_all_native](const neojson::json& node) {
        CloneFrame f;
        f.src = &node;
        if (node.is_object()) {
            f.is_object = true;
            f.dst       = neojson::json::object();
            f.dst_obj   = f.dst.get_ptr<neojson::json::object_t*>();
            if (src_all_native) {
                f.fast_native = true;
                const auto* smap = node.get_ptr<const neojson::json::object_t*>();
                f.dst_obj->reserve_vector_only(smap->size());
                f.obj_it  = smap->cbegin();
                f.obj_end = smap->cend();
            } else {
                f.dst_obj->reserve_vector_only(node.size());
                f.gen_it  = node.cbegin();
                f.gen_end = node.cend();
            }
        } else {
            f.is_object = false;
            f.dst       = neojson::json::array();
            f.dst_arr   = f.dst.get_ptr<neojson::json::array_t*>();
            if (src_all_native) {
                f.fast_native = true;
                const auto* svec = node.get_ptr<const neojson::json::array_t*>();
                f.dst_arr->reserve(svec->size());
                f.arr_it  = svec->cbegin();
                f.arr_end = svec->cend();
            } else {
                f.dst_arr->reserve(node.size());
                f.gen_it  = node.cbegin();
                f.gen_end = node.cend();
            }
        }
        return f;
    };

    FrameStack stack;
    stack.push_back(init_frame(root));
    neojson::json completed;
    bool          has_completed = false;

    while (!stack.empty()) {
        CloneFrame& top = stack.back();
        if (has_completed) {
            if (top.is_object) {
                top.dst_obj->emplace_back_unindexed(top.pending_key, std::move(completed));
            } else {
                top.dst_arr->push_back(std::move(completed));
            }
            has_completed = false;
        }
        if (top.is_object) {
            if (top.fast_native) {
                if (top.obj_it == top.obj_end) {
                    completed     = std::move(top.dst);
                    has_completed = true;
                    stack.pop_back();
                    continue;
                }
                const auto& entry = *top.obj_it;
                ++top.obj_it;
                if (is_nonempty_container(entry.second)) {
                    top.pending_key = entry.first;
                    stack.push_back(init_frame(entry.second));
                    continue;
                }
                top.dst_obj->emplace_back_unindexed(
                    entry.first,
                    entry.second.is_object()
                        ? neojson::json::object()
                        : (entry.second.is_array() ? neojson::json::array() : neojson::json(entry.second)));
            } else {
                if (top.gen_it == top.gen_end) {
                    completed     = std::move(top.dst);
                    has_completed = true;
                    stack.pop_back();
                    continue;
                }
                const std::string_view k = top.gen_it.key();
                const neojson::json&   v = top.gen_it.value();
                ++top.gen_it;
                if (is_nonempty_container(v)) {
                    top.pending_key = k;
                    stack.push_back(init_frame(v));
                    continue;
                }
                top.dst_obj->emplace_back_unindexed(
                    k, v.is_object() ? neojson::json::object()
                                     : (v.is_array() ? neojson::json::array() : neojson::json(v)));
            }
        } else {
            if (top.fast_native) {
                if (top.arr_it == top.arr_end) {
                    completed     = std::move(top.dst);
                    has_completed = true;
                    stack.pop_back();
                    continue;
                }
                const neojson::json& el = *top.arr_it;
                ++top.arr_it;
                if (is_nonempty_container(el)) {
                    stack.push_back(init_frame(el));
                    continue;
                }
                top.dst_arr->push_back(
                    el.is_object() ? neojson::json::object()
                                   : (el.is_array() ? neojson::json::array() : neojson::json(el)));
            } else {
                if (top.gen_it == top.gen_end) {
                    completed     = std::move(top.dst);
                    has_completed = true;
                    stack.pop_back();
                    continue;
                }
                const neojson::json& el = *top.gen_it;
                ++top.gen_it;
                if (is_nonempty_container(el)) {
                    stack.push_back(init_frame(el));
                    continue;
                }
                top.dst_arr->push_back(
                    el.is_object() ? neojson::json::object()
                                   : (el.is_array() ? neojson::json::array() : neojson::json(el)));
            }
        }
    }
    return completed;
}

neojson::json clone_to_native_rec(const neojson::json& node, bool src_all_native, std::size_t depth) {
    if (!is_nonempty_container(node)) {
        if (node.is_object()) return neojson::json::object();
        if (node.is_array()) return neojson::json::array();
        return neojson::json(node);
    }
    if (depth >= 32) {
        return clone_to_native_iterative(node, src_all_native);
    }
    if (node.is_object()) {
        neojson::json            dst     = neojson::json::object();
        neojson::json::object_t* dst_obj = dst.get_ptr<neojson::json::object_t*>();
        if (src_all_native) {
            const auto* smap = node.get_ptr<const neojson::json::object_t*>();
            dst_obj->reserve_vector_only(smap->size());
            for (const auto& kv : *smap) {
                const neojson::json& child = kv.second;
                if (is_nonempty_container(child)) {
                    dst_obj->emplace_back_unindexed(kv.first,
                                                    clone_to_native_rec(child, true, depth + 1));
                } else {
                    dst_obj->emplace_back_unindexed(
                        kv.first, child.is_object()
                                      ? neojson::json::object()
                                      : (child.is_array() ? neojson::json::array()
                                                          : neojson::json(child)));
                }
            }
        } else {
            dst_obj->reserve_vector_only(node.size());
            for (auto it = node.cbegin(), end = node.cend(); it != end; ++it) {
                const neojson::json& child = it.value();
                if (is_nonempty_container(child)) {
                    dst_obj->emplace_back_unindexed(it.key(),
                                                    clone_to_native_rec(child, false, depth + 1));
                } else {
                    dst_obj->emplace_back_unindexed(
                        it.key(), child.is_object()
                                      ? neojson::json::object()
                                      : (child.is_array() ? neojson::json::array()
                                                          : neojson::json(child)));
                }
            }
        }
        return dst;
    }
    neojson::json           dst     = neojson::json::array();
    neojson::json::array_t* dst_arr = dst.get_ptr<neojson::json::array_t*>();
    if (src_all_native) {
        const auto* svec = node.get_ptr<const neojson::json::array_t*>();
        dst_arr->reserve(svec->size());
        for (const neojson::json& el : *svec) {
            if (is_nonempty_container(el)) {
                dst_arr->push_back(clone_to_native_rec(el, true, depth + 1));
            } else {
                dst_arr->push_back(el.is_object() ? neojson::json::object()
                                                  : (el.is_array() ? neojson::json::array()
                                                                   : neojson::json(el)));
            }
        }
    } else {
        dst_arr->reserve(node.size());
        for (auto it = node.cbegin(), end = node.cend(); it != end; ++it) {
            const neojson::json& el = *it;
            if (is_nonempty_container(el)) {
                dst_arr->push_back(clone_to_native_rec(el, false, depth + 1));
            } else {
                dst_arr->push_back(el.is_object() ? neojson::json::object()
                                                  : (el.is_array() ? neojson::json::array()
                                                                   : neojson::json(el)));
            }
        }
    }
    return dst;
}

inline neojson::json clone_to_native_tree(const neojson::json& root, bool src_all_native) {
    return clone_to_native_rec(root, src_all_native, 0);
}

std::mutex& promotion_mutex_for(const void* addr) noexcept;
neojson::json materialize_builder_node(const detail::JsonBuilderNode* node, detail::JsonMutBox* target_box);

const neojson::json& materialize_imm_pair(const detail::JsonImmDoc& doc) {
    const auto* ps = doc.pair_state;
    if (const neojson::json* ready = ps->materialized.load(std::memory_order_acquire)) {
        return *ready;
    }
    std::lock_guard<std::mutex> lock(promotion_mutex_for(&doc));
    if (const neojson::json* ready = ps->materialized.load(std::memory_order_relaxed)) {
        return *ready;
    }
    neojson::json arr = neojson::json::array();
    auto*         vec = arr.get_ptr<neojson::json::array_t*>();
    vec->reserve(2);
    vec->push_back(neojson::json(doc.value));
    if (ps->val_bnode) {
        vec->push_back(materialize_builder_node(ps->val_bnode, nullptr));
    } else {
        const neojson::json& v = *ps->val_ptr;
        if (is_nonempty_container(v)) {
            if (ps->val_imm->all_native_containers) {
                vec->push_back(clone_to_native_tree(v, true));
            } else {
                vec->push_back(neojson::json(v));
            }
        } else {
            vec->push_back(copy_leaf_or_empty(v));
        }
    }
    ps->materialized_owner   = std::move(arr);
    const neojson::json* ptr = &ps->materialized_owner;
    ps->materialized.store(ptr, std::memory_order_release);
    return *ptr;
}

const neojson::json& materialize_imm_builder(const detail::JsonImmDoc& doc) {
    const auto* bs = doc.builder_state;
    if (const neojson::json* ready = bs->materialized.load(std::memory_order_acquire)) {
        return *ready;
    }
    std::lock_guard<std::mutex> lock(promotion_mutex_for(&doc));
    if (const neojson::json* ready = bs->materialized.load(std::memory_order_relaxed)) {
        return *ready;
    }
    neojson::json mat        = materialize_builder_node(bs->root, nullptr);
    bs->materialized_owner   = std::move(mat);
    const neojson::json* ptr = &bs->materialized_owner;
    bs->materialized.store(ptr, std::memory_order_release);
    return *ptr;
}

inline const neojson::json& imm_doc_root_value(const detail::JsonImmDoc& doc) {
    if (doc.pair_state) return materialize_imm_pair(doc);
    if (doc.builder_state) return materialize_imm_builder(doc);
    return doc.value;
}

inline const neojson::json* imm_doc_root_value_noexcept(const detail::JsonImmDoc& doc) noexcept {
    if (!doc.pair_state && !doc.builder_state) return &doc.value;
    if (doc.pair_state) {
        if (const neojson::json* ready = doc.pair_state->materialized.load(std::memory_order_acquire)) {
            return ready;
        }
        try {
            return &materialize_imm_pair(doc);
        } catch (...) {
            return nullptr;
        }
    }
    if (const neojson::json* ready = doc.builder_state->materialized.load(std::memory_order_acquire)) {
        return ready;
    }
    try {
        return &materialize_imm_builder(doc);
    } catch (...) {
        return nullptr;
    }
}

void detach_containers_keeping_strings(neojson::json& root) {
    if (!root.is_object() && !root.is_array()) return;
    if (root.empty()) {
        root = root.is_object() ? neojson::json::object() : neojson::json::array();
        return;
    }
    std::vector<neojson::json*> stack;
    stack.push_back(&root);
    while (!stack.empty()) {
        neojson::json* cur = stack.back();
        stack.pop_back();
        if (cur->is_object()) {
            if (cur->empty()) {
                *cur = neojson::json::object();
                continue;
            }
            auto* map = cur->get_ptr<neojson::json::object_t*>();
            for (auto& kv : *map) {
                if (kv.second.is_object() || kv.second.is_array()) {
                    if (kv.second.empty()) {
                        kv.second = kv.second.is_object() ? neojson::json::object() : neojson::json::array();
                    } else {
                        stack.push_back(&kv.second);
                    }
                }
            }
        } else if (cur->is_array()) {
            if (cur->empty()) {
                *cur = neojson::json::array();
                continue;
            }
            auto* arr = cur->get_ptr<neojson::json::array_t*>();
            for (auto& el : *arr) {
                if (el.is_object() || el.is_array()) {
                    if (el.empty()) {
                        el = el.is_object() ? neojson::json::object() : neojson::json::array();
                    } else {
                        stack.push_back(&el);
                    }
                }
            }
        }
    }
}

void detach_box_imm(JsonMutBox& box) {
    if (!box.imm) return;
    const neojson::json& src  = box.imm_root ? *box.imm_root : imm_doc_root_value(*box.imm);
    box.root                  = clone_to_native_tree(src, box.imm->all_native_containers);
    box.all_native_containers = true;
    box.imm.reset();
    box.imm_root = nullptr;
}

std::mutex& promotion_mutex_for(const void* addr) noexcept {
    alignas(64) static std::array<std::mutex, 64> stripes;
    const std::uintptr_t h = reinterpret_cast<std::uintptr_t>(addr);
    return stripes[(h >> 6) & (stripes.size() - 1)];
}

// Raw-text sentinel stored inside JsonMutBox string nodes so JsonNode::kind() / dump()
// distinguish internal make_raw() nodes while surviving neojson container moves and COW.
constexpr char        kRawMarker[3]       = {'\xFF', '\xFE', '\x00'};
constexpr std::size_t kRawSentinelBytes   = 3 + sizeof(std::uintptr_t) + sizeof(std::uint64_t);

std::string make_raw_sentinel(const JsonMutBox* box, std::uint64_t id) {
    std::string encoded(kRawSentinelBytes, '\0');
    std::memcpy(encoded.data(), kRawMarker, sizeof(kRawMarker));
    const std::uintptr_t box_addr = reinterpret_cast<std::uintptr_t>(box);
    std::memcpy(encoded.data() + 3, &box_addr, sizeof(box_addr));
    std::memcpy(encoded.data() + 3 + sizeof(box_addr), &id, sizeof(id));
    return encoded;
}

bool try_decode_raw(const neojson::json* v, const JsonMutBox* box, std::string_view& out) noexcept {
    if (!box || !box->has_raw || !v || !v->is_string()) return false;
    const auto* sp = v->get_ptr<const std::string*>();
    if (!sp || sp->size() != kRawSentinelBytes) return false;
    if (std::memcmp(sp->data(), kRawMarker, sizeof(kRawMarker)) != 0) return false;
    std::uintptr_t tag_addr = 0;
    std::uint64_t  raw_id   = 0;
    std::memcpy(&tag_addr, sp->data() + 3, sizeof(tag_addr));
    std::memcpy(&raw_id, sp->data() + 3 + sizeof(tag_addr), sizeof(raw_id));
    if (tag_addr != reinterpret_cast<std::uintptr_t>(box) || !box->raw_texts ||
        raw_id >= box->raw_texts->size()) {
        return false;
    }
    out = (*box->raw_texts)[static_cast<std::size_t>(raw_id)];
    return true;
}

// RFC 8259 section 8.1: a JSON text does not begin with a byte order mark.
constexpr std::string_view kUtf8ByteOrderMark("\xEF\xBB\xBF", 3);
constexpr std::string_view kByteOrderMarkRefusal("json::parse: UTF-8 byte order mark (BOM) is not supported");

neojson::json parse_neojson(std::string_view s, std::size_t max_depth) {
    if (s.size() >= kUtf8ByteOrderMark.size() &&
        std::memcmp(s.data(), kUtf8ByteOrderMark.data(), kUtf8ByteOrderMark.size()) == 0) {
        throw json::parse_error(std::string(kByteOrderMarkRefusal));
    }
    if (s.find('\0') != std::string_view::npos) {
        throw json::parse_error("json::parse: unexpected NUL byte in JSON text");
    }
    neojson::parse_options opts{};
    opts.max_depth = max_depth;
    try {
        return neojson::json::parse(s, nullptr, true, false, opts);
    } catch (const neojson::json::parse_error& err) {
        if (err.id == neojson::detail::kNestingLimitErrorId) {
            throw json::parse_error("json::parse: arrays and objects nested deeper than " +
                                    std::to_string(max_depth) + " levels");
        }
        throw json::parse_error(std::string("json::parse: ") + err.what());
    } catch (const neojson::json::exception& err) {
        throw json::parse_error(std::string("json::parse: ") + err.what());
    }
}

// ---------- Duplicate-key left-to-right validator over valid JSON text ----------

class ScratchArena {
public:
    ScratchArena() noexcept = default;
    ~ScratchArena() {
        Chunk* c = head_;
        while (c) {
            Chunk* next = c->next;
            std::free(c);
            c = next;
        }
    }
    ScratchArena(const ScratchArena&)            = delete;
    ScratchArena& operator=(const ScratchArena&) = delete;

    char* alloc(std::size_t n) {
        if (n == 0) return nullptr;
        if (!head_ || head_->cap - head_->used < n) {
            const std::size_t cap = std::max<std::size_t>(n, 4096);
            auto* c = static_cast<Chunk*>(std::malloc(sizeof(Chunk) + cap - 1));
            if (!c) throw std::bad_alloc();
            c->next = head_;
            c->cap  = cap;
            c->used = 0;
            head_   = c;
        }
        char* p = head_->data + head_->used;
        head_->used += n;
        return p;
    }

private:
    struct Chunk {
        Chunk*      next = nullptr;
        std::size_t cap  = 0;
        std::size_t used = 0;
        char        data[1];
    };
    Chunk* head_ = nullptr;
};

template <class T, std::size_t InlineCap>
class RawVec {
    static_assert(std::is_trivially_copyable_v<T>,
                  "RawVec requires trivially copyable elements for memcpy growth");

public:
    RawVec() noexcept = default;
    ~RawVec() { std::free(heap_); }
    RawVec(const RawVec&)            = delete;
    RawVec& operator=(const RawVec&) = delete;

    void push_back(const T& v) {
        if (size_ == cap_) grow();
        data()[size_++] = v;
    }
    void pop_back() noexcept {
        if (size_ > 0) --size_;
    }
    void pop_to(std::size_t new_size) noexcept { size_ = new_size; }
    T&         operator[](std::size_t i) noexcept { return data()[i]; }
    const T&   operator[](std::size_t i) const noexcept { return data()[i]; }
    T&         back() noexcept { return data()[size_ - 1]; }
    std::size_t size() const noexcept { return size_; }
    bool       empty() const noexcept { return size_ == 0; }

private:
    T* data() noexcept { return heap_ ? heap_ : reinterpret_cast<T*>(inline_); }
    const T* data() const noexcept { return heap_ ? heap_ : reinterpret_cast<const T*>(inline_); }

    void grow() {
        const std::size_t next_cap = cap_ * 2;
        auto* next = static_cast<T*>(std::malloc(next_cap * sizeof(T)));
        if (!next) throw std::bad_alloc();
        std::memcpy(next, data(), size_ * sizeof(T));
        std::free(heap_);
        heap_ = next;
        cap_  = next_cap;
    }

    alignas(T) unsigned char inline_[InlineCap * sizeof(T)]{};
    T*          heap_ = nullptr;
    std::size_t size_ = 0;
    std::size_t cap_  = InlineCap;
};

std::uint32_t hex_digit(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return static_cast<std::uint32_t>(ch - '0');
    if (ch >= 'a' && ch <= 'f') return static_cast<std::uint32_t>(ch - 'a' + 10);
    return static_cast<std::uint32_t>(ch - 'A' + 10);
}

std::uint32_t parse_u16_hex(const char* p) noexcept {
    return (hex_digit(p[0]) << 12) | (hex_digit(p[1]) << 8) | (hex_digit(p[2]) << 4) | hex_digit(p[3]);
}

void append_utf8_cp(char*& out, std::uint32_t cp) noexcept {
    if (cp <= 0x7Fu) {
        *out++ = static_cast<char>(cp);
    } else if (cp <= 0x7FFu) {
        *out++ = static_cast<char>(0xC0u | (cp >> 6));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    } else if (cp <= 0xFFFFu) {
        *out++ = static_cast<char>(0xE0u | (cp >> 12));
        *out++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    } else {
        *out++ = static_cast<char>(0xF0u | (cp >> 18));
        *out++ = static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        *out++ = static_cast<char>(0x80u | (cp & 0x3Fu));
    }
}

std::string_view scan_key_or_string(const char*& p, const char* end, bool capture, ScratchArena& arena) {
    ++p;  // skip opening '"'
    const char* const start = p;
    while (p < end) {
        const void* qv = std::memchr(p, '"', static_cast<std::size_t>(end - p));
        if (!qv) {
            p = end;
            return {};
        }
        const char* const q = static_cast<const char*>(qv);
        if (q > start && q[-1] == '\\') {
            std::size_t bs   = 0;
            const char* scan = q;
            while (scan > start && scan[-1] == '\\') {
                --scan;
                ++bs;
            }
            if ((bs & 1u) != 0u) {
                p = q + 1;
                continue;
            }
        }
        p = q + 1;
        if (!capture) return {};
        const std::size_t raw_len = static_cast<std::size_t>(q - start);
        if (!std::memchr(start, '\\', raw_len)) return std::string_view(start, raw_len);
        char* const buf = arena.alloc(raw_len);
        char*       out = buf;
        for (const char* s = start; s < q;) {
            const unsigned char ch = static_cast<unsigned char>(*s++);
            if (ch != '\\') {
                *out++ = static_cast<char>(ch);
                continue;
            }
            const char esc = *s++;
            switch (esc) {
                case '"': *out++ = '"'; break;
                case '\\': *out++ = '\\'; break;
                case '/': *out++ = '/'; break;
                case 'b': *out++ = '\b'; break;
                case 'f': *out++ = '\f'; break;
                case 'n': *out++ = '\n'; break;
                case 'r': *out++ = '\r'; break;
                case 't': *out++ = '\t'; break;
                case 'u': {
                    std::uint32_t cp = parse_u16_hex(s);
                    s += 4;
                    if (cp >= 0xD800u && cp <= 0xDBFFu && s + 6 <= q && s[0] == '\\' && s[1] == 'u') {
                        const std::uint32_t low = parse_u16_hex(s + 2);
                        if (low >= 0xDC00u && low <= 0xDFFFu) {
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                            s += 6;
                        }
                    }
                    append_utf8_cp(out, cp);
                    break;
                }
                default: *out++ = esc; break;
            }
        }
        return std::string_view(buf, static_cast<std::size_t>(out - buf));
    }
    return {};
}

const char* skip_ws(const char* p, const char* end) noexcept {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) ++p;
    return p;
}

void scan_no_duplicate_keys(std::string_view text, void (*on_unsorted_object)() noexcept) {
    using SlowSet      = std::set<std::string_view>;
    using SlowSetAlloc = neojson::detail::pool_allocator<SlowSet>;

    const auto create_slow_set = []() -> SlowSet* {
        SlowSetAlloc alloc;
        SlowSet*     s = alloc.allocate(1);
        try {
            ::new (static_cast<void*>(s)) SlowSet();
        } catch (...) {
            alloc.deallocate(s, 1);
            throw;
        }
        return s;
    };
    const auto destroy_slow_set = [](SlowSet*& s) noexcept {
        if (!s) return;
        s->~SlowSet();
        SlowSetAlloc alloc;
        alloc.deallocate(s, 1);
        s = nullptr;
    };

    struct ObjectFrame {
        bool             sorted_so_far = true;
        bool             has_key       = false;
        std::string_view last_key;
        std::size_t      keys_begin    = 0;
        std::size_t      keys_count    = 0;
        SlowSet*         slow_set      = nullptr;
    };

    struct Frame {
        bool         is_object  = false;
        bool         expect_key = false;  // for object: expecting key (or '}'); for array: ignored
        ObjectFrame  obj;
    };

    struct StackCleanup {
        RawVec<Frame, 32>&                frames;
        const decltype(destroy_slow_set)& destroy;
        ~StackCleanup() {
            for (std::size_t i = 0; i < frames.size(); ++i) {
                if (frames[i].is_object && frames[i].obj.slow_set) {
                    destroy(frames[i].obj.slow_set);
                }
            }
        }
    };

    ScratchArena                 arena;
    RawVec<Frame, 32>            frames;
    RawVec<std::string_view, 64> keys;
    StackCleanup                 cleanup{frames, destroy_slow_set};

    const char*       p   = text.data();
    const char* const end = text.data() + text.size();

    while (p < end) {
        p = skip_ws(p, end);
        if (p >= end) break;

        if (!frames.empty()) {
            Frame& top = frames.back();
            if (top.is_object) {
                if (*p == '}') {
                    destroy_slow_set(top.obj.slow_set);
                    keys.pop_to(top.obj.keys_begin);
                    frames.pop_to(frames.size() - 1);
                    ++p;
                    if (!frames.empty() && frames.back().is_object) frames.back().expect_key = false;
                    continue;
                }
                if (!top.expect_key) {
                    if (*p == ',') {
                        ++p;
                        top.expect_key = true;
                        continue;
                    }
                } else {
                    const std::string_view field = scan_key_or_string(p, end, true, arena);
                    p                            = skip_ws(p, end);
                    if (p < end && *p == ':') ++p;
                    top.expect_key = false;

                    ObjectFrame& obj = top.obj;
                    if (obj.sorted_so_far) {
                        if (!obj.has_key || obj.last_key < field) {
                            obj.last_key = field;
                            obj.has_key  = true;
                            keys.push_back(field);
                            ++obj.keys_count;
                        } else {
                            obj.sorted_so_far = false;
                            if (on_unsorted_object) on_unsorted_object();
                            SlowSet* s   = create_slow_set();
                            obj.slow_set = s;
                            for (std::size_t i = 0; i < obj.keys_count; ++i) {
                                s->insert(keys[obj.keys_begin + i]);
                            }
                            if (!s->insert(field).second) {
                                throw std::invalid_argument(
                                    "Program JSON contains duplicate object field '" + std::string(field) + "'");
                            }
                        }
                    } else {
                        if (!obj.slow_set->insert(field).second) {
                            throw std::invalid_argument(
                                "Program JSON contains duplicate object field '" + std::string(field) + "'");
                        }
                    }
                    p = skip_ws(p, end);
                    if (p >= end) break;
                }
            } else {
                if (*p == ']') {
                    frames.pop_to(frames.size() - 1);
                    ++p;
                    continue;
                }
                if (*p == ',') {
                    ++p;
                    continue;
                }
            }
        }

        const char ch = *p;
        if (ch == '{') {
            Frame f;
            f.is_object      = true;
            f.expect_key     = true;
            f.obj.keys_begin = keys.size();
            frames.push_back(f);
            ++p;
        } else if (ch == '[') {
            Frame f;
            f.is_object = false;
            frames.push_back(f);
            ++p;
        } else if (ch == '"') {
            (void)scan_key_or_string(p, end, false, arena);
        } else {
            while (p < end) {
                const char c = *p;
                if (c == ',' || c == ']' || c == '}' || c == ' ' || c == '\t' || c == '\n' || c == '\r') break;
                ++p;
            }
        }
    }
}

// ---------- Path & Handle Resolution ----------

std::uint8_t clamped_path_depth(const JsonMutPath* path) noexcept {
    return path ? path->depth : 0;
}

void register_path_handle(const std::shared_ptr<JsonMutBox>& box, std::uint8_t depth) noexcept {
    if (box && depth > 0) {
        box->depth_handles[depth].fetch_add(1, std::memory_order_relaxed);
        box->total_path_handles.fetch_add(1, std::memory_order_relaxed);
    }
}

void unregister_path_handle(const std::shared_ptr<JsonMutBox>& box, std::uint8_t depth) noexcept {
    if (box && depth > 0) {
        box->depth_handles[depth].fetch_sub(1, std::memory_order_relaxed);
        box->total_path_handles.fetch_sub(1, std::memory_order_relaxed);
    }
}

std::shared_ptr<const JsonMutPath> extend_path(std::shared_ptr<const JsonMutPath> parent, std::string_view key) {
    auto node    = std::make_shared<JsonMutPath>();
    node->depth  = parent ? static_cast<std::uint8_t>(std::min<std::size_t>(15, parent->depth + 1)) : 1;
    node->parent = std::move(parent);
    node->key    = std::string(key);
    return node;
}

std::shared_ptr<const JsonMutPath> extend_path(std::shared_ptr<const JsonMutPath> parent, std::size_t index) {
    auto node      = std::make_shared<JsonMutPath>();
    node->depth    = parent ? static_cast<std::uint8_t>(std::min<std::size_t>(15, parent->depth + 1)) : 1;
    node->parent   = std::move(parent);
    node->index    = index;
    node->is_index = true;
    return node;
}

struct PathStepsView {
    static constexpr std::size_t kInlineCap = 16;
    const JsonMutPath*           inline_rev[kInlineCap]{};
    std::vector<const JsonMutPath*> heap_steps;
    std::size_t                  count = 0;

    explicit PathStepsView(const JsonMutPath* path) {
        const JsonMutPath* cur = path;
        while (cur && count < kInlineCap) {
            inline_rev[count++] = cur;
            cur                 = cur->parent.get();
        }
        if (cur) {
            heap_steps.assign(inline_rev, inline_rev + count);
            for (; cur; cur = cur->parent.get()) heap_steps.push_back(cur);
            std::reverse(heap_steps.begin(), heap_steps.end());
            count = heap_steps.size();
        }
    }

    const JsonMutPath* step(std::size_t i) const noexcept {
        return heap_steps.empty() ? inline_rev[count - 1 - i] : heap_steps[i];
    }
};

bool steps_equal(const JsonMutPath* a, const JsonMutPath* b) noexcept {
    if (a == b) return true;
    if (a->is_index != b->is_index) return false;
    return a->is_index ? (a->index == b->index) : (a->key == b->key);
}

bool paths_equal(const JsonMutPath* a, const JsonMutPath* b) noexcept {
    while (a && b) {
        if (a == b) return true;
        if (!steps_equal(a, b)) return false;
        a = a->parent.get();
        b = b->parent.get();
    }
    return a == b;
}

bool match_prefix_steps(const JsonMutPath* prefix_path, const PathStepsView& target, std::size_t& matched_len) {
    if (!prefix_path) {
        matched_len = 0;
        return true;
    }
    if (!prefix_path->parent) {
        if (target.count < 1 || !steps_equal(prefix_path, target.step(0))) return false;
        matched_len = 1;
        return true;
    }
    PathStepsView prefix(prefix_path);
    if (prefix.count > target.count) return false;
    for (std::size_t i = 0; i < prefix.count; ++i) {
        if (!steps_equal(prefix.step(i), target.step(i))) return false;
    }
    matched_len = prefix.count;
    return true;
}

const neojson::json* step_const(const neojson::json* cur, const JsonMutPath* s, bool all_native) noexcept {
    if (s->is_index) {
        if (!cur->is_array()) return nullptr;
        if (all_native) {
            const auto* arr = cur->get_ptr<const neojson::json::array_t*>();
            return s->index < arr->size() ? &((*arr)[s->index]) : nullptr;
        }
        if (s->index >= cur->size()) return nullptr;
        return &((*cur)[s->index]);
    }
    if (!cur->is_object()) return nullptr;
    if (all_native) {
        const auto* obj = cur->get_ptr<const neojson::json::object_t*>();
        const auto  it  = obj->find(std::string_view(s->key));
        return it == obj->cend() ? nullptr : &it->second;
    }
    const auto it = cur->find(std::string_view(s->key));
    if (it == cur->cend()) return nullptr;
    return &(*it);
}

neojson::json* step_mutable(neojson::json* cur, const JsonMutPath* s, bool create_missing) {
    if (s->is_index) {
        if (!cur->is_array() || s->index >= cur->size()) return nullptr;
        return &((*cur)[s->index]);
    }
    if (cur->is_null()) {
        if (!create_missing) return nullptr;
        *cur = neojson::json::object();
        (void)cur->get_ptr<neojson::json::object_t*>();
    }
    if (!cur->is_object()) return nullptr;
    if (!create_missing && !cur->contains(std::string_view(s->key))) return nullptr;
    if (auto* map = cur->get_ptr<neojson::json::object_t*>()) {
        return &((*map)[std::string_view(s->key)]);
    }
    return &((*cur)[std::string_view(s->key)]);
}

const neojson::json* follow_const_path(const neojson::json& root, const JsonMutPath* path,
                                       bool all_native) noexcept {
    if (!path) return &root;
    if (!path->parent) return step_const(&root, path, all_native);
    try {
        PathStepsView        steps(path);
        const neojson::json* cur = &root;
        for (std::size_t i = 0; i < steps.count && cur; ++i) {
            cur = step_const(cur, steps.step(i), all_native);
        }
        return cur;
    } catch (...) {
        return nullptr;
    }
}

neojson::json* follow_mutable_path(JsonMutBox& box, const JsonMutPath* path, bool create_missing) {
    neojson::json* cur = &box.root;
    if (!path) return cur;
    if (!path->parent) return step_mutable(cur, path, create_missing);
    PathStepsView steps(path);
    for (std::size_t i = 0; i < steps.count && cur; ++i) {
        cur = step_mutable(cur, steps.step(i), create_missing);
    }
    return cur;
}

bool has_other_handle_at_or_below(const JsonMutBox& box, std::uint8_t min_depth,
                                  std::uint8_t self_depth) noexcept {
    const std::uint32_t all = box.total_path_handles.load(std::memory_order_relaxed);
    if (all <= (self_depth > 0 ? 1u : 0u)) return false;
    std::uint64_t total = 0;
    for (std::size_t d = min_depth; d < box.depth_handles.size(); ++d) {
        total += box.depth_handles[d].load(std::memory_order_relaxed);
    }
    if (self_depth >= min_depth && total > 0) --total;
    return total > 0;
}

std::uint64_t record_replacement_if_aliased(JsonMutBox& box, std::shared_ptr<const JsonMutPath> replaced_path,
                                            neojson::json old_val, std::uint8_t self_depth) {
    const std::uint8_t d = clamped_path_depth(replaced_path.get());
    if (d == 0 || !has_other_handle_at_or_below(box, d, self_depth)) return 0;
    const std::uint64_t new_epoch = box.replace_epoch.load(std::memory_order_relaxed) + 1;
    if (!box.replaced) box.replaced = std::make_unique<std::deque<detail::ReplacedSlot>>();
    box.replaced->push_back(detail::ReplacedSlot{new_epoch, std::move(replaced_path), std::move(old_val)});
    box.replace_epoch.store(new_epoch, std::memory_order_release);
    return new_epoch;
}

neojson::json* resolve_target_in_box(JsonMutBox& box, const JsonMutPath* path, std::uint64_t handle_epoch,
                                     bool create_missing, bool& in_replaced_slot) {
    in_replaced_slot = false;
    if (path && handle_epoch < box.replace_epoch.load(std::memory_order_acquire) && box.replaced) {
        PathStepsView steps(path);
        for (auto& entry : *box.replaced) {
            if (entry.epoch <= handle_epoch) continue;
            std::size_t matched = 0;
            if (!match_prefix_steps(entry.path.get(), steps, matched)) continue;
            in_replaced_slot   = true;
            neojson::json* cur = &entry.old_value;
            for (std::size_t i = matched; i < steps.count && cur; ++i) {
                cur = step_mutable(cur, steps.step(i), create_missing);
            }
            return cur;
        }
    }
    return follow_mutable_path(box, path, create_missing);
}

}  // namespace

namespace detail {

const neojson::json* JsonAccess::resolve_const_full(const json& j, const JsonMutBox*& box_out,
                                                      const JsonImmDoc*& imm_out,
                                                      bool& all_native_out) noexcept {
    box_out        = nullptr;
    imm_out        = nullptr;
    all_native_out = false;
    if (j.doc_id_ == 0) return nullptr;
    const JsonMutBox* box = j.box_raw_.load(std::memory_order_acquire);
    if (box) {
        box_out        = box;
        imm_out        = box->imm.get();
        all_native_out = box->imm ? box->imm->all_native_containers : box->all_native_containers;
        if (is_borrowed_box_view(j)) return static_cast<const neojson::json*>(j.view_node_);
        if (j.path_ && j.handle_epoch_ < box->replace_epoch.load(std::memory_order_acquire) &&
            box->replaced) {
            try {
                PathStepsView steps(j.path_.get());
                for (const auto& entry : *box->replaced) {
                    if (entry.epoch <= j.handle_epoch_) continue;
                    std::size_t matched = 0;
                    if (!match_prefix_steps(entry.path.get(), steps, matched)) continue;
                    const neojson::json* cur = &entry.old_value;
                    for (std::size_t i = matched; i < steps.count && cur; ++i) {
                        cur = step_const(cur, steps.step(i), false);
                    }
                    all_native_out = false;
                    return cur;
                }
            } catch (...) {
                return nullptr;
            }
        }
        const neojson::json* root_ptr =
            box->imm ? (box->imm_root ? box->imm_root : imm_doc_root_value_noexcept(*box->imm)) : &box->root;
        if (!root_ptr) return nullptr;
        return follow_const_path(*root_ptr, j.path_.get(), all_native_out);
    }
    if (j.imm_) {
        imm_out        = j.imm_.get();
        all_native_out = j.imm_->all_native_containers;
        return j.view_node_ ? static_cast<const neojson::json*>(j.view_node_)
                            : imm_doc_root_value_noexcept(*j.imm_);
    }
    all_native_out = j.inline_native_;
    return &inline_slot(j.storage_);
}

const neojson::json* JsonAccess::resolve_const_with_box(const json& j, const JsonMutBox*& box_out) noexcept {
    const JsonImmDoc* ignored_imm    = nullptr;
    bool              ignored_native = false;
    return resolve_const_full(j, box_out, ignored_imm, ignored_native);
}

const neojson::json* JsonAccess::resolve_const(const json& j) noexcept {
    const JsonMutBox* ignored_box    = nullptr;
    const JsonImmDoc* ignored_imm    = nullptr;
    bool              ignored_native = false;
    return resolve_const_full(j, ignored_box, ignored_imm, ignored_native);
}

const JsonMutBox* JsonAccess::resolve_box(const json& j) noexcept {
    return j.box_raw_.load(std::memory_order_acquire);
}

JsonMutBox* JsonAccess::ensure_shared_box(json& j) {
    if (JsonMutBox* b = j.box_raw_.load(std::memory_order_acquire)) return b;
    const neojson::json* pre_imm_root = nullptr;
    if (j.imm_ && !j.view_node_ && (j.imm_->pair_state || j.imm_->builder_state)) {
        pre_imm_root = &imm_doc_root_value(*j.imm_);
    }
    std::lock_guard<std::mutex> lock(promotion_mutex_for(&j));
    if (JsonMutBox* b = j.box_raw_.load(std::memory_order_acquire)) return b;
    auto box = make_json_box();
    if (j.imm_) {
        mark_imm_shared(j.imm_.get());
        box->imm      = j.imm_;
        box->imm_root = j.view_node_ ? static_cast<const neojson::json*>(j.view_node_)
                                     : (pre_imm_root ? pre_imm_root : &imm_doc_root_value(*j.imm_));
    } else {
        const neojson::json& inline_val = inline_slot(j.storage_);
        if (is_nonempty_container(inline_val)) {
            box->root = clone_to_native_tree(inline_val, j.inline_native_);
        } else {
            box->root = copy_leaf_or_empty(inline_val);
        }
        box->all_native_containers = true;
    }
    JsonMutBox* ptr = box.get();
    j.box_          = std::move(box);
    j.box_raw_.store(ptr, std::memory_order_release);
    return ptr;
}

void JsonAccess::set_box_exclusive(json& j, std::shared_ptr<JsonMutBox> b) noexcept {
    JsonMutBox* ptr = b.get();
    j.box_          = std::move(b);
    j.box_raw_.store(ptr, std::memory_order_release);
}

void JsonAccess::clear_box_exclusive(json& j) noexcept {
    j.box_.reset();
    j.box_raw_.store(nullptr, std::memory_order_release);
}

neojson::json* JsonAccess::resolve_mutable(json& j, bool create_missing) {
    if (is_borrowed_box_view(j)) {
        const JsonMutBox*    existing_box    = nullptr;
        const JsonImmDoc*    existing_imm    = nullptr;
        bool                 existing_native = false;
        const neojson::json* existing        = resolve_const_full(j, existing_box, existing_imm, existing_native);
        auto                 box             = make_json_box();
        if (existing) {
            if (existing_box && existing_box->has_raw) {
                JsonBuilder b;
                json        cloned = std::move(b).finish(b.copy(JsonNode(existing, existing_box, existing_native)));
                j                  = std::move(cloned);
                return resolve_mutable(j, create_missing);
            }
            if (is_nonempty_container(*existing)) {
                box->root = clone_to_native_tree(*existing, existing_native);
            } else {
                box->root = existing->is_object()
                                ? neojson::json::object()
                                : (existing->is_array() ? neojson::json::array()
                                                        : neojson::json(*existing));
            }
        }
        box->all_native_containers = true;
        unregister_path_handle(j.box_, j.path_depth_);
        j.imm_.reset();
        set_box_exclusive(j, std::move(box));
        j.path_.reset();
        j.path_depth_           = 0;
        j.handle_epoch_         = 0;
        j.view_node_            = nullptr;
        j.is_subview_           = false;
        j.write_through_assign_ = false;
        j.inline_native_        = true;
        j.doc_id_               = next_doc_id();
        inline_slot(j.storage_) = neojson::json();
        return &j.box_->root;
    }
    if (JsonMutBox* b = j.box_raw_.load(std::memory_order_acquire)) {
        j.imm_.reset();
        j.view_node_     = nullptr;
        j.inline_native_ = true;
        if (j.is_subview_) {
            j.is_subview_ = false;
            j.doc_id_     = next_doc_id();
        }
        detach_box_imm(*b);
        inline_slot(j.storage_) = neojson::json();
        bool           ignored_in_slot = false;
        neojson::json* target =
            resolve_target_in_box(*b, j.path_.get(), j.handle_epoch_, create_missing, ignored_in_slot);
        if (!target) return nullptr;
        if (j.doc_id_ == 0) j.doc_id_ = next_doc_id();
        return target;
    }
    if (j.imm_) {
        auto box = make_json_box();
        if (!j.is_subview_ && !j.view_node_ && !j.imm_->pair_state && !j.imm_->builder_state &&
            !j.imm_->shared_ever.load(std::memory_order_acquire)) {
            box->root                  = std::move(const_cast<JsonImmDoc*>(j.imm_.get())->value);
            box->all_native_containers = j.imm_->all_native_containers;
        } else {
            const neojson::json& src   = j.view_node_ ? *static_cast<const neojson::json*>(j.view_node_)
                                                      : imm_doc_root_value(*j.imm_);
            box->root                  = clone_to_native_tree(src, j.imm_->all_native_containers);
            box->all_native_containers = true;
        }
        j.imm_.reset();
        j.view_node_ = nullptr;
        set_box_exclusive(j, std::move(box));
        j.path_depth_           = 0;
        j.handle_epoch_         = 0;
        j.write_through_assign_ = false;
        j.inline_native_        = true;
        if (j.is_subview_) {
            j.is_subview_ = false;
            j.doc_id_     = next_doc_id();
        } else if (j.doc_id_ == 0) {
            j.doc_id_ = next_doc_id();
        }
        return &j.box_->root;
    }
    auto box = make_json_box();
    box->root = std::move(inline_slot(j.storage_));
    if (!j.inline_native_ && is_nonempty_container(box->root)) {
        detach_containers_keeping_strings(box->root);
    }
    box->all_native_containers = true;
    inline_slot(j.storage_)     = neojson::json();
    set_box_exclusive(j, std::move(box));
    j.path_depth_           = 0;
    j.handle_epoch_         = 0;
    j.write_through_assign_ = false;
    j.inline_native_        = true;
    if (j.is_subview_) {
        j.is_subview_ = false;
        j.doc_id_     = next_doc_id();
    } else if (j.doc_id_ == 0) {
        j.doc_id_ = next_doc_id();
    }
    return &j.box_->root;
}

neojson::json* JsonAccess::resolve_direct_mutable(json& j, bool create_missing) {
    if (!j.box_raw_.load(std::memory_order_acquire) && !j.view_node_ && !j.is_subview_ && !j.path_) {
        if (j.imm_ && !j.imm_->pair_state && !j.imm_->builder_state &&
            !j.imm_->shared_ever.load(std::memory_order_acquire)) {
            j.inline_native_        = j.imm_->all_native_containers;
            inline_slot(j.storage_) = std::move(const_cast<JsonImmDoc*>(j.imm_.get())->value);
            j.imm_.reset();
        }
        if (!j.imm_) {
            if (j.doc_id_ == 0) {
                if (!create_missing) return nullptr;
                j.doc_id_ = next_doc_id();
            }
            return &inline_slot(j.storage_);
        }
    }
    return resolve_mutable(j, create_missing);
}

json JsonAccess::make_standalone(neojson::json value) {
    json out;
    inline_slot(out.storage_).~json();
    ::new (out.storage_) neojson::json(std::move(value));
    out.doc_id_ = next_doc_id();
    return out;
}

json JsonAccess::make_owned_value(neojson::json value, bool all_native) {
    if (!is_nonempty_container(value)) {
        return make_standalone(copy_leaf_or_empty(value));
    }
    json out;
    out.imm_    = make_imm_doc(std::move(value), all_native);
    out.doc_id_ = next_doc_id();
    return out;
}

json JsonAccess::make_subview(const neojson::json& value, std::uint64_t doc_id) {
    neojson::json copied = is_nonempty_container(value) ? neojson::json(value) : copy_leaf_or_empty(value);
    json          out;
    inline_slot(out.storage_).~json();
    ::new (out.storage_) neojson::json(std::move(copied));
    out.inline_native_ = !is_nonempty_container(inline_slot(out.storage_));
    out.doc_id_        = doc_id ? doc_id : next_doc_id();
    out.is_subview_    = true;
    return out;
}

json JsonAccess::make_subview_from_owner(const neojson::json& child, std::uint64_t doc_id,
                                         const std::shared_ptr<const JsonImmDoc>& imm) {
    if (!is_nonempty_container(child)) {
        neojson::json copied = copy_leaf_or_empty(child);
        json          out;
        inline_slot(out.storage_).~json();
        ::new (out.storage_) neojson::json(std::move(copied));
        out.inline_native_ = true;
        out.doc_id_        = doc_id ? doc_id : next_doc_id();
        out.is_subview_    = true;
        return out;
    }
    if (!imm) {
        return make_subview(child, doc_id);
    }
    mark_imm_shared(imm.get());
    json out;
    out.imm_        = imm;
    out.view_node_  = const_cast<void*>(static_cast<const void*>(&child));
    out.doc_id_     = doc_id ? doc_id : next_doc_id();
    out.is_subview_ = true;
    return out;
}

json JsonAccess::make_path_handle(std::shared_ptr<JsonMutBox> box, std::shared_ptr<const JsonMutPath> path,
                                  std::uint64_t doc_id, std::uint64_t handle_epoch, bool write_through_assign) {
    json out;
    set_box_exclusive(out, std::move(box));
    out.path_                 = std::move(path);
    out.doc_id_               = doc_id;
    out.handle_epoch_         = handle_epoch;
    out.path_depth_           = clamped_path_depth(out.path_.get());
    out.write_through_assign_ = write_through_assign;
    register_path_handle(out.box_, out.path_depth_);
    return out;
}

}  // namespace detail

namespace detail {

JsonMutBox* JsonAccess::clone_node_for_box(const JsonNode& src, JsonMutBox& dst_box, neojson::json& dst_val) {
    if (!src.is_valid()) {
        dst_val = neojson::json();
        return &dst_box;
    }
    if (src.is_raw()) {
        dst_box.has_raw = true;
        if (!dst_box.raw_texts) dst_box.raw_texts = std::make_unique<std::deque<std::string>>();
        const std::uint64_t id = static_cast<std::uint64_t>(dst_box.raw_texts->size());
        dst_box.raw_texts->emplace_back(src.as_raw());
        dst_val = neojson::json(make_raw_sentinel(&dst_box, id));
        return &dst_box;
    }
    if (is_tagged_builder_node(src.raw_)) {
        dst_val = materialize_builder_node(untag_builder_node(src.raw_), &dst_box);
        if (!src.all_native_ && is_nonempty_container(dst_val)) {
            dst_val = clone_to_native_tree(dst_val, false);
        }
        return &dst_box;
    }
    if (!src.box_ || !src.box_->has_raw) {
        if (is_nonempty_container(*static_cast<const neojson::json*>(src.identity()))) {
            dst_val = clone_to_native_tree(*static_cast<const neojson::json*>(src.identity()),
                                           src.all_native_);
        } else {
            dst_val = neojson::json(*static_cast<const neojson::json*>(src.identity()));
        }
        return &dst_box;
    }
    JsonBuilder      b;
    JsonBuilderNode* bn = b.copy(src);
    dst_val             = materialize_builder_node(bn, &dst_box);
    if (!src.all_native_ && is_nonempty_container(dst_val)) {
        detach_containers_keeping_strings(dst_val);
    }
    return &dst_box;
}

JsonNode JsonAccess::alloc_pool_node(json& owner, neojson::json val) {
    if (!owner.box_raw_.load(std::memory_order_acquire) || owner.box_->imm) {
        (void)JsonTree::mutable_root(owner);
    }
    if (!owner.box_->pool) owner.box_->pool = std::make_unique<std::deque<neojson::json>>();
    owner.box_->pool->push_back(std::move(val));
    return JsonNode(&owner.box_->pool->back(), owner.box_.get(), true);
}

}  // namespace detail

namespace {

using detail::JsonBuilderNode;
using detail::JsonMutBox;
using detail::JsonNode;

// ---------- Golden Dump Serialization (exact yyjson parity) ----------

void append_dump_double(std::string& out, double d) {
    if (d == 0.0) {
        out += std::signbit(d) ? "-0.0" : "0.0";
        return;
    }
    if (std::signbit(d)) {
        out.push_back('-');
        d = -d;
    }
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof(buf), d, std::chars_format::scientific);
    const char* const epos =
        static_cast<const char*>(std::memchr(buf, 'e', static_cast<std::size_t>(res.ptr - buf)));
    char digits[32];
    int  sig_len = 0;
    for (const char* p = buf; p < epos; ++p) {
        if (*p != '.') digits[sig_len++] = *p;
    }
    int               exp10     = 0;
    const char* const exp_start = epos + 1 + (epos + 1 < res.ptr && epos[1] == '+' ? 1 : 0);
    std::from_chars(exp_start, res.ptr, exp10);
    const int dot_ofs = exp10 + 1;
    if (-6 < dot_ofs && dot_ofs <= 21) {
        if (dot_ofs <= 0) {
            out += "0.";
            out.append(static_cast<std::size_t>(-dot_ofs), '0');
            out.append(digits, static_cast<std::size_t>(sig_len));
        } else if (dot_ofs >= sig_len) {
            out.append(digits, static_cast<std::size_t>(sig_len));
            out.append(static_cast<std::size_t>(dot_ofs - sig_len), '0');
            out += ".0";
        } else {
            out.append(digits, static_cast<std::size_t>(dot_ofs));
            out.push_back('.');
            out.append(digits + dot_ofs, static_cast<std::size_t>(sig_len - dot_ofs));
        }
    } else {
        out.push_back(digits[0]);
        if (sig_len > 1) {
            out.push_back('.');
            out.append(digits + 1, static_cast<std::size_t>(sig_len - 1));
        }
        out.push_back('e');
        if (exp10 < 0) {
            out.push_back('-');
            exp10 = -exp10;
        }
        char       ebuf[16];
        const auto eres = std::to_chars(ebuf, ebuf + sizeof(ebuf), exp10);
        out.append(ebuf, eres.ptr);
    }
}

constexpr std::uint64_t kDumpByteOnes  = 0x0101010101010101ULL;
constexpr std::uint64_t kDumpByteHighs = 0x8080808080808080ULL;

inline bool dump_has_zero_byte(std::uint64_t word) noexcept {
    return ((word - kDumpByteOnes) & ~word & kDumpByteHighs) != 0;
}

inline bool dump_needs_escape(unsigned char byte) noexcept {
    return byte < 0x20u || byte == '"' || byte == '\\';
}

constexpr std::array<std::uint8_t, 256> make_dump_plain_ascii_stop_lut() noexcept {
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < 0x20u; ++i) lut[i] = 1;
    lut[static_cast<unsigned char>('"')]  = 1;
    lut[static_cast<unsigned char>('\\')] = 1;
    for (std::size_t i = 0x80u; i < 256u; ++i) lut[i] = 1;
    return lut;
}

constexpr std::array<std::uint8_t, 256> kDumpPlainAsciiStop = make_dump_plain_ascii_stop_lut();

inline std::size_t dump_plain_ascii_prefix(std::string_view value) noexcept {
    const char* const p     = value.data();
    const std::size_t n     = value.size();
    std::size_t       count = 0;
    if (n < 16) {
        while (count < n && kDumpPlainAsciiStop[static_cast<unsigned char>(p[count])] == 0) ++count;
        return count;
    }
#if defined(NEOGRAPH_JSON_HAS_SSE2)
    const __m128i v_20     = _mm_set1_epi8(0x20);
    const __m128i v_quote  = _mm_set1_epi8('"');
    const __m128i v_bslash = _mm_set1_epi8('\\');
    while (n - count >= 32) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count + 16));
        const __m128i h0 = _mm_or_si128(
            _mm_cmplt_epi8(v0, v_20),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const __m128i h1 = _mm_or_si128(
            _mm_cmplt_epi8(v1, v_20),
            _mm_or_si128(_mm_cmpeq_epi8(v1, v_quote), _mm_cmpeq_epi8(v1, v_bslash)));
        if (_mm_movemask_epi8(_mm_or_si128(h0, h1)) != 0) {
            const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
            if (m0 != 0) return count + ctz32(m0);
            const unsigned m1 = static_cast<unsigned>(_mm_movemask_epi8(h1));
            return count + 16 + ctz32(m1);
        }
        count += 32;
    }
    if (n - count >= 16) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i h0 = _mm_or_si128(
            _mm_cmplt_epi8(v0, v_20),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
        if (m0 != 0) return count + ctz32(m0);
        count += 16;
    }
#elif defined(NEOGRAPH_JSON_HAS_NEON) && defined(__aarch64__)
    const int8x16_t  v_20     = vdupq_n_s8(0x20);
    const uint8x16_t v_quote  = vdupq_n_u8('"');
    const uint8x16_t v_bslash = vdupq_n_u8('\\');
    while (n - count >= 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + count));
        const uint8x16_t hit = vorrq_u8(
            vcltq_s8(vreinterpretq_s8_u8(v), v_20),
            vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bslash)));
        if (vmaxvq_u8(hit) != 0) break;
        count += 16;
    }
#else
    while (n - count >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, p + count, sizeof(word));
        const bool control = ((word - 0x2020202020202020ULL) & ~word & kDumpByteHighs) != 0;
        if ((word & kDumpByteHighs) != 0 || control ||
            dump_has_zero_byte(word ^ 0x2222222222222222ULL) ||
            dump_has_zero_byte(word ^ 0x5c5c5c5c5c5c5c5cULL)) {
            break;
        }
        count += sizeof(word);
    }
#endif
    while (count < n && kDumpPlainAsciiStop[static_cast<unsigned char>(p[count])] == 0) ++count;
    return count;
}

inline std::size_t dump_ascii_prefix(std::string_view value) noexcept {
    std::size_t count = 0;
    while (value.size() - count >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, value.data() + count, sizeof(word));
        if (word & kDumpByteHighs) break;
        count += sizeof(word);
    }
    while (count < value.size() && static_cast<unsigned char>(value[count]) < 0x80u) ++count;
    return count;
}

inline std::size_t try_utf8_prefix_len(std::string_view value, std::size_t index) noexcept {
    const auto byte_at = [&value](std::size_t offset) noexcept {
        return static_cast<unsigned char>(value[offset]);
    };
    const auto is_cont = [&byte_at, &value](std::size_t offset) noexcept {
        return offset < value.size() && (byte_at(offset) & 0xc0u) == 0x80u;
    };
    const auto lead = byte_at(index);
    if (lead < 0x80u) return dump_ascii_prefix(value.substr(index));
    if (lead >= 0xc2u && lead <= 0xdfu) return is_cont(index + 1) ? 2 : 0;
    if (lead == 0xe0u) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0xa0u || byte_at(index + 1) > 0xbfu) return 0;
        return is_cont(index + 2) ? 3 : 0;
    }
    if ((lead >= 0xe1u && lead <= 0xecu) || (lead >= 0xeeu && lead <= 0xefu)) {
        return (is_cont(index + 1) && is_cont(index + 2)) ? 3 : 0;
    }
    if (lead == 0xedu) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x80u || byte_at(index + 1) > 0x9fu) return 0;
        return is_cont(index + 2) ? 3 : 0;
    }
    if (lead == 0xf0u) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x90u || byte_at(index + 1) > 0xbfu) return 0;
        return (is_cont(index + 2) && is_cont(index + 3)) ? 4 : 0;
    }
    if (lead >= 0xf1u && lead <= 0xf3u) {
        return (is_cont(index + 1) && is_cont(index + 2) && is_cont(index + 3)) ? 4 : 0;
    }
    if (lead == 0xf4u) {
        if (index + 1 >= value.size() || byte_at(index + 1) < 0x80u || byte_at(index + 1) > 0x8fu) return 0;
        return (is_cont(index + 2) && is_cont(index + 3)) ? 4 : 0;
    }
    return 0;
}

void append_dump_string_escaped_valid(std::string& out, std::string_view sv) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    out.push_back('"');
    std::size_t written = 0;
    std::size_t index   = 0;
    while (index < sv.size()) {
        index += dump_plain_ascii_prefix(sv.substr(index));
        if (index == sv.size()) break;
        const auto c = static_cast<unsigned char>(sv[index]);
        if (c >= 0x80u) {
            index += dump_ascii_prefix(sv.substr(index + 1)) + 1;
            continue;
        }
        out.append(sv.data() + written, index - written);
        written = ++index;
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                out += "\\u00";
                out.push_back(kHex[c >> 4]);
                out.push_back(kHex[c & 0x0Fu]);
                break;
        }
    }
    out.append(sv.data() + written, sv.size() - written);
    out.push_back('"');
}

void append_dump_string(std::string& out, std::string_view sv) {
    static constexpr char kHex[]    = "0123456789ABCDEF";
    const std::size_t     orig_size = out.size();
    out.push_back('"');
    std::size_t written = 0;
    std::size_t index   = 0;
    while (index < sv.size()) {
        index += dump_plain_ascii_prefix(sv.substr(index));
        if (index == sv.size()) break;
        const auto c = static_cast<unsigned char>(sv[index]);
        if (c >= 0x80u) {
            const std::size_t adv = try_utf8_prefix_len(sv, index);
            if (adv == 0) {
                out.resize(orig_size);
                const std::string sanitized = detail::replace_invalid_utf8(sv);
                append_dump_string_escaped_valid(out, sanitized);
                return;
            }
            index += adv;
            continue;
        }
        out.append(sv.data() + written, index - written);
        written = ++index;
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                out += "\\u00";
                out.push_back(kHex[c >> 4]);
                out.push_back(kHex[c & 0x0Fu]);
                break;
        }
    }
    out.append(sv.data() + written, sv.size() - written);
    out.push_back('"');
}

void append_indent(std::string& out, std::size_t level) {
    out.push_back('\n');
    out.append(level * 4, ' ');
}

template <bool kAllNative, bool kHasRaw>
bool append_dump_value(std::string& out, const neojson::json& v, const JsonMutBox* box, bool pretty,
                       std::size_t depth) {
    using vt = neojson::json::value_t;
    switch (v.type()) {
        case vt::null: out += "null"; return true;
        case vt::boolean: out += (*v.get_ptr<const bool*>()) ? "true" : "false"; return true;
        case vt::number_unsigned: {
            char       buf[32];
            const auto res = std::to_chars(buf, buf + sizeof(buf), *v.get_ptr<const std::uint64_t*>());
            out.append(buf, res.ptr);
            return true;
        }
        case vt::number_integer: {
            char       buf[32];
            const auto res = std::to_chars(buf, buf + sizeof(buf), *v.get_ptr<const std::int64_t*>());
            out.append(buf, res.ptr);
            return true;
        }
        case vt::number_float: {
            const double d = *v.get_ptr<const double*>();
            if (!std::isfinite(d)) return false;
            append_dump_double(out, d);
            return true;
        }
        case vt::string: {
            if constexpr (kHasRaw) {
                std::string_view raw_sv;
                if (try_decode_raw(&v, box, raw_sv)) {
                    out.append(raw_sv);
                    return true;
                }
            }
            append_dump_string(out, *v.get_ptr<const std::string*>());
            return true;
        }
        case vt::array: {
            if (v.empty()) {
                out += "[]";
                return true;
            }
            out.push_back('[');
            bool first = true;
            if constexpr (kAllNative) {
                const auto* arr = v.get_ptr<const neojson::json::array_t*>();
                for (const auto& el : *arr) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (pretty) append_indent(out, depth + 1);
                    if (!append_dump_value<kAllNative, kHasRaw>(out, el, box, pretty, depth + 1)) return false;
                }
            } else {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (pretty) append_indent(out, depth + 1);
                    if (!append_dump_value<kAllNative, kHasRaw>(out, *it, box, pretty, depth + 1)) return false;
                }
            }
            if (pretty) append_indent(out, depth);
            out.push_back(']');
            return true;
        }
        case vt::object: {
            if (v.empty()) {
                out += "{}";
                return true;
            }
            out.push_back('{');
            bool first = true;
            if constexpr (kAllNative) {
                const auto* obj = v.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (pretty) append_indent(out, depth + 1);
                    append_dump_string(out, kv.first);
                    out.push_back(':');
                    if (pretty) out.push_back(' ');
                    if (!append_dump_value<kAllNative, kHasRaw>(out, kv.second, box, pretty, depth + 1)) {
                        return false;
                    }
                }
            } else {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    if (!first) out.push_back(',');
                    first = false;
                    if (pretty) append_indent(out, depth + 1);
                    append_dump_string(out, it.key());
                    out.push_back(':');
                    if (pretty) out.push_back(' ');
                    if (!append_dump_value<kAllNative, kHasRaw>(out, it.value(), box, pretty, depth + 1)) {
                        return false;
                    }
                }
            }
            if (pretty) append_indent(out, depth);
            out.push_back('}');
            return true;
        }
        default: return false;
    }
}

// ---------- Iterative Node Equality & Memory Accounting ----------

bool scalar_node_equal(const neojson::json& a, const JsonMutBox* abox,
                       const neojson::json& b, const JsonMutBox* bbox) noexcept {
    std::string_view raw_a;
    std::string_view raw_b;
    const bool       a_raw = try_decode_raw(&a, abox, raw_a);
    const bool       b_raw = try_decode_raw(&b, bbox, raw_b);
    if (a_raw || b_raw) return a_raw && b_raw && raw_a == raw_b;

    using vt = neojson::json::value_t;
    const vt ta = a.type();
    const vt tb = b.type();
    if (ta == vt::number_integer || ta == vt::number_unsigned) {
        if (tb != vt::number_integer && tb != vt::number_unsigned) return false;
        if (ta == tb) {
            return ta == vt::number_unsigned
                       ? *a.get_ptr<const std::uint64_t*>() == *b.get_ptr<const std::uint64_t*>()
                       : *a.get_ptr<const std::int64_t*>() == *b.get_ptr<const std::int64_t*>();
        }
        const std::int64_t  sa = (ta == vt::number_integer) ? *a.get_ptr<const std::int64_t*>()
                                                            : *b.get_ptr<const std::int64_t*>();
        const std::uint64_t ua = (ta == vt::number_unsigned) ? *a.get_ptr<const std::uint64_t*>()
                                                             : *b.get_ptr<const std::uint64_t*>();
        return sa >= 0 && static_cast<std::uint64_t>(sa) == ua;
    }
    if (ta != tb) return false;
    switch (ta) {
        case vt::null: return true;
        case vt::boolean: return *a.get_ptr<const bool*>() == *b.get_ptr<const bool*>();
        case vt::number_float: return *a.get_ptr<const double*>() == *b.get_ptr<const double*>();
        case vt::string: return *a.get_ptr<const std::string*>() == *b.get_ptr<const std::string*>();
        default: return false;
    }
}

bool nodes_equal_iterative(const neojson::json* a, const JsonMutBox* abox,
                           const neojson::json* b, const JsonMutBox* bbox) {
    struct Pair {
        const neojson::json* lhs;
        const neojson::json* rhs;
    };
    std::vector<Pair> work;
    work.push_back({a, b});
    using vt = neojson::json::value_t;
    while (!work.empty()) {
        const Pair cur = work.back();
        work.pop_back();
        const neojson::json& l = *cur.lhs;
        const neojson::json& r = *cur.rhs;
        if (&l == &r && abox == bbox) continue;
        std::string_view rl;
        std::string_view rr;
        if (try_decode_raw(&l, abox, rl) || try_decode_raw(&r, bbox, rr)) {
            if (!scalar_node_equal(l, abox, r, bbox)) return false;
            continue;
        }
        const vt tl = l.type();
        const vt tr = r.type();
        if (tl == vt::array) {
            if (tr != vt::array || l.size() != r.size()) return false;
            auto itl = l.cbegin();
            auto itr = r.cbegin();
            for (; itl != l.cend(); ++itl, ++itr) work.push_back({&(*itl), &(*itr)});
        } else if (tl == vt::object) {
            if (tr != vt::object || l.size() != r.size()) return false;
            for (auto itl = l.cbegin(); itl != l.cend(); ++itl) {
                const auto itr = r.find(std::string_view(itl.key()));
                if (itr == r.cend()) return false;
                work.push_back({&itl.value(), &(*itr)});
            }
        } else {
            if (!scalar_node_equal(l, abox, r, bbox)) return false;
        }
    }
    return true;
}

std::size_t estimate_subtree_bytes(const neojson::json& root, const JsonMutBox* box) noexcept {
    std::size_t                        total = 0;
    std::vector<const neojson::json*>  stack;
    stack.push_back(&root);
    while (!stack.empty()) {
        const neojson::json* cur = stack.back();
        stack.pop_back();
        total += JsonTree::kNodeStorageBytes;
        std::string_view raw_sv;
        if (try_decode_raw(cur, box, raw_sv)) {
            total += raw_sv.size() + 1;
            continue;
        }
        using vt = neojson::json::value_t;
        switch (cur->type()) {
            case vt::string:
                total += cur->get_ptr<const std::string*>()->size() + 1;
                break;
            case vt::array:
                for (auto it = cur->cbegin(); it != cur->cend(); ++it) stack.push_back(&(*it));
                break;
            case vt::object:
                for (auto it = cur->cbegin(); it != cur->cend(); ++it) {
                    total += JsonTree::kNodeStorageBytes + it.key().size() + 1;
                    stack.push_back(&it.value());
                }
                break;
            default: break;
        }
    }
    return total;
}

NEOGRAPH_FORCE_INLINE neojson::json materialize_borrowed_neojson(const neojson::json& v, bool all_native) {
    if (!is_nonempty_container(v)) return copy_leaf_or_empty(v);
    if (all_native || is_small_container_tree(v)) return clone_to_native_tree(v, all_native);
    return neojson::json(v);
}

NEOGRAPH_FORCE_INLINE neojson::json materialize_leaf(const JsonBuilderNode* node, JsonMutBox* target_box) {
    if (!node) return neojson::json();
    switch (node->kind) {
        case JsonBuilderNode::Kind::Null: return neojson::json();
        case JsonBuilderNode::Kind::Bool: return neojson::json(node->b);
        case JsonBuilderNode::Kind::Unsigned: return neojson::json(node->u);
        case JsonBuilderNode::Kind::Signed: return neojson::json(node->s);
        case JsonBuilderNode::Kind::Real: return neojson::json(node->r);
        case JsonBuilderNode::Kind::String: return neojson::json(node->sv);
        case JsonBuilderNode::Kind::RawText: {
            if (!target_box) return neojson::json(node->sv);
            target_box->has_raw = true;
            if (!target_box->raw_texts) target_box->raw_texts = std::make_unique<std::deque<std::string>>();
            const std::uint64_t id = static_cast<std::uint64_t>(target_box->raw_texts->size());
            target_box->raw_texts->emplace_back(node->sv);
            return neojson::json(make_raw_sentinel(target_box, id));
        }
        case JsonBuilderNode::Kind::OwnedJson:
            return is_nonempty_container(node->owned) ? neojson::json(node->owned)
                                                      : copy_leaf_or_empty(node->owned);
        case JsonBuilderNode::Kind::BorrowedImm:
            return node->borrowed.jptr ? materialize_borrowed_neojson(*node->borrowed.jptr, node->borrowed.all_native)
                                       : neojson::json();
        default: return neojson::json();
    }
}

neojson::json materialize_builder_iterative(const JsonBuilderNode* root, JsonMutBox* target_box) {
    while (root && root->kind == JsonBuilderNode::Kind::BorrowedImm) {
        if (!root->borrowed.bnode) {
            return root->borrowed.jptr
                       ? materialize_borrowed_neojson(*root->borrowed.jptr, root->borrowed.all_native)
                       : neojson::json();
        }
        root = root->borrowed.bnode;
    }
    if (!root) return neojson::json();
    if (root->kind != JsonBuilderNode::Kind::Array && root->kind != JsonBuilderNode::Kind::Object) {
        return materialize_leaf(root, target_box);
    }
    struct MatFrame {
        neojson::json                  value;
        neojson::json::object_t*       obj_map        = nullptr;
        neojson::json::array_t*        arr_vec        = nullptr;
        const JsonBuilderNode::Item*   arr_cur        = nullptr;
        const JsonBuilderNode::Member* obj_cur        = nullptr;
        std::string_view               pending_key;
        std::uint64_t                  seen_bloom     = 0;
        bool                           may_have_index = false;
        bool                           is_object      = false;
    };
    struct MatFrameStack {
        enum : std::size_t { kInlineCap = 8 };
        alignas(MatFrame) unsigned char inline_buf[kInlineCap * sizeof(MatFrame)];
        std::size_t           inline_size = 0;
        std::vector<MatFrame> overflow;

        MatFrameStack() = default;
        MatFrameStack(const MatFrameStack&) = delete;
        MatFrameStack& operator=(const MatFrameStack&) = delete;

        ~MatFrameStack() noexcept {
            overflow.clear();
            while (inline_size > 0) pop_back();
        }

        bool empty() const noexcept { return inline_size == 0; }

        MatFrame& back() noexcept {
            if (!overflow.empty()) return overflow.back();
            return *std::launder(reinterpret_cast<MatFrame*>(inline_buf) + (inline_size - 1));
        }

        void push_back(MatFrame&& f) {
            if (inline_size < kInlineCap) {
                ::new (static_cast<void*>(inline_buf + inline_size * sizeof(MatFrame))) MatFrame(std::move(f));
                ++inline_size;
            } else {
                overflow.push_back(std::move(f));
            }
        }

        void pop_back() noexcept {
            if (!overflow.empty()) {
                overflow.pop_back();
            } else if (inline_size > 0) {
                --inline_size;
                std::launder(reinterpret_cast<MatFrame*>(inline_buf) + inline_size)->~MatFrame();
            }
        }
    };
    const auto make_frame = [](const JsonBuilderNode* n) {
        MatFrame f;
        if (n->kind == JsonBuilderNode::Kind::Array) {
            f.value = neojson::json::array();
            if (n->arr.count > 0) {
                f.arr_vec = f.value.get_ptr<neojson::json::array_t*>();
                f.arr_vec->reserve(n->arr.count);
            }
            f.arr_cur = n->arr.head;
        } else {
            f.is_object = true;
            f.value     = neojson::json::object();
            if (n->obj.count > 0) {
                f.obj_map = f.value.get_ptr<neojson::json::object_t*>();
                f.obj_map->reserve_vector_only(n->obj.count);
            }
            f.obj_cur = n->obj.head;
        }
        return f;
    };

    MatFrameStack stack;
    stack.push_back(make_frame(root));

    neojson::json completed;
    bool          has_completed = false;

    while (!stack.empty()) {
        MatFrame& top = stack.back();
        if (has_completed) {
            if (top.is_object) {
                insert_unique_or_set(top.obj_map, top.seen_bloom, top.may_have_index, top.pending_key,
                                     std::move(completed));
            } else {
                top.arr_vec->push_back(std::move(completed));
            }
            has_completed = false;
        }
        const JsonBuilderNode* next_child = nullptr;
        if (top.is_object) {
            if (top.obj_cur) {
                top.pending_key = top.obj_cur->name;
                next_child      = top.obj_cur->value;
                top.obj_cur     = top.obj_cur->next;
            }
        } else {
            if (top.arr_cur) {
                next_child  = top.arr_cur->value;
                top.arr_cur = top.arr_cur->next;
            }
        }
        if (!next_child) {
            completed     = std::move(top.value);
            has_completed = true;
            stack.pop_back();
            continue;
        }
        while (next_child && next_child->kind == JsonBuilderNode::Kind::BorrowedImm &&
               next_child->borrowed.bnode) {
            next_child = next_child->borrowed.bnode;
        }
        if (!next_child || (next_child->kind != JsonBuilderNode::Kind::Array &&
                            next_child->kind != JsonBuilderNode::Kind::Object)) {
            neojson::json leaf = materialize_leaf(next_child, target_box);
            if (top.is_object) {
                insert_unique_or_set(top.obj_map, top.seen_bloom, top.may_have_index, top.pending_key,
                                     std::move(leaf));
            } else {
                top.arr_vec->push_back(std::move(leaf));
            }
            continue;
        }
        stack.push_back(make_frame(next_child));
    }
    return completed;
}

neojson::json materialize_builder_rec(const JsonBuilderNode* node, JsonMutBox* target_box, std::size_t depth) {
    while (node && node->kind == JsonBuilderNode::Kind::BorrowedImm) {
        if (!node->borrowed.bnode) {
            return node->borrowed.jptr
                       ? materialize_borrowed_neojson(*node->borrowed.jptr, node->borrowed.all_native)
                       : neojson::json();
        }
        node = node->borrowed.bnode;
    }
    if (!node) return neojson::json();
    if (node->kind != JsonBuilderNode::Kind::Array && node->kind != JsonBuilderNode::Kind::Object) {
        return materialize_leaf(node, target_box);
    }
    if (depth >= 32) return materialize_builder_iterative(node, target_box);
    if (node->kind == JsonBuilderNode::Kind::Array) {
        neojson::json arr = neojson::json::array();
        if (node->arr.count > 0) {
            auto* vec = arr.get_ptr<neojson::json::array_t*>();
            vec->reserve(node->arr.count);
            for (const JsonBuilderNode::Item* it = node->arr.head; it; it = it->next) {
                const JsonBuilderNode* ch = it->value;
                vec->push_back((!ch || (ch->kind != JsonBuilderNode::Kind::Array &&
                                        ch->kind != JsonBuilderNode::Kind::Object &&
                                        ch->kind != JsonBuilderNode::Kind::BorrowedImm))
                                   ? materialize_leaf(ch, target_box)
                                   : materialize_builder_rec(ch, target_box, depth + 1));
            }
        }
        return arr;
    }
    neojson::json obj = neojson::json::object();
    if (node->obj.count > 0) {
        auto* map = obj.get_ptr<neojson::json::object_t*>();
        map->reserve_vector_only(node->obj.count);
        for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
            const JsonBuilderNode* ch = cur->value;
            neojson::json          val =
                (!ch || (ch->kind != JsonBuilderNode::Kind::Array &&
                         ch->kind != JsonBuilderNode::Kind::Object &&
                         ch->kind != JsonBuilderNode::Kind::BorrowedImm))
                    ? materialize_leaf(ch, target_box)
                    : materialize_builder_rec(ch, target_box, depth + 1);
            map->emplace_back_unindexed(cur->name, std::move(val));
        }
    }
    return obj;
}

neojson::json materialize_builder_node(const JsonBuilderNode* root, JsonMutBox* target_box) {
    return materialize_builder_rec(root, target_box, 0);
}

}  // namespace

// ===========================================================================
// neograph::json implementation
// ===========================================================================

json::json() {
    ::new (storage_) neojson::json();
}

json::json(std::nullptr_t) {
    ::new (storage_) neojson::json();
    doc_id_ = next_doc_id();
}

json::json(bool b) {
    ::new (storage_) neojson::json(b);
    doc_id_ = next_doc_id();
}

json::json(int i) {
    ::new (storage_) neojson::json(static_cast<std::int64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(unsigned i) {
    ::new (storage_) neojson::json(static_cast<std::uint64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(long i) {
    ::new (storage_) neojson::json(static_cast<std::int64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(unsigned long i) {
    ::new (storage_) neojson::json(static_cast<std::uint64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(long long i) {
    ::new (storage_) neojson::json(static_cast<std::int64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(unsigned long long i) {
    ::new (storage_) neojson::json(static_cast<std::uint64_t>(i));
    doc_id_ = next_doc_id();
}

json::json(double d) {
    ::new (storage_) neojson::json(d);
    doc_id_ = next_doc_id();
}

json::json(float f) {
    ::new (storage_) neojson::json(static_cast<double>(f));
    doc_id_ = next_doc_id();
}

json::json(const char* s) {
    if (s) {
        ::new (storage_) neojson::json(std::string_view(s));
        doc_id_ = next_doc_id();
    } else {
        ::new (storage_) neojson::json();
    }
}

json::json(const std::string& s) {
    ::new (storage_) neojson::json(std::string_view(s));
    doc_id_ = next_doc_id();
}

json::json(std::string_view s) {
    ::new (storage_) neojson::json(s);
    doc_id_ = next_doc_id();
}

json::json(const std::vector<std::string>& v) {
    neojson::json arr = neojson::json::array();
    if (!v.empty()) {
        auto* vec = arr.get_ptr<neojson::json::array_t*>();
        vec->reserve(v.size());
        for (const auto& item : v) vec->push_back(neojson::json(std::string_view(item)));
        ::new (storage_) neojson::json();
        imm_    = make_imm_doc(std::move(arr), true);
        doc_id_ = next_doc_id();
        return;
    }
    ::new (storage_) neojson::json(std::move(arr));
    doc_id_ = next_doc_id();
}

json::json(std::initializer_list<json> il) {
    struct InitElem {
        const neojson::json*      v          = nullptr;
        const detail::JsonImmDoc* pair_imm   = nullptr;
        bool                      all_native = true;
    };
    InitElem              inline_elems[16];
    std::vector<InitElem> overflow_elems;
    InitElem*             elems = inline_elems;
    if (il.size() > 16) {
        overflow_elems.resize(il.size());
        elems = overflow_elems.data();
    }
    bool        is_obj       = il.size() > 0;
    bool        any_pair_imm = false;
    std::size_t idx          = 0;
    for (const auto& elem : il) {
        if (!elem.box_raw_.load(std::memory_order_acquire) && elem.imm_ && elem.imm_->pair_state &&
            !elem.view_node_ && !elem.is_subview_) {
            any_pair_imm = true;
            elems[idx++] = {nullptr, elem.imm_.get(), elem.imm_->all_native_containers};
            continue;
        }
        if (il.size() == 2 && idx == 1 && !is_obj && elems[0].v && elems[0].v->is_string() &&
            !elem.box_raw_.load(std::memory_order_acquire) && elem.imm_ &&
            !elem.imm_->pair_state && elem.imm_->builder_state &&
            !elem.view_node_ && !elem.is_subview_) {
            elems[idx++] = {nullptr, nullptr, elem.imm_->all_native_containers};
            continue;
        }
        const detail::JsonMutBox* ignored_box = nullptr;
        const detail::JsonImmDoc* ignored_imm = nullptr;
        bool                      el_native   = false;
        const neojson::json*      ev =
            detail::JsonAccess::resolve_const_full(elem, ignored_box, ignored_imm, el_native);
        elems[idx++] = {ev, nullptr, el_native};
        if (is_obj) {
            if (!ev || !ev->is_array()) {
                is_obj = false;
            } else if (el_native) {
                const auto* av = ev->get_ptr<const neojson::json::array_t*>();
                if (av->size() != 2 || !(*av)[0].is_string()) is_obj = false;
            } else if (ev->size() != 2 || !(*ev)[0].is_string()) {
                is_obj = false;
            }
        }
    }
    ::new (storage_) neojson::json();
    if (is_obj) {
        if (any_pair_imm) {
            detail::JsonBuilder      b;
            detail::JsonBuilderNode* root = b.object();
            for (std::size_t i = 0; i < il.size(); ++i) {
                if (elems[i].pair_imm) {
                    const std::string_view key = *(elems[i].pair_imm->value.get_ptr<const std::string*>());
                    const auto*            ps  = elems[i].pair_imm->pair_state;
                    if (ps->val_imm && !ps->val_bnode && !ps->val_imm->pair_state &&
                        !ps->val_imm->builder_state && ps->val_ptr == &ps->val_imm->value) {
                        json imm_wrap;
                        mark_imm_shared(ps->val_imm.get());
                        imm_wrap.imm_    = ps->val_imm;
                        imm_wrap.doc_id_ = next_doc_id();
                        b.add(root, key, b.make(imm_wrap));
                    } else if (ps->val_imm && ps->val_bnode && !ps->val_imm->pair_state) {
                        json imm_wrap;
                        mark_imm_shared(ps->val_imm.get());
                        imm_wrap.imm_    = ps->val_imm;
                        imm_wrap.doc_id_ = next_doc_id();
                        b.add(root, key, b.make(imm_wrap));
                    } else if (ps->val_imm && ps->val_ptr && !ps->val_imm->pair_state &&
                               !ps->val_imm->builder_state) {
                        json imm_wrap;
                        mark_imm_shared(ps->val_imm.get());
                        imm_wrap.imm_       = ps->val_imm;
                        imm_wrap.view_node_ = const_cast<void*>(static_cast<const void*>(ps->val_ptr));
                        imm_wrap.is_subview_ = true;
                        imm_wrap.doc_id_    = next_doc_id();
                        b.add(root, key, b.make(imm_wrap));
                    } else {
                        const neojson::json& v = ps->val_ptr ? *ps->val_ptr : materialize_imm_pair(*elems[i].pair_imm).at(1);
                        b.add(root, key, b.copy(detail::JsonNode(&v, nullptr, elems[i].all_native)));
                    }
                    continue;
                }
                std::string_view     key;
                const neojson::json* val_ptr = nullptr;
                if (elems[i].all_native) {
                    const auto* av = elems[i].v->get_ptr<const neojson::json::array_t*>();
                    key            = *((*av)[0].get_ptr<const std::string*>());
                    val_ptr        = &((*av)[1]);
                } else {
                    const neojson::json* kv = elems[i].v;
                    key                     = *((*kv)[0].get_ptr<const std::string*>());
                    val_ptr                 = &((*kv)[1]);
                }
                const neojson::json& v = *val_ptr;
                using vt               = neojson::json::value_t;
                switch (v.type()) {
                    case vt::null: b.add(root, key, b.make(nullptr)); break;
                    case vt::boolean: b.add(root, key, b.make(*v.get_ptr<const bool*>())); break;
                    case vt::number_unsigned:
                        b.add(root, key, b.make(static_cast<unsigned long long>(*v.get_ptr<const std::uint64_t*>())));
                        break;
                    case vt::number_integer:
                        b.add(root, key, b.make(static_cast<long long>(*v.get_ptr<const std::int64_t*>())));
                        break;
                    case vt::number_float: b.add(root, key, b.make(*v.get_ptr<const double*>())); break;
                    case vt::string: b.add(root, key, b.make(std::string_view(*v.get_ptr<const std::string*>()))); break;
                    default:
                        b.add(root, key, b.copy(detail::JsonNode(val_ptr, nullptr, elems[i].all_native)));
                        break;
                }
            }
            json built  = std::move(b).finish(root);
            imm_        = std::move(built.imm_);
            inline_slot(storage_) = std::move(inline_slot(built.storage_));
            inline_native_        = built.inline_native_;
            doc_id_     = built.doc_id_ ? built.doc_id_ : next_doc_id();
            built.doc_id_ = 0;
            return;
        }
        neojson::json obj            = neojson::json::object();
        auto*         map            = obj.get_ptr<neojson::json::object_t*>();
        bool          all_native     = true;
        std::uint64_t seen_bloom     = 0;
        bool          may_have_index = false;
        map->reserve_vector_only(il.size());
        for (std::size_t i = 0; i < il.size(); ++i) {
            std::string_view     key;
            const neojson::json* val_ptr    = nullptr;
            bool                 val_native = false;
            if (elems[i].pair_imm) {
                key        = *(elems[i].pair_imm->value.get_ptr<const std::string*>());
                val_ptr    = elems[i].pair_imm->pair_state->val_ptr;
                val_native = elems[i].pair_imm->all_native_containers;
            } else if (elems[i].all_native) {
                const auto* av = elems[i].v->get_ptr<const neojson::json::array_t*>();
                key            = *((*av)[0].get_ptr<const std::string*>());
                val_ptr        = &((*av)[1]);
                val_native     = true;
            } else {
                const neojson::json* kv = elems[i].v;
                key                     = *((*kv)[0].get_ptr<const std::string*>());
                val_ptr                 = &((*kv)[1]);
                val_native              = false;
            }
            const neojson::json& val = *val_ptr;
            neojson::json        copied_val;
            if (is_nonempty_container(val)) {
                if (val_native) {
                    copied_val = clone_to_native_tree(val, true);
                } else if (is_small_container_tree(val)) {
                    copied_val = clone_to_native_tree(val, false);
                } else {
                    copied_val = neojson::json(val);
                    all_native = false;
                }
            } else {
                copied_val = copy_leaf_or_empty(val);
            }
            insert_unique_or_set(map, seen_bloom, may_have_index, key, std::move(copied_val));
        }
        imm_    = make_imm_doc(std::move(obj), all_native);
        doc_id_ = next_doc_id();
        return;
    }
    if (il.size() == 2 && elems[0].v && elems[0].v->is_string()) {
        const json& v1_handle = *(il.begin() + 1);
        if (!v1_handle.box_raw_.load(std::memory_order_acquire) && v1_handle.imm_ &&
            !v1_handle.imm_->pair_state && !v1_handle.view_node_ && !v1_handle.is_subview_) {
            if (v1_handle.imm_->builder_state) {
                mark_imm_shared(v1_handle.imm_.get());
                imm_    = make_imm_pair(neojson::json(*elems[0].v), v1_handle.imm_, nullptr,
                                        v1_handle.imm_->builder_state->root);
                doc_id_ = next_doc_id();
                return;
            }
        }
        const neojson::json* v1        = elems[1].v;
        bool                 v1_native = elems[1].all_native;
        if (!v1 && elems[1].pair_imm) {
            v1        = &materialize_imm_pair(*elems[1].pair_imm);
            v1_native = elems[1].pair_imm->all_native_containers;
        } else if (!v1) {
            const detail::JsonMutBox* ignored_box = nullptr;
            const detail::JsonImmDoc* ignored_imm = nullptr;
            v1 = detail::JsonAccess::resolve_const_full(v1_handle, ignored_box, ignored_imm, v1_native);
        }
        if (!v1 || !is_nonempty_container(*v1)) {
            neojson::json arr = neojson::json::array();
            auto*         vec = arr.get_ptr<neojson::json::array_t*>();
            vec->reserve(2);
            vec->push_back(neojson::json(*elems[0].v));
            vec->push_back(v1 ? copy_leaf_or_empty(*v1) : neojson::json());
            inline_slot(storage_) = std::move(arr);
            inline_native_        = true;
            doc_id_               = next_doc_id();
            return;
        }
        if (!v1_handle.box_raw_.load(std::memory_order_acquire) && v1_handle.imm_ &&
            !v1_handle.imm_->pair_state && !v1_handle.imm_->builder_state) {
            mark_imm_shared(v1_handle.imm_.get());
            imm_    = make_imm_pair(neojson::json(*elems[0].v), v1_handle.imm_, v1);
            doc_id_ = next_doc_id();
            return;
        }
        neojson::json arr         = neojson::json::array();
        auto*         vec         = arr.get_ptr<neojson::json::array_t*>();
        bool          pair_native = true;
        vec->reserve(2);
        vec->push_back(neojson::json(*elems[0].v));
        if (v1_native) {
            vec->push_back(clone_to_native_tree(*v1, true));
        } else if (is_small_container_tree(*v1)) {
            vec->push_back(clone_to_native_tree(*v1, false));
        } else {
            vec->push_back(neojson::json(*v1));
            pair_native = false;
        }
        inline_slot(storage_) = std::move(arr);
        inline_native_        = pair_native;
        doc_id_               = next_doc_id();
        return;
    }
    neojson::json arr = neojson::json::array();
    if (il.size() > 0) {
        auto* vec        = arr.get_ptr<neojson::json::array_t*>();
        bool  all_native = true;
        vec->reserve(il.size());
        for (std::size_t i = 0; i < il.size(); ++i) {
            const neojson::json* v         = elems[i].v;
            bool                 el_native = elems[i].all_native;
            if (!v && elems[i].pair_imm) {
                v         = &materialize_imm_pair(*elems[i].pair_imm);
                el_native = elems[i].pair_imm->all_native_containers;
            }
            if (!v) {
                vec->push_back(neojson::json());
            } else if (is_nonempty_container(*v)) {
                if (el_native) {
                    vec->push_back(clone_to_native_tree(*v, true));
                } else if (is_small_container_tree(*v)) {
                    vec->push_back(clone_to_native_tree(*v, false));
                } else {
                    vec->push_back(neojson::json(*v));
                    all_native = false;
                }
            } else {
                vec->push_back(copy_leaf_or_empty(*v));
            }
        }
        imm_    = make_imm_doc(std::move(arr), all_native);
        doc_id_ = next_doc_id();
        return;
    }
    inline_slot(storage_) = std::move(arr);
    doc_id_               = next_doc_id();
}

json::json(cow_share_tag, const json& other) {
    if (other.doc_id_ == 0) {
        ::new (storage_) neojson::json();
        return;
    }
    if (other.box_raw_.load(std::memory_order_acquire)) {
        ::new (storage_) neojson::json();
        detail::JsonAccess::set_box_exclusive(*this, other.box_);
        path_         = other.path_;
        view_node_    = detail::JsonAccess::is_borrowed_box_view(other) ? other.view_node_ : nullptr;
        doc_id_       = other.doc_id_;
        handle_epoch_ = other.handle_epoch_;
        path_depth_   = clamped_path_depth(path_.get());
        is_subview_   = other.is_subview_;
        register_path_handle(box_, path_depth_);
    } else if (other.imm_) {
        ::new (storage_) neojson::json();
        mark_imm_shared(other.imm_.get());
        imm_        = other.imm_;
        view_node_  = other.view_node_;
        doc_id_     = other.doc_id_;
        is_subview_ = other.is_subview_;
    } else {
        ::new (storage_) neojson::json(inline_slot(other.storage_));
        inline_native_ = !is_nonempty_container(inline_slot(storage_));
        doc_id_        = other.doc_id_;
        is_subview_    = other.is_subview_;
    }
}

json::json(mut_share_tag, json& other) {
    if (other.doc_id_ == 0) {
        ::new (storage_) neojson::json();
        return;
    }
    if (other.is_subview_ || other.view_node_) {
        const JsonMutBox* ob = nullptr;
        (void)detail::JsonAccess::resolve_const_with_box(other, ob);
        if (ob) {
            ::new (storage_) neojson::json();
            detail::JsonAccess::set_box_exclusive(*this, other.box_);
            path_         = other.path_;
            view_node_    = detail::JsonAccess::is_borrowed_box_view(other) ? other.view_node_ : nullptr;
            doc_id_       = other.doc_id_;
            handle_epoch_ = other.handle_epoch_;
            path_depth_   = clamped_path_depth(path_.get());
            is_subview_   = true;
            register_path_handle(box_, path_depth_);
        } else if (other.imm_) {
            ::new (storage_) neojson::json();
            mark_imm_shared(other.imm_.get());
            imm_        = other.imm_;
            view_node_  = other.view_node_;
            doc_id_     = other.doc_id_;
            is_subview_ = true;
        } else {
            ::new (storage_) neojson::json(inline_slot(other.storage_));
            inline_native_ = !is_nonempty_container(inline_slot(storage_));
            doc_id_        = other.doc_id_;
            is_subview_    = true;
        }
        return;
    }
    ::new (storage_) neojson::json();
    const neojson::json* v = detail::JsonAccess::resolve_const(other);
    if (!v || (!v->is_object() && !v->is_array()) || v->empty()) return;
    (void)detail::JsonAccess::ensure_shared_box(other);
    detail::JsonAccess::set_box_exclusive(*this, other.box_);
    path_         = other.path_;
    view_node_    = detail::JsonAccess::is_borrowed_box_view(other) ? other.view_node_ : nullptr;
    doc_id_       = other.doc_id_;
    handle_epoch_ = other.handle_epoch_;
    path_depth_   = clamped_path_depth(path_.get());
    register_path_handle(box_, path_depth_);
}

json::json(const json& other) {
    detail::note_v3_json_deep_copy();
    ::new (storage_) neojson::json();
    if (other.doc_id_ == 0) return;

    const JsonMutBox* ob = other.box_raw_.load(std::memory_order_acquire);
    if (!ob && other.imm_ && !other.view_node_ && !other.is_subview_) {
        mark_imm_shared(other.imm_.get());
        imm_    = other.imm_;
        doc_id_ = next_doc_id();
        return;
    }
    if (ob && !ob->has_raw && ob->imm && !other.path_ && !other.view_node_ && !other.is_subview_) {
        const neojson::json* imm_root_ptr =
            ob->imm->pair_state
                ? ob->imm->pair_state->materialized.load(std::memory_order_acquire)
                : (ob->imm->builder_state
                       ? ob->imm->builder_state->materialized.load(std::memory_order_acquire)
                       : &ob->imm->value);
        if (imm_root_ptr && ob->imm_root == imm_root_ptr) {
            mark_imm_shared(ob->imm.get());
            imm_    = ob->imm;
            doc_id_ = next_doc_id();
            return;
        }
    }

    const JsonMutBox*    rb         = nullptr;
    const JsonImmDoc*    ri         = nullptr;
    bool                 all_native = false;
    const neojson::json* src        = detail::JsonAccess::resolve_const_full(other, rb, ri, all_native);
    if (!src) return;
    if (rb && rb->has_raw) {
        auto b = make_json_box();
        detail::JsonAccess::clone_node_for_box(JsonNode(src, rb, all_native), *b, b->root);
        detail::JsonAccess::set_box_exclusive(*this, std::move(b));
        doc_id_ = next_doc_id();
        return;
    }
    if (is_nonempty_container(*src)) {
        imm_    = make_imm_doc(clone_to_native_tree(*src, all_native), true);
        doc_id_ = next_doc_id();
        return;
    }
    inline_slot(storage_) = src->is_object()
                                ? neojson::json::object()
                                : (src->is_array() ? neojson::json::array() : neojson::json(*src));
    doc_id_ = next_doc_id();
}

json::json(json&& other) noexcept
    : imm_(std::move(other.imm_)),
      box_(std::move(other.box_)),
      path_(std::move(other.path_)),
      view_node_(std::exchange(other.view_node_, nullptr)),
      doc_id_(std::exchange(other.doc_id_, 0)),
      handle_epoch_(std::exchange(other.handle_epoch_, 0)),
      path_depth_(std::exchange(other.path_depth_, 0)),
      is_subview_(std::exchange(other.is_subview_, false)),
      write_through_assign_(std::exchange(other.write_through_assign_, false)),
      inline_native_(std::exchange(other.inline_native_, true)) {
    ::new (storage_) neojson::json(std::move(inline_slot(other.storage_)));
    inline_slot(other.storage_) = neojson::json();
    box_raw_.store(box_.get(), std::memory_order_relaxed);
    other.box_raw_.store(nullptr, std::memory_order_relaxed);
}

json& json::operator=(const json& other) & {
    if (this == &other) return *this;
    if (write_through_assign_ && path_ && box_ && !is_subview_) {
        detail::note_v3_json_deep_copy();
        detach_box_imm(*box_);
        neojson::json        val;
        const JsonMutBox*    ob         = nullptr;
        const JsonImmDoc*    oi         = nullptr;
        bool                 all_native = false;
        const neojson::json* src =
            detail::JsonAccess::resolve_const_full(other, ob, oi, all_native);
        if (src) {
            if (ob && ob->has_raw) {
                detail::JsonAccess::clone_node_for_box(JsonNode(src, ob, all_native), *box_, val);
            } else if (is_nonempty_container(*src)) {
                if (all_native) {
                    val = clone_to_native_tree(*src, true);
                } else if (is_small_container_tree(*src)) {
                    val = clone_to_native_tree(*src, false);
                } else {
                    val                         = neojson::json(*src);
                    box_->all_native_containers = false;
                }
            } else {
                val = src->is_object()
                          ? neojson::json::object()
                          : (src->is_array() ? neojson::json::array() : neojson::json(*src));
            }
        }
        bool           in_replaced_slot = false;
        neojson::json* target =
            resolve_target_in_box(*box_, path_.get(), handle_epoch_, true, in_replaced_slot);
        if (target) {
            if (!in_replaced_slot) {
                const std::uint64_t new_epoch =
                    record_replacement_if_aliased(*box_, path_, std::move(*target), path_depth_);
                if (new_epoch != 0) handle_epoch_ = new_epoch;
            }
            *target = std::move(val);
        }
        return *this;
    }
    json tmp(other);
    unregister_path_handle(box_, path_depth_);
    imm_ = std::move(tmp.imm_);
    detail::JsonAccess::set_box_exclusive(*this, std::move(tmp.box_));
    tmp.box_raw_.store(nullptr, std::memory_order_relaxed);
    path_                     = std::move(tmp.path_);
    view_node_                = std::exchange(tmp.view_node_, nullptr);
    doc_id_                   = std::exchange(tmp.doc_id_, 0);
    handle_epoch_             = std::exchange(tmp.handle_epoch_, 0);
    path_depth_               = std::exchange(tmp.path_depth_, 0);
    is_subview_               = std::exchange(tmp.is_subview_, false);
    write_through_assign_     = std::exchange(tmp.write_through_assign_, false);
    inline_native_            = std::exchange(tmp.inline_native_, true);
    inline_slot(storage_)     = std::move(inline_slot(tmp.storage_));
    inline_slot(tmp.storage_) = neojson::json();
    return *this;
}

json& json::operator=(json&& other) & noexcept {
    if (this == &other) return *this;
    if (write_through_assign_ && path_ && box_ && !is_subview_) {
        try {
            detach_box_imm(*box_);
            neojson::json val;
            bool          val_native = true;
            if (other.doc_id_ != 0) {
                const JsonMutBox* ob = other.box_raw_.load(std::memory_order_acquire);
                if (!ob && !other.imm_ && !other.is_subview_) {
                    val                         = std::move(inline_slot(other.storage_));
                    val_native                  = other.inline_native_;
                    inline_slot(other.storage_) = neojson::json();
                    other.inline_native_        = true;
                    other.doc_id_               = 0;
                } else if (!ob && other.imm_ && !other.view_node_ && !other.is_subview_ &&
                           !other.imm_->pair_state && !other.imm_->builder_state &&
                           !other.imm_->shared_ever.load(std::memory_order_acquire)) {
                    val_native = other.imm_->all_native_containers;
                    val        = std::move(const_cast<JsonImmDoc*>(other.imm_.get())->value);
                    other.imm_.reset();
                    other.doc_id_ = 0;
                } else if (!ob && other.imm_ && !other.view_node_ && !other.is_subview_ &&
                           other.imm_->builder_state &&
                           !other.imm_->shared_ever.load(std::memory_order_acquire)) {
                    val_native = other.imm_->all_native_containers;
                    if (other.imm_->builder_state->materialized.load(std::memory_order_relaxed)) {
                        val = std::move(other.imm_->builder_state->materialized_owner);
                    } else {
                        val = materialize_builder_node(other.imm_->builder_state->root, nullptr);
                    }
                    other.imm_.reset();
                    other.doc_id_ = 0;
                } else if (ob && !ob->imm && other.box_.use_count() == 1 && !other.path_ &&
                           !other.view_node_ && !other.is_subview_ && !ob->has_raw) {
                    val_native = ob->all_native_containers;
                    val        = std::move(other.box_->root);
                    detail::JsonAccess::clear_box_exclusive(other);
                    other.doc_id_ = 0;
                } else {
                    const JsonMutBox*    src_box    = nullptr;
                    const JsonImmDoc*    src_imm    = nullptr;
                    bool                 src_native = false;
                    const neojson::json* src =
                        detail::JsonAccess::resolve_const_full(other, src_box, src_imm, src_native);
                    if (src) {
                        if (src_box && src_box->has_raw) {
                            detail::JsonAccess::clone_node_for_box(JsonNode(src, src_box, src_native),
                                                                   *box_, val);
                        } else if (is_nonempty_container(*src)) {
                            if (src_native) {
                                val = clone_to_native_tree(*src, true);
                            } else if (is_small_container_tree(*src)) {
                                val = clone_to_native_tree(*src, false);
                            } else {
                                val        = neojson::json(*src);
                                val_native = false;
                            }
                        } else {
                            val = src->is_object()
                                      ? neojson::json::object()
                                      : (src->is_array() ? neojson::json::array()
                                                         : neojson::json(*src));
                        }
                    }
                }
            }
            if (!val_native && is_nonempty_container(val)) {
                box_->all_native_containers = false;
            }
            bool           in_replaced_slot = false;
            neojson::json* target =
                resolve_target_in_box(*box_, path_.get(), handle_epoch_, true, in_replaced_slot);
            if (target) {
                if (!in_replaced_slot) {
                    const std::uint64_t new_epoch =
                        record_replacement_if_aliased(*box_, path_, std::move(*target), path_depth_);
                    if (new_epoch != 0) handle_epoch_ = new_epoch;
                }
                *target = std::move(val);
            }
        } catch (...) {
        }
        return *this;
    }
    unregister_path_handle(box_, path_depth_);
    imm_ = std::move(other.imm_);
    detail::JsonAccess::set_box_exclusive(*this, std::move(other.box_));
    other.box_raw_.store(nullptr, std::memory_order_relaxed);
    path_                     = std::move(other.path_);
    view_node_                = std::exchange(other.view_node_, nullptr);
    doc_id_                   = std::exchange(other.doc_id_, 0);
    handle_epoch_             = std::exchange(other.handle_epoch_, 0);
    path_depth_               = std::exchange(other.path_depth_, 0);
    is_subview_               = std::exchange(other.is_subview_, false);
    write_through_assign_     = std::exchange(other.write_through_assign_, false);
    inline_native_            = std::exchange(other.inline_native_, true);
    inline_slot(storage_)     = std::move(inline_slot(other.storage_));
    inline_slot(other.storage_) = neojson::json();
    return *this;
}

json& json::operator=(const json& other) && {
    return (*this = other);
}

json& json::operator=(json&& other) && noexcept {
    return (*this = std::move(other));
}

json::~json() {
    unregister_path_handle(box_, path_depth_);
    inline_slot(storage_).~json();
}

json json::object() {
    return detail::JsonAccess::make_standalone(neojson::json::object());
}

json json::array() {
    return detail::JsonAccess::make_standalone(neojson::json::array());
}

json json::array(std::initializer_list<json> il) {
    neojson::json arr = neojson::json::array();
    if (il.size() > 0) {
        auto* vec        = arr.get_ptr<neojson::json::array_t*>();
        bool  all_native = true;
        vec->reserve(il.size());
        for (const auto& elem : il) {
            const detail::JsonMutBox* ignored_box = nullptr;
            const detail::JsonImmDoc* ignored_imm = nullptr;
            bool                      el_native   = false;
            const neojson::json*      v =
                detail::JsonAccess::resolve_const_full(elem, ignored_box, ignored_imm, el_native);
            if (!v) {
                vec->push_back(neojson::json());
            } else if (is_nonempty_container(*v)) {
                if (el_native) {
                    vec->push_back(clone_to_native_tree(*v, true));
                } else if (is_small_container_tree(*v)) {
                    vec->push_back(clone_to_native_tree(*v, false));
                } else {
                    vec->push_back(neojson::json(*v));
                    all_native = false;
                }
            } else {
                vec->push_back(copy_leaf_or_empty(*v));
            }
        }
        return detail::JsonAccess::make_owned_value(std::move(arr), all_native);
    }
    return detail::JsonAccess::make_standalone(std::move(arr));
}

json json::parse(std::string_view s) {
    return parse(s, max_parse_depth);
}

json json::parse(std::istream& in) {
    return parse(in, max_parse_depth);
}

json json::parse(std::string_view s, std::size_t max_depth) {
    return detail::JsonAccess::make_owned_value(parse_neojson(s, max_depth), false);
}

json json::parse(std::istream& in, std::size_t max_depth) {
    std::string buffer((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return parse(std::string_view(buffer), max_depth);
}

bool json::is_null() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return !v || v->is_null();
}

bool json::is_boolean() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_boolean();
}

bool json::is_number() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_number();
}

bool json::is_number_integer() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_number_integer();
}

bool json::is_number_unsigned() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_number_unsigned();
}

bool json::is_number_float() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_number_float();
}

bool json::is_string() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const JsonMutBox*    b = nullptr;
    const neojson::json* v = detail::JsonAccess::resolve_const_with_box(*this, b);
    std::string_view     raw_sv;
    return v && v->is_string() && !try_decode_raw(v, b, raw_sv);
}

bool json::is_array() const noexcept {
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        return br->kind == detail::JsonBuilderNode::Kind::Array;
    }
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_array();
}

bool json::is_object() const noexcept {
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        return br->kind == detail::JsonBuilderNode::Kind::Object;
    }
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_object();
}

bool json::is_primitive() const noexcept {
    if (detail::JsonAccess::fast_builder_root(*this)) return false;
    const JsonMutBox*    b = nullptr;
    const neojson::json* v = detail::JsonAccess::resolve_const_with_box(*this, b);
    if (!v || v->is_null() || v->is_array() || v->is_object()) return false;
    std::string_view raw_sv;
    return !try_decode_raw(v, b, raw_sv);
}

size_t json::size() const noexcept {
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        return br->kind == detail::JsonBuilderNode::Kind::Object ? br->obj.count : br->arr.count;
    }
    const JsonMutBox*    b = nullptr;
    const neojson::json* v = detail::JsonAccess::resolve_const_with_box(*this, b);
    if (!v) return 0;
    std::string_view raw_sv;
    if (try_decode_raw(v, b, raw_sv)) return 0;
    if (v->is_array() || v->is_object()) return v->size();
    if (v->is_string()) return v->get_ptr<const std::string*>()->size();
    return 0;
}

bool json::empty() const noexcept {
    return size() == 0;
}

namespace detail {

bool JsonAccess::try_make_builder_scalar_subview(const JsonBuilderNode* child, bool default_native,
                                                 std::uint64_t doc_id, json& out) {
    const auto t = unwrap_builder_node(child, default_native);
    if (t.bnode) {
        using K = JsonBuilderNode::Kind;
        switch (t.bnode->kind) {
            case K::Null: out = make_subview_standalone(neojson::json(), doc_id); return true;
            case K::Bool: out = make_subview_standalone(neojson::json(t.bnode->b), doc_id); return true;
            case K::Unsigned: out = make_subview_standalone(neojson::json(t.bnode->u), doc_id); return true;
            case K::Signed: out = make_subview_standalone(neojson::json(t.bnode->s), doc_id); return true;
            case K::Real: out = make_subview_standalone(neojson::json(t.bnode->r), doc_id); return true;
            case K::String: out = make_subview_standalone(neojson::json(t.bnode->sv), doc_id); return true;
            case K::Array:
                if (t.bnode->arr.count == 0) {
                    out = make_subview_standalone(neojson::json::array(), doc_id);
                    return true;
                }
                return false;
            case K::Object:
                if (t.bnode->obj.count == 0) {
                    out = make_subview_standalone(neojson::json::object(), doc_id);
                    return true;
                }
                return false;
            default: return false;
        }
    }
    if (t.jptr && !is_nonempty_container(*t.jptr)) {
        out = make_subview_standalone(copy_leaf_or_empty(*t.jptr), doc_id);
        return true;
    }
    return false;
}

json JsonAccess::index_mut_sv(json& self, std::string_view key) {
    note_v3_member_lookup();
    if (!is_borrowed_box_view(self) && self.doc_id_ != 0) {
        const neojson::json* cur = resolve_const(self);
        if (cur && cur->is_object() && cur->contains(key)) {
            JsonMutBox*         b = ensure_shared_box(self);
            const std::uint64_t child_epoch =
                self.path_ ? self.handle_epoch_ : b->replace_epoch.load(std::memory_order_acquire);
            return make_path_handle(self.box_, extend_path(self.path_, key), self.doc_id_, child_epoch, true);
        }
    }
    neojson::json* cur = resolve_mutable(self, true);
    if (!cur) return json();
    if (cur->is_null()) *cur = neojson::json::object();
    if (!cur->is_object()) return json();
    if (auto* map = cur->get_ptr<neojson::json::object_t*>()) {
        (void)(*map)[key];
    } else {
        (void)(*cur)[key];
    }
    const std::uint64_t child_epoch =
        self.path_ ? self.handle_epoch_ : self.box_->replace_epoch.load(std::memory_order_acquire);
    return make_path_handle(self.box_, extend_path(self.path_, key), self.doc_id_, child_epoch, true);
}

json JsonAccess::index_const_sv(const json& self, std::string_view key) {
    note_v3_member_lookup();
    if (const JsonBuilderNode* br = fast_builder_root(self)) {
        if (br->kind != JsonBuilderNode::Kind::Object) return json();
        const JsonBuilderNode* ch = find_builder_member(br, key, key_bloom_mask(key));
        if (!ch) return json();
        json fast_out;
        if (try_make_builder_scalar_subview(ch, self.imm_->all_native_containers, self.doc_id_, fast_out)) {
            return fast_out;
        }
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = resolve_const_full(self, b, imm, all_native);
    if (!v || !v->is_object()) return json();
    if (all_native) {
        const auto* obj = v->get_ptr<const neojson::json::object_t*>();
        const auto  it  = obj->find(key);
        if (it == obj->cend()) return json();
        return make_subview_from_owner(it->second, self.doc_id_, owner_imm_ptr(self, b));
    }
    const auto it = v->find(key);
    if (it == v->cend()) return json();
    return make_subview_from_owner(*it, self.doc_id_, owner_imm_ptr(self, b));
}

json JsonAccess::at_mut_sv(json& self, std::string_view key) {
    note_v3_member_lookup();
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* cur        = resolve_const_full(self, b, imm, all_native);
    if (!cur || !cur->is_object()) throw json::type_error("json::at: value is not an object");
    const neojson::json* child = nullptr;
    if (all_native) {
        const auto* obj = cur->get_ptr<const neojson::json::object_t*>();
        const auto  it  = obj->find(key);
        if (it == obj->cend()) throw json::out_of_range("json::at: key not found: " + std::string(key));
        child = &it->second;
    } else {
        const auto it = cur->find(key);
        if (it == cur->cend()) throw json::out_of_range("json::at: key not found: " + std::string(key));
        child = &(*it);
    }
    if (is_borrowed_box_view(self)) return make_subview_from_owner(*child, self.doc_id_, owner_imm_ptr(self, b));
    JsonMutBox*         mb = ensure_shared_box(self);
    const std::uint64_t child_epoch =
        self.path_ ? self.handle_epoch_ : mb->replace_epoch.load(std::memory_order_acquire);
    return make_path_handle(self.box_, extend_path(self.path_, key), self.doc_id_, child_epoch, true);
}

json JsonAccess::at_const_sv(const json& self, std::string_view key) {
    note_v3_member_lookup();
    if (const JsonBuilderNode* br = fast_builder_root(self)) {
        if (br->kind != JsonBuilderNode::Kind::Object) throw json::type_error("json::at: value is not an object");
        const JsonBuilderNode* ch = find_builder_member(br, key, key_bloom_mask(key));
        if (!ch) throw json::out_of_range("json::at: key not found: " + std::string(key));
        json fast_out;
        if (try_make_builder_scalar_subview(ch, self.imm_->all_native_containers, self.doc_id_, fast_out)) {
            return fast_out;
        }
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = resolve_const_full(self, b, imm, all_native);
    if (!v || !v->is_object()) throw json::type_error("json::at: value is not an object");
    if (all_native) {
        const auto* obj = v->get_ptr<const neojson::json::object_t*>();
        const auto  it  = obj->find(key);
        if (it == obj->cend()) throw json::out_of_range("json::at: key not found: " + std::string(key));
        return make_subview_from_owner(it->second, self.doc_id_, owner_imm_ptr(self, b));
    }
    const auto it = v->find(key);
    if (it == v->cend()) throw json::out_of_range("json::at: key not found: " + std::string(key));
    return make_subview_from_owner(*it, self.doc_id_, owner_imm_ptr(self, b));
}

}  // namespace detail

json json::operator[](const char* key) {
    return key ? detail::JsonAccess::index_mut_sv(*this, std::string_view(key)) : json();
}

json json::operator[](const std::string& key) {
    return detail::JsonAccess::index_mut_sv(*this, std::string_view(key));
}

json json::operator[](size_t idx) {
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* cur        = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!cur || !cur->is_array()) return json();
    const neojson::json* el = nullptr;
    if (all_native) {
        const auto* arr = cur->get_ptr<const neojson::json::array_t*>();
        if (idx >= arr->size()) return json();
        el = &(*arr)[idx];
    } else {
        if (idx >= cur->size()) return json();
        el = &(*cur)[idx];
    }
    if (detail::JsonAccess::is_borrowed_box_view(*this)) {
        return detail::JsonAccess::make_subview_from_owner(*el, doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
    }
    JsonMutBox*         mb          = detail::JsonAccess::ensure_shared_box(*this);
    const std::uint64_t child_epoch = path_ ? handle_epoch_ : mb->replace_epoch.load(std::memory_order_acquire);
    return detail::JsonAccess::make_path_handle(box_, extend_path(path_, idx), doc_id_, child_epoch, true);
}

json json::operator[](const char* key) const {
    return key ? detail::JsonAccess::index_const_sv(*this, std::string_view(key)) : json();
}

json json::operator[](const std::string& key) const {
    return detail::JsonAccess::index_const_sv(*this, std::string_view(key));
}

json json::operator[](size_t idx) const {
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        if (br->kind != detail::JsonBuilderNode::Kind::Array || idx >= br->arr.count) return json();
        const detail::JsonBuilderNode::Item* cur = br->arr.head;
        for (size_t i = 0; i < idx && cur; ++i) cur = cur->next;
        if (!cur) return json();
        json fast_out;
        if (detail::JsonAccess::try_make_builder_scalar_subview(
                cur->value, imm_->all_native_containers, doc_id_, fast_out)) {
            return fast_out;
        }
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!v || !v->is_array()) return json();
    if (all_native) {
        const auto* arr = v->get_ptr<const neojson::json::array_t*>();
        if (idx >= arr->size()) return json();
        return detail::JsonAccess::make_subview_from_owner((*arr)[idx], doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
    }
    if (idx >= v->size()) return json();
    return detail::JsonAccess::make_subview_from_owner((*v)[idx], doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
}

json json::at(const char* key) {
    if (!key) throw type_error("json::at: null key");
    return detail::JsonAccess::at_mut_sv(*this, std::string_view(key));
}

json json::at(const std::string& key) {
    return detail::JsonAccess::at_mut_sv(*this, std::string_view(key));
}

json json::at(size_t idx) {
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* cur        = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!cur || !cur->is_array()) throw type_error("json::at: value is not an array");
    const neojson::json* el = nullptr;
    if (all_native) {
        const auto* arr = cur->get_ptr<const neojson::json::array_t*>();
        if (idx >= arr->size()) throw out_of_range("json::at: array index out of range");
        el = &(*arr)[idx];
    } else {
        if (idx >= cur->size()) throw out_of_range("json::at: array index out of range");
        el = &(*cur)[idx];
    }
    if (detail::JsonAccess::is_borrowed_box_view(*this)) {
        return detail::JsonAccess::make_subview_from_owner(*el, doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
    }
    JsonMutBox*         mb          = detail::JsonAccess::ensure_shared_box(*this);
    const std::uint64_t child_epoch = path_ ? handle_epoch_ : mb->replace_epoch.load(std::memory_order_acquire);
    return detail::JsonAccess::make_path_handle(box_, extend_path(path_, idx), doc_id_, child_epoch, true);
}

json json::at(const char* key) const {
    if (!key) throw type_error("json::at: null key");
    return detail::JsonAccess::at_const_sv(*this, std::string_view(key));
}

json json::at(const std::string& key) const {
    return detail::JsonAccess::at_const_sv(*this, std::string_view(key));
}

json json::at(size_t idx) const {
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        if (br->kind != detail::JsonBuilderNode::Kind::Array) {
            throw type_error("json::at: value is not an array");
        }
        if (idx >= br->arr.count) throw out_of_range("json::at: array index out of range");
        const detail::JsonBuilderNode::Item* cur = br->arr.head;
        for (size_t i = 0; i < idx && cur; ++i) cur = cur->next;
        if (!cur) throw out_of_range("json::at: array index out of range");
        json fast_out;
        if (detail::JsonAccess::try_make_builder_scalar_subview(
                cur->value, imm_->all_native_containers, doc_id_, fast_out)) {
            return fast_out;
        }
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!v || !v->is_array()) throw type_error("json::at: value is not an array");
    if (all_native) {
        const auto* arr = v->get_ptr<const neojson::json::array_t*>();
        if (idx >= arr->size()) throw out_of_range("json::at: array index out of range");
        return detail::JsonAccess::make_subview_from_owner((*arr)[idx], doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
    }
    if (idx >= v->size()) throw out_of_range("json::at: array index out of range");
    return detail::JsonAccess::make_subview_from_owner((*v)[idx], doc_id_, detail::JsonAccess::owner_imm_ptr(*this, b));
}

json json::front() {
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    if (!v || !v->is_array()) throw type_error("json::front: value is not an array");
    if (v->empty()) throw out_of_range("json::front: empty array");
    return at(std::size_t{0});
}

json json::back() {
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    if (!v || !v->is_array()) throw type_error("json::back: value is not an array");
    const std::size_t n = v->size();
    if (n == 0) throw out_of_range("json::back: empty array");
    return at(n - 1);
}

json json::front() const {
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    if (!v || !v->is_array()) throw type_error("json::front: value is not an array");
    if (v->empty()) throw out_of_range("json::front: empty array");
    return at(std::size_t{0});
}

json json::back() const {
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    if (!v || !v->is_array()) throw type_error("json::back: value is not an array");
    const std::size_t n = v->size();
    if (n == 0) throw out_of_range("json::back: empty array");
    return at(n - 1);
}

bool json::contains(const char* key) const {
    detail::note_v3_member_lookup();
    if (!key) return false;
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        const std::string_view sv(key);
        return br->kind == detail::JsonBuilderNode::Kind::Object &&
               find_builder_member(br, sv, key_bloom_mask(sv)) != nullptr;
    }
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_object() && v->contains(std::string_view(key));
}

bool json::contains(const std::string& key) const {
    detail::note_v3_member_lookup();
    if (const auto* br = detail::JsonAccess::fast_builder_root(*this)) {
        const std::string_view sv(key);
        return br->kind == detail::JsonBuilderNode::Kind::Object &&
               find_builder_member(br, sv, key_bloom_mask(sv)) != nullptr;
    }
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    return v && v->is_object() && v->contains(std::string_view(key));
}

std::size_t json::erase(const std::string& key) {
    if (doc_id_ == 0) return 0;
    bool           in_replaced_slot = false;
    neojson::json* cur              = nullptr;
    JsonMutBox*    b                = box_raw_.load(std::memory_order_acquire);
    if (b && !detail::JsonAccess::is_borrowed_box_view(*this)) {
        imm_.reset();
        view_node_     = nullptr;
        inline_native_ = true;
        if (is_subview_) {
            is_subview_ = false;
            doc_id_     = next_doc_id();
        }
        detach_box_imm(*b);
        inline_slot(storage_) = neojson::json();
        cur = resolve_target_in_box(*b, path_.get(), handle_epoch_, false, in_replaced_slot);
    } else {
        cur = detail::JsonAccess::resolve_direct_mutable(*this, false);
    }
    if (!cur || !cur->is_object()) return 0;
    if (b && !view_node_ && !is_subview_ && !in_replaced_slot) {
        const std::uint8_t child_depth = static_cast<std::uint8_t>(std::min<std::size_t>(15, path_depth_ + 1));
        if (has_other_handle_at_or_below(*b, child_depth, 0)) {
            const auto it = cur->find(std::string_view(key));
            if (it == cur->end()) return 0;
            neojson::json     old_val = std::move(*it);
            const std::size_t erased  = cur->erase(std::string_view(key));
            if (erased > 0) {
                (void)record_replacement_if_aliased(*b, extend_path(path_, key), std::move(old_val), 0);
            }
            return erased;
        }
    }
    return cur->erase(std::string_view(key));
}

void json::push_back(const json& v) {
    const JsonMutBox* vbox_pre = v.box_raw_.load(std::memory_order_acquire);
    const bool        raw_src  = (vbox_pre && vbox_pre->has_raw);
    neojson::json*    cur      = raw_src ? detail::JsonAccess::resolve_mutable(*this, true)
                                         : detail::JsonAccess::resolve_direct_mutable(*this, true);
    if (!cur) return;
    if (cur->is_null()) *cur = neojson::json::array();
    if (!cur->is_array()) throw type_error("json::push_back: value is not an array");
    auto*                arr        = cur->get_ptr<neojson::json::array_t*>();
    const JsonMutBox*    vbox       = nullptr;
    const JsonImmDoc*    vimm       = nullptr;
    bool                 src_native = false;
    const neojson::json* src        = detail::JsonAccess::resolve_const_full(v, vbox, vimm, src_native);
    if (!src) {
        arr->push_back(neojson::json());
    } else if (raw_src && vbox) {
        neojson::json copied;
        detail::JsonAccess::clone_node_for_box(JsonNode(src, vbox, src_native), *box_, copied);
        arr->push_back(std::move(copied));
    } else if (is_nonempty_container(*src)) {
        if (src_native) {
            arr->push_back(clone_to_native_tree(*src, true));
        } else if (is_small_container_tree(*src)) {
            arr->push_back(clone_to_native_tree(*src, false));
        } else {
            if (box_) box_->all_native_containers = false;
            else inline_native_ = false;
            arr->push_back(neojson::json(*src));
        }
    } else {
        arr->push_back(src->is_object()
                           ? neojson::json::object()
                           : (src->is_array() ? neojson::json::array() : neojson::json(*src)));
    }
}

void json::push_back(json&& v) {
    const JsonMutBox* vbox_pre = v.box_raw_.load(std::memory_order_acquire);
    const bool        raw_src  = (vbox_pre && vbox_pre->has_raw);
    neojson::json*    cur      = raw_src ? detail::JsonAccess::resolve_mutable(*this, true)
                                         : detail::JsonAccess::resolve_direct_mutable(*this, true);
    if (!cur) return;
    if (cur->is_null()) *cur = neojson::json::array();
    if (!cur->is_array()) throw type_error("json::push_back: value is not an array");
    auto*                arr        = cur->get_ptr<neojson::json::array_t*>();
    const JsonMutBox*    vbox       = nullptr;
    const JsonImmDoc*    vimm       = nullptr;
    bool                 src_native = false;
    const neojson::json* src        = detail::JsonAccess::resolve_const_full(v, vbox, vimm, src_native);
    if (!src) {
        arr->push_back(neojson::json());
    } else if (!vbox && !v.imm_ && !v.is_subview_) {
        if (!v.inline_native_ && is_nonempty_container(*src)) {
            if (box_) box_->all_native_containers = false;
            else inline_native_ = false;
        }
        arr->push_back(std::move(inline_slot(v.storage_)));
        v.inline_native_ = true;
        v.doc_id_        = 0;
    } else if (!vbox && v.imm_ && !v.view_node_ && !v.is_subview_ && !v.imm_->pair_state &&
               !v.imm_->builder_state && !v.imm_->shared_ever.load(std::memory_order_acquire)) {
        if (!v.imm_->all_native_containers && is_nonempty_container(*src)) {
            if (box_) box_->all_native_containers = false;
            else inline_native_ = false;
        }
        arr->push_back(std::move(const_cast<JsonImmDoc*>(v.imm_.get())->value));
        v.imm_.reset();
        v.doc_id_ = 0;
    } else if (vbox && !vbox->imm && !raw_src && v.box_.use_count() == 1 && !v.path_ &&
               !v.view_node_ && !v.is_subview_) {
        if (!vbox->all_native_containers && is_nonempty_container(*src)) {
            if (box_) box_->all_native_containers = false;
            else inline_native_ = false;
        }
        arr->push_back(std::move(v.box_->root));
        detail::JsonAccess::clear_box_exclusive(v);
        v.doc_id_ = 0;
    } else if (raw_src && vbox) {
        neojson::json copied;
        detail::JsonAccess::clone_node_for_box(JsonNode(src, vbox, src_native), *box_, copied);
        arr->push_back(std::move(copied));
    } else if (is_nonempty_container(*src)) {
        if (src_native) {
            arr->push_back(clone_to_native_tree(*src, true));
        } else if (is_small_container_tree(*src)) {
            arr->push_back(clone_to_native_tree(*src, false));
        } else {
            if (box_) box_->all_native_containers = false;
            else inline_native_ = false;
            arr->push_back(neojson::json(*src));
        }
    } else {
        arr->push_back(src->is_object()
                           ? neojson::json::object()
                           : (src->is_array() ? neojson::json::array() : neojson::json(*src)));
    }
}

std::string json::dump(int indent) const {
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!v) return "null";
    std::string out;
    out.reserve(64);
    const bool has_raw = (b && b->has_raw);
    const bool pretty  = (indent > 0);
    bool       ok      = false;
    if (all_native) {
        ok = has_raw ? append_dump_value<true, true>(out, *v, b, pretty, 0)
                     : append_dump_value<true, false>(out, *v, nullptr, pretty, 0);
    } else {
        ok = has_raw ? append_dump_value<false, true>(out, *v, b, pretty, 0)
                     : append_dump_value<false, false>(out, *v, nullptr, pretty, 0);
    }
    if (!ok) return "";
    return out;
}

bool json::operator==(const json& other) const {
    static const neojson::json kNull;
    const JsonMutBox*          lb = nullptr;
    const JsonMutBox*          rb = nullptr;
    const neojson::json*       l  = detail::JsonAccess::resolve_const_with_box(*this, lb);
    const neojson::json*       r  = detail::JsonAccess::resolve_const_with_box(other, rb);
    return nodes_equal_iterative(l ? l : &kNull, lb, r ? r : &kNull, rb);
}

// ===========================================================================
// Specializations of json::get<T>()
// ===========================================================================

namespace {

std::int64_t extract_signed(const neojson::json& v) {
    if (v.is_number_integer()) return *v.get_ptr<const std::int64_t*>();
    if (v.is_number_unsigned()) return static_cast<std::int64_t>(*v.get_ptr<const std::uint64_t*>());
    if (v.is_number_float()) return static_cast<std::int64_t>(*v.get_ptr<const double*>());
    throw json::type_error("json::get: expected number");
}

std::uint64_t extract_unsigned(const neojson::json& v) {
    if (v.is_number_unsigned()) return *v.get_ptr<const std::uint64_t*>();
    if (v.is_number_integer()) return static_cast<std::uint64_t>(*v.get_ptr<const std::int64_t*>());
    if (v.is_number_float()) return static_cast<std::uint64_t>(*v.get_ptr<const double*>());
    throw json::type_error("json::get: expected number");
}

const neojson::json& require_value(const json& j) {
    const neojson::json* v = detail::JsonAccess::resolve_const(j);
    if (!v) throw json::type_error("json::get: null handle");
    return *v;
}

}  // namespace

template <>
NEOGRAPH_API json json::get<json>() const {
    return *this;
}

template <>
NEOGRAPH_API std::string json::get<std::string>() const {
    const auto& v = require_value(*this);
    if (!v.is_string()) throw type_error("json::get<std::string>: value is not a string");
    return *v.get_ptr<const std::string*>();
}

template <>
NEOGRAPH_API std::string_view json::get<std::string_view>() const {
    const auto& v = require_value(*this);
    if (!v.is_string()) throw type_error("json::get<std::string_view>: value is not a string");
    const std::string* sp = v.get_ptr<const std::string*>();
    return std::string_view(*sp);
}

template <>
NEOGRAPH_API bool json::get<bool>() const {
    const auto& v = require_value(*this);
    if (!v.is_boolean()) throw type_error("json::get<bool>: value is not a boolean");
    return *v.get_ptr<const bool*>();
}

template <>
NEOGRAPH_API int json::get<int>() const {
    return static_cast<int>(extract_signed(require_value(*this)));
}

template <>
NEOGRAPH_API unsigned json::get<unsigned>() const {
    return static_cast<unsigned>(extract_unsigned(require_value(*this)));
}

template <>
NEOGRAPH_API long json::get<long>() const {
    return static_cast<long>(extract_signed(require_value(*this)));
}

template <>
NEOGRAPH_API unsigned long json::get<unsigned long>() const {
    return static_cast<unsigned long>(extract_unsigned(require_value(*this)));
}

template <>
NEOGRAPH_API long long json::get<long long>() const {
    return static_cast<long long>(extract_signed(require_value(*this)));
}

template <>
NEOGRAPH_API unsigned long long json::get<unsigned long long>() const {
    return static_cast<unsigned long long>(extract_unsigned(require_value(*this)));
}

template <>
NEOGRAPH_API double json::get<double>() const {
    const auto& v = require_value(*this);
    if (v.is_number_float()) return *v.get_ptr<const double*>();
    if (v.is_number_integer()) return static_cast<double>(*v.get_ptr<const std::int64_t*>());
    if (v.is_number_unsigned()) return static_cast<double>(*v.get_ptr<const std::uint64_t*>());
    throw type_error("json::get<double>: value is not a number");
}

template <>
NEOGRAPH_API float json::get<float>() const {
    return static_cast<float>(get<double>());
}

template <>
NEOGRAPH_API std::vector<std::string> json::get<std::vector<std::string>>() const {
    const auto& v = require_value(*this);
    if (!v.is_array()) throw type_error("json::get<vector<string>>: value is not an array");
    std::vector<std::string> out;
    out.reserve(v.size());
    for (auto it = v.cbegin(); it != v.cend(); ++it) {
        if (it->is_string()) out.push_back(*it->get_ptr<const std::string*>());
    }
    return out;
}

// ===========================================================================
// json::iterator
// ===========================================================================

struct NativeIterState {
    const void* cur = nullptr;
    const void* end = nullptr;
};
static_assert(sizeof(NativeIterState) <= 16 && alignof(NativeIterState) <= 8 &&
                  std::is_trivially_copyable_v<NativeIterState>,
              "NativeIterState must fit in neograph::json::iterator storage");

json::iterator::iterator() noexcept {
    ::new (iter_) neojson::json::const_iterator();
}

json::iterator::iterator(const iterator& other)
    : keepalive_(other.keepalive_),
      imm_keepalive_(other.imm_keepalive_),
      node_(other.node_),
      mut_box_(other.mut_box_),
      base_path_(other.base_path_),
      keys_(other.keys_),
      doc_id_(other.doc_id_),
      base_epoch_(other.base_epoch_),
      parent_id_(other.parent_id_),
      idx_(other.idx_),
      count_(other.count_),
      is_object_(other.is_object_),
      done_(other.done_),
      native_fast_(other.native_fast_) {
    if (native_fast_) {
        std::memcpy(iter_, other.iter_, sizeof(NativeIterState));
    } else {
        ::new (iter_) neojson::json::const_iterator(*iter_slot(other.iter_));
    }
}

json::iterator::iterator(iterator&& other) noexcept
    : keepalive_(std::move(other.keepalive_)),
      imm_keepalive_(std::move(other.imm_keepalive_)),
      node_(other.node_),
      mut_box_(std::move(other.mut_box_)),
      base_path_(std::move(other.base_path_)),
      keys_(std::move(other.keys_)),
      doc_id_(other.doc_id_),
      base_epoch_(other.base_epoch_),
      parent_id_(other.parent_id_),
      idx_(other.idx_),
      count_(other.count_),
      is_object_(other.is_object_),
      done_(other.done_),
      native_fast_(other.native_fast_) {
    if (native_fast_) {
        std::memcpy(iter_, other.iter_, sizeof(NativeIterState));
    } else {
        ::new (iter_) neojson::json::const_iterator(*iter_slot(other.iter_));
    }
    other.done_ = true;
}

json::iterator& json::iterator::operator=(const iterator& other) {
    if (this == &other) return *this;
    using ConstIter = neojson::json::const_iterator;
    keepalive_     = other.keepalive_;
    imm_keepalive_ = other.imm_keepalive_;
    node_          = other.node_;
    if (other.native_fast_) {
        if (!native_fast_) {
            iter_slot(iter_)->~ConstIter();
        }
        std::memcpy(iter_, other.iter_, sizeof(NativeIterState));
    } else if (native_fast_) {
        ::new (iter_) ConstIter(*iter_slot(other.iter_));
    } else {
        *iter_slot(iter_) = *iter_slot(other.iter_);
    }
    native_fast_ = other.native_fast_;
    mut_box_     = other.mut_box_;
    base_path_   = other.base_path_;
    keys_        = other.keys_;
    doc_id_      = other.doc_id_;
    base_epoch_  = other.base_epoch_;
    parent_id_   = other.parent_id_;
    idx_         = other.idx_;
    count_       = other.count_;
    is_object_   = other.is_object_;
    done_        = other.done_;
    return *this;
}

json::iterator& json::iterator::operator=(iterator&& other) noexcept {
    if (this == &other) return *this;
    using ConstIter = neojson::json::const_iterator;
    keepalive_     = std::move(other.keepalive_);
    imm_keepalive_ = std::move(other.imm_keepalive_);
    node_          = other.node_;
    if (other.native_fast_) {
        if (!native_fast_) {
            iter_slot(iter_)->~ConstIter();
        }
        std::memcpy(iter_, other.iter_, sizeof(NativeIterState));
    } else if (native_fast_) {
        ::new (iter_) ConstIter(*iter_slot(other.iter_));
    } else {
        *iter_slot(iter_) = *iter_slot(other.iter_);
    }
    native_fast_ = other.native_fast_;
    mut_box_     = std::move(other.mut_box_);
    base_path_   = std::move(other.base_path_);
    keys_        = std::move(other.keys_);
    doc_id_      = other.doc_id_;
    base_epoch_  = other.base_epoch_;
    parent_id_   = other.parent_id_;
    idx_         = other.idx_;
    count_       = other.count_;
    is_object_   = other.is_object_;
    done_        = other.done_;
    other.done_  = true;
    return *this;
}

json::iterator::~iterator() {
    if (!native_fast_) {
        using ConstIter = neojson::json::const_iterator;
        iter_slot(iter_)->~ConstIter();
    }
}

bool json::iterator::operator==(const iterator& o) const {
    if (done_ != o.done_) return false;
    if (done_) return true;
    if (mut_box_ || o.mut_box_) {
        return mut_box_.get() == o.mut_box_.get() && is_object_ == o.is_object_ && idx_ == o.idx_ &&
               paths_equal(base_path_.get(), o.base_path_.get());
    }
    if (native_fast_ || o.native_fast_) {
        if (native_fast_ != o.native_fast_) return false;
        NativeIterState a;
        NativeIterState b;
        std::memcpy(&a, iter_, sizeof(a));
        std::memcpy(&b, o.iter_, sizeof(b));
        return parent_id_ == o.parent_id_ && a.cur == b.cur;
    }
    return parent_id_ == o.parent_id_ && *iter_slot(iter_) == *iter_slot(o.iter_);
}

json json::iterator::operator*() const {
    return value();
}

json::iterator& json::iterator::operator++() {
    if (done_) return *this;
    if (mut_box_) {
        ++idx_;
        if (idx_ >= count_) done_ = true;
        return *this;
    }
    if (native_fast_) {
        NativeIterState st;
        std::memcpy(&st, iter_, sizeof(st));
        if (is_object_) {
            st.cur = static_cast<const neojson::json::object_t::value_type*>(st.cur) + 1;
        } else {
            st.cur = static_cast<const neojson::json*>(st.cur) + 1;
        }
        ++idx_;
        if (st.cur == st.end) done_ = true;
        std::memcpy(iter_, &st, sizeof(st));
        return *this;
    }
    if (!node_) return *this;
    const auto* ctn = static_cast<const neojson::json*>(node_);
    ++(*iter_slot(iter_));
    ++idx_;
    if (*iter_slot(iter_) == ctn->cend()) done_ = true;
    return *this;
}

std::string json::iterator::key() const {
    if (done_ || !is_object_) return "";
    if (mut_box_) {
        return (keys_ && idx_ < keys_->size()) ? (*keys_)[idx_] : "";
    }
    if (native_fast_) {
        NativeIterState st;
        std::memcpy(&st, iter_, sizeof(st));
        return static_cast<const neojson::json::object_t::value_type*>(st.cur)->first;
    }
    return iter_slot(iter_)->key();
}

json json::iterator::value() const {
    if (done_) return json();
    if (mut_box_) {
        if (is_object_) {
            if (!keys_ || idx_ >= keys_->size()) return json();
            return detail::JsonAccess::make_path_handle(
                mut_box_, extend_path(base_path_, (*keys_)[idx_]), doc_id_, base_epoch_, false);
        }
        return detail::JsonAccess::make_path_handle(
            mut_box_, extend_path(base_path_, idx_), doc_id_, base_epoch_, false);
    }
    if (native_fast_) {
        NativeIterState st;
        std::memcpy(&st, iter_, sizeof(st));
        const neojson::json& child =
            is_object_ ? static_cast<const neojson::json::object_t::value_type*>(st.cur)->second
                       : *static_cast<const neojson::json*>(st.cur);
        return detail::JsonAccess::make_subview_from_owner(child, doc_id_, imm_keepalive_);
    }
    return detail::JsonAccess::make_subview_from_owner(*(*iter_slot(iter_)), doc_id_, imm_keepalive_);
}

json::iterator json::begin() {
    if (is_subview_ || view_node_) return static_cast<const json*>(this)->begin();
    const neojson::json* v = detail::JsonAccess::resolve_const(*this);
    if (!v || (!v->is_array() && !v->is_object()) || v->empty()) return end();
    JsonMutBox*          b          = detail::JsonAccess::ensure_shared_box(*this);
    const JsonMutBox*    cb_ignored = nullptr;
    const detail::JsonImmDoc* ci    = nullptr;
    bool                 all_native = false;
    const neojson::json* bv         = detail::JsonAccess::resolve_const_full(*this, cb_ignored, ci, all_native);
    if (!bv || (!bv->is_array() && !bv->is_object()) || bv->empty()) return end();
    iterator it;
    it.mut_box_    = box_;
    it.base_path_  = path_;
    it.parent_id_  = static_cast<const void*>(bv);
    it.doc_id_     = doc_id_;
    it.base_epoch_ = path_ ? handle_epoch_ : b->replace_epoch.load(std::memory_order_acquire);
    it.idx_        = 0;
    if (bv->is_object()) {
        auto keys = std::make_shared<std::vector<std::string>>();
        if (all_native) {
            const auto* obj = bv->get_ptr<const neojson::json::object_t*>();
            keys->reserve(obj->size());
            for (const auto& kv : *obj) keys->push_back(kv.first);
        } else {
            keys->reserve(bv->size());
            for (auto ci_it = bv->cbegin(); ci_it != bv->cend(); ++ci_it) {
                keys->push_back(ci_it.key());
            }
        }
        it.count_     = keys->size();
        it.keys_      = std::move(keys);
        it.is_object_ = true;
    } else {
        it.count_     = all_native ? bv->get_ptr<const neojson::json::array_t*>()->size() : bv->size();
        it.is_object_ = false;
    }
    it.done_ = (it.count_ == 0);
    return it;
}

json::iterator json::end() {
    iterator it;
    it.parent_id_ = nullptr;
    it.done_      = true;
    return it;
}

json::iterator json::begin() const {
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = detail::JsonAccess::resolve_const_full(*this, b, imm, all_native);
    if (!v || (!v->is_array() && !v->is_object()) || v->empty()) return end();
    iterator    it;
    const auto& imm_ref = detail::JsonAccess::owner_imm_ptr(*this, b);
    bool        held_ok = false;
    if (imm_ref) {
        mark_imm_shared(imm_ref.get());
        it.imm_keepalive_ = imm_ref;
        it.node_          = v;
        held_ok           = true;
    } else if (b) {
        it.keepalive_ = box_;
        it.node_      = v;
        held_ok       = true;
    } else {
        auto held = std::make_shared<neojson::json>(all_native ? clone_to_native_tree(*v, true) : neojson::json(*v));
        it.node_      = held.get();
        it.keepalive_ = std::move(held);
        held_ok       = true;
    }
    const auto* ctn   = static_cast<const neojson::json*>(it.node_);
    it.is_object_     = ctn->is_object();
    if (all_native && held_ok) {
        it.native_fast_ = true;
        NativeIterState st;
        if (it.is_object_) {
            const auto* obj = ctn->get_ptr<const neojson::json::object_t*>();
            st.cur          = obj->data();
            st.end          = obj->data() + obj->size();
        } else {
            const auto* arr = ctn->get_ptr<const neojson::json::array_t*>();
            st.cur          = arr->data();
            st.end          = arr->data() + arr->size();
        }
        std::memcpy(it.iter_, &st, sizeof(st));
    } else {
        *iter_slot(it.iter_) = ctn->cbegin();
    }
    it.parent_id_ = it.node_;
    it.doc_id_    = doc_id_;
    it.idx_       = 0;
    it.done_      = false;
    return it;
}

json::iterator json::end() const {
    iterator it;
    it.parent_id_ = nullptr;
    it.done_      = true;
    return it;
}

namespace detail {

json::iterator JsonAccess::find_mut_sv(json& self, std::string_view key) {
    note_v3_member_lookup();
    if (self.is_subview_ || self.view_node_) return find_const_sv(self, key);
    const neojson::json* v = resolve_const(self);
    if (!v || !v->is_object() || !v->contains(key)) return self.end();
    JsonMutBox*          b          = ensure_shared_box(self);
    const JsonMutBox*    cb_ignored = nullptr;
    const JsonImmDoc*    ci_ignored = nullptr;
    bool                 all_native = false;
    const neojson::json* bv         = resolve_const_full(self, cb_ignored, ci_ignored, all_native);
    if (!bv || !bv->is_object()) return self.end();
    auto keys = std::make_shared<std::vector<std::string>>();
    std::size_t found_idx = 0;
    bool        found     = false;
    if (all_native) {
        const auto* obj = bv->get_ptr<const neojson::json::object_t*>();
        keys->reserve(obj->size());
        for (const auto& kv : *obj) {
            if (!found && kv.first == key) {
                found_idx = keys->size();
                found     = true;
            }
            keys->push_back(kv.first);
        }
    } else {
        keys->reserve(bv->size());
        for (auto ci = bv->cbegin(); ci != bv->cend(); ++ci) {
            if (!found && ci.key() == key) {
                found_idx = keys->size();
                found     = true;
            }
            keys->push_back(ci.key());
        }
    }
    if (!found) return self.end();
    json::iterator it;
    it.mut_box_    = self.box_;
    it.base_path_  = self.path_;
    it.count_      = keys->size();
    it.keys_       = std::move(keys);
    it.parent_id_  = static_cast<const void*>(bv);
    it.doc_id_     = self.doc_id_;
    it.base_epoch_ = self.path_ ? self.handle_epoch_ : b->replace_epoch.load(std::memory_order_acquire);
    it.idx_        = found_idx;
    it.is_object_  = true;
    it.done_       = false;
    return it;
}

json::iterator JsonAccess::find_const_sv(const json& self, std::string_view key) {
    note_v3_member_lookup();
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = resolve_const_full(self, b, imm, all_native);
    if (!v || !v->is_object()) return self.end();
    json::iterator it;
    const auto&    imm_ref = owner_imm_ptr(self, b);
    if (imm_ref) {
        if (all_native) {
            const auto* obj   = v->get_ptr<const neojson::json::object_t*>();
            const auto  found = obj->find(key);
            if (found == obj->cend()) return self.end();
            mark_imm_shared(imm_ref.get());
            it.imm_keepalive_ = imm_ref;
            it.node_          = v;
            it.native_fast_   = true;
            NativeIterState st{&(*found), obj->data() + obj->size()};
            std::memcpy(it.iter_, &st, sizeof(st));
        } else {
            const auto found = v->find(key);
            if (found == v->cend()) return self.end();
            mark_imm_shared(imm_ref.get());
            it.imm_keepalive_    = imm_ref;
            it.node_             = v;
            *iter_slot(it.iter_) = found;
        }
    } else if (b) {
        if (all_native) {
            const auto* obj   = v->get_ptr<const neojson::json::object_t*>();
            const auto  found = obj->find(key);
            if (found == obj->cend()) return self.end();
            it.keepalive_   = self.box_;
            it.node_        = v;
            it.native_fast_ = true;
            NativeIterState st{&(*found), obj->data() + obj->size()};
            std::memcpy(it.iter_, &st, sizeof(st));
        } else {
            const auto found = v->find(key);
            if (found == v->cend()) return self.end();
            it.keepalive_        = self.box_;
            it.node_             = v;
            *iter_slot(it.iter_) = found;
        }
    } else {
        if (!v->contains(key)) return self.end();
        auto held = std::make_shared<neojson::json>(all_native ? clone_to_native_tree(*v, true) : neojson::json(*v));
        if (all_native) {
            const auto* obj   = held->get_ptr<const neojson::json::object_t*>();
            const auto  found = obj->find(key);
            if (found == obj->cend()) return self.end();
            it.node_        = held.get();
            it.native_fast_ = true;
            NativeIterState st{&(*found), obj->data() + obj->size()};
            std::memcpy(it.iter_, &st, sizeof(st));
            it.keepalive_ = std::move(held);
        } else {
            const auto found = held->find(key);
            if (found == held->cend()) return self.end();
            it.node_             = held.get();
            *iter_slot(it.iter_) = found;
            it.keepalive_        = std::move(held);
        }
    }
    it.parent_id_ = it.node_;
    it.doc_id_    = self.doc_id_;
    it.idx_       = 0;
    it.is_object_ = true;
    it.done_      = false;
    return it;
}

}  // namespace detail

json::iterator json::find(const std::string& key) {
    return detail::JsonAccess::find_mut_sv(*this, std::string_view(key));
}

json::iterator json::find(const char* key) {
    return key ? detail::JsonAccess::find_mut_sv(*this, std::string_view(key)) : end();
}

json::iterator json::find(const std::string& key) const {
    return detail::JsonAccess::find_const_sv(*this, std::string_view(key));
}

json::iterator json::find(const char* key) const {
    return key ? detail::JsonAccess::find_const_sv(*this, std::string_view(key)) : end();
}

// ===========================================================================
// detail::JsonNode, detail::JsonTree, detail::JsonBuilder
// ===========================================================================

namespace detail {

namespace {

constexpr std::size_t kCanonMaterializedNumberBytes        = 32;
constexpr std::size_t kCanonMaterializedControlEscapeBytes = 6;
constexpr std::size_t kCanonMaterializedQuotedEscapeBytes  = 2;

NEOGRAPH_FORCE_INLINE std::size_t canon_checked_size(std::size_t current, std::size_t additional,
                                                     std::size_t max_bytes) {
    if (additional > max_bytes - current) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB materialized limit");
    }
    return current + additional;
}

inline bool canon_needs_escape(unsigned char byte) noexcept {
    return byte < 0x20u || byte == '"' || byte == '\\';
}

constexpr std::array<std::uint8_t, 256> make_canon_charged_extra_lut() noexcept {
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < 0x20u; ++i) {
        lut[i] = static_cast<std::uint8_t>(kCanonMaterializedControlEscapeBytes - 1);
    }
    lut[static_cast<unsigned char>('"')]  = static_cast<std::uint8_t>(kCanonMaterializedQuotedEscapeBytes - 1);
    lut[static_cast<unsigned char>('\\')] = static_cast<std::uint8_t>(kCanonMaterializedQuotedEscapeBytes - 1);
    return lut;
}

constexpr std::array<std::uint8_t, 256> make_canon_written_extra_lut() noexcept {
    std::array<std::uint8_t, 256> lut{};
    for (std::size_t i = 0; i < 0x20u; ++i) {
        lut[i] = static_cast<std::uint8_t>(kCanonMaterializedControlEscapeBytes - 1);
    }
    for (unsigned char c : {'"', '\\', '\b', '\f', '\n', '\r', '\t'}) {
        lut[c] = static_cast<std::uint8_t>(kCanonMaterializedQuotedEscapeBytes - 1);
    }
    return lut;
}

constexpr std::array<std::uint8_t, 256> kCanonChargedExtra = make_canon_charged_extra_lut();
constexpr std::array<std::uint8_t, 256> kCanonWrittenExtra = make_canon_written_extra_lut();

constexpr std::size_t canon_decimal_digits(std::uint64_t value) noexcept {
    std::size_t digits = 1;
    for (; value >= 10; value /= 10) ++digits;
    return digits;
}

inline std::size_t canon_unescaped_prefix(std::string_view value) noexcept {
    const char* const p     = value.data();
    const std::size_t n     = value.size();
    std::size_t       count = 0;
    if (n < 16) {
        while (count < n && kCanonChargedExtra[static_cast<unsigned char>(p[count])] == 0) ++count;
        return count;
    }
#if defined(NEOGRAPH_JSON_HAS_SSE2)
    const __m128i v_e0     = _mm_set1_epi8(static_cast<char>(0xE0));
    const __m128i v_zero   = _mm_setzero_si128();
    const __m128i v_quote  = _mm_set1_epi8('"');
    const __m128i v_bslash = _mm_set1_epi8('\\');
    while (n - count >= 32) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count + 16));
        const __m128i h0 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v0, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const __m128i h1 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v1, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v1, v_quote), _mm_cmpeq_epi8(v1, v_bslash)));
        if (_mm_movemask_epi8(_mm_or_si128(h0, h1)) != 0) {
            const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
            if (m0 != 0) return count + ctz32(m0);
            const unsigned m1 = static_cast<unsigned>(_mm_movemask_epi8(h1));
            return count + 16 + ctz32(m1);
        }
        count += 32;
    }
    if (n - count >= 16) {
        const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + count));
        const __m128i h0 = _mm_or_si128(
            _mm_cmpeq_epi8(_mm_and_si128(v0, v_e0), v_zero),
            _mm_or_si128(_mm_cmpeq_epi8(v0, v_quote), _mm_cmpeq_epi8(v0, v_bslash)));
        const unsigned m0 = static_cast<unsigned>(_mm_movemask_epi8(h0));
        if (m0 != 0) return count + ctz32(m0);
        count += 16;
    }
#elif defined(NEOGRAPH_JSON_HAS_NEON) && defined(__aarch64__)
    const uint8x16_t v_e0     = vdupq_n_u8(0xE0);
    const uint8x16_t v_quote  = vdupq_n_u8('"');
    const uint8x16_t v_bslash = vdupq_n_u8('\\');
    while (n - count >= 16) {
        const uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p + count));
        const uint8x16_t hit = vorrq_u8(
            vceqzq_u8(vandq_u8(v, v_e0)),
            vorrq_u8(vceqq_u8(v, v_quote), vceqq_u8(v, v_bslash)));
        if (vmaxvq_u8(hit) != 0) break;
        count += 16;
    }
#else
    while (n - count >= sizeof(std::uint64_t)) {
        std::uint64_t word;
        std::memcpy(&word, p + count, sizeof(word));
        const bool control = ((word - 0x2020202020202020ULL) & ~word & kDumpByteHighs) != 0;
        if (control || dump_has_zero_byte(word ^ 0x2222222222222222ULL) ||
            dump_has_zero_byte(word ^ 0x5c5c5c5c5c5c5c5cULL)) {
            break;
        }
        count += sizeof(word);
    }
#endif
    while (count < n && kCanonChargedExtra[static_cast<unsigned char>(p[count])] == 0) ++count;
    return count;
}

struct CanonSizes {
    std::size_t charged = 0;
    std::size_t written = 0;
};

template <bool kWritten>
CanonSizes canon_string_sizes(std::string_view value, std::size_t max_bytes,
                              CanonicalJsonWorkCounts* counts) {
    CanonSizes sizes;
    sizes.charged = canon_checked_size(2, value.size(), max_bytes);
    if constexpr (kWritten) sizes.written = sizes.charged;
    if (counts) ++counts->string_byte_passes;
    const char* const p     = value.data();
    const std::size_t n     = value.size();
    std::size_t       index = canon_unescaped_prefix(value);
    if (index == n) return sizes;
    while (index < n) {
        const auto byte = static_cast<unsigned char>(p[index]);
        if (kCanonChargedExtra[byte] == 0) {
            index += canon_unescaped_prefix(std::string_view(p + index, n - index));
        } else {
            do {
                const auto ec = static_cast<unsigned char>(p[index]);
                sizes.charged = canon_checked_size(sizes.charged, kCanonChargedExtra[ec], max_bytes);
                if constexpr (kWritten) sizes.written += kCanonWrittenExtra[ec];
                ++index;
            } while (index < n && kCanonChargedExtra[static_cast<unsigned char>(p[index])] != 0);
        }
    }
    return sizes;
}

template <bool kAllNative, bool kHasRaw, bool kWritten>
CanonSizes canon_measure_node(const neojson::json& v, const JsonMutBox* box, std::size_t depth,
                              std::size_t max_depth, std::size_t max_bytes, const void* watch_part,
                              CanonicalMeasureResult& out, CanonicalJsonWorkCounts* counts);

template <bool kAllNative, bool kHasRaw, bool kWritten>
NEOGRAPH_NOINLINE CanonSizes canon_measure_node_scalar_or_empty(
    const neojson::json& v, const JsonMutBox* box, std::size_t depth, std::size_t max_depth,
    std::size_t max_bytes, const void* watch_part, CanonicalMeasureResult& out,
    CanonicalJsonWorkCounts* counts) {
    if (depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    CanonSizes sizes;
    using vt = neojson::json::value_t;
    switch (v.type()) {
        case vt::null:
            sizes = {4, 4};
            break;
        case vt::boolean: {
            const std::size_t len = (*v.get_ptr<const bool*>()) ? 4 : 5;
            sizes                 = {len, len};
            break;
        }
        case vt::number_unsigned:
            if constexpr (kWritten) {
                sizes = {kCanonMaterializedNumberBytes,
                         canon_decimal_digits(*v.get_ptr<const std::uint64_t*>())};
            } else {
                sizes = {kCanonMaterializedNumberBytes, 0};
            }
            break;
        case vt::number_integer:
            if constexpr (kWritten) {
                const std::int64_t  n   = *v.get_ptr<const std::int64_t*>();
                const std::uint64_t mag = n < 0 ? 0ULL - static_cast<std::uint64_t>(n)
                                                : static_cast<std::uint64_t>(n);
                sizes = {kCanonMaterializedNumberBytes, (n < 0 ? 1u : 0u) + canon_decimal_digits(mag)};
            } else {
                sizes = {kCanonMaterializedNumberBytes, 0};
            }
            break;
        case vt::number_float:
            sizes = {kCanonMaterializedNumberBytes, kWritten ? kCanonMaterializedNumberBytes : 0};
            break;
        case vt::string: {
            if constexpr (kHasRaw) {
                std::string_view raw_sv;
                if (try_decode_raw(&v, box, raw_sv)) {
                    throw std::invalid_argument("Program JSON contains an unsupported value");
                }
            }
            sizes = canon_string_sizes<kWritten>(*v.get_ptr<const std::string*>(), max_bytes, counts);
            break;
        }
        case vt::array:
        case vt::object:
            sizes = {2, 2};
            break;
        default:
            throw std::invalid_argument("Program JSON contains an unsupported value");
    }
    if (depth > out.deepest) out.deepest = depth;
    if (watch_part && static_cast<const void*>(&v) == watch_part) {
        out.has_part    = true;
        out.part_charge = sizes.charged;
    }
    return sizes;
}

template <bool kAllNative, bool kHasRaw, bool kWritten>
NEOGRAPH_NOINLINE CanonSizes canon_measure_node_iterative(
    const neojson::json& root, const JsonMutBox* box, std::size_t root_depth, std::size_t max_depth,
    std::size_t max_bytes, const void* watch_part, CanonicalMeasureResult& out,
    CanonicalJsonWorkCounts* counts) {
    if (root_depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    if (!is_nonempty_container(root)) {
        return canon_measure_node_scalar_or_empty<kAllNative, kHasRaw, kWritten>(
            root, box, root_depth, max_depth, max_bytes, watch_part, out, counts);
    }
    struct Frame {
        const neojson::json*                    v         = nullptr;
        std::size_t                             depth     = 0;
        CanonSizes                              sizes{2, 2};
        bool                                    first     = true;
        bool                                    is_object = false;
        neojson::json::object_t::const_iterator obj_it{};
        neojson::json::object_t::const_iterator obj_end{};
        neojson::json::array_t::const_iterator  arr_it{};
        neojson::json::array_t::const_iterator  arr_end{};
        neojson::json::const_iterator           gen_it{};
        neojson::json::const_iterator           gen_end{};
    };
    const auto make_frame = [](const neojson::json& container, std::size_t d) {
        Frame f;
        f.v         = &container;
        f.depth     = d;
        f.is_object = container.is_object();
        if constexpr (kAllNative) {
            if (f.is_object) {
                const auto* obj = container.get_ptr<const neojson::json::object_t*>();
                f.obj_it        = obj->cbegin();
                f.obj_end       = obj->cend();
            } else {
                const auto* arr = container.get_ptr<const neojson::json::array_t*>();
                f.arr_it        = arr->cbegin();
                f.arr_end       = arr->cend();
            }
        } else {
            f.gen_it  = container.cbegin();
            f.gen_end = container.cend();
        }
        return f;
    };

    std::vector<Frame> stack;
    stack.push_back(make_frame(root, root_depth));
    CanonSizes completed{};
    bool       has_completed = false;

    while (!stack.empty()) {
        Frame& top = stack.back();
        if (has_completed) {
            top.sizes.charged = canon_checked_size(top.sizes.charged, completed.charged, max_bytes);
            if constexpr (kWritten) top.sizes.written += completed.written;
            has_completed = false;
        }
        const neojson::json* next_child = nullptr;
        if (top.is_object) {
            std::string_view key;
            if constexpr (kAllNative) {
                if (top.obj_it != top.obj_end) {
                    key        = top.obj_it->first;
                    next_child = &top.obj_it->second;
                    ++top.obj_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    key        = top.gen_it.key();
                    next_child = &top.gen_it.value();
                    ++top.gen_it;
                }
            }
            if (next_child) {
                const std::size_t sep = top.first ? 1u : 2u;
                top.first             = false;
                top.sizes.charged     = canon_checked_size(top.sizes.charged, sep, max_bytes);
                if constexpr (kWritten) top.sizes.written += sep;
                const CanonSizes ks = canon_string_sizes<kWritten>(key, max_bytes, counts);
                top.sizes.charged   = canon_checked_size(top.sizes.charged, ks.charged, max_bytes);
                if constexpr (kWritten) top.sizes.written += ks.written;
            }
        } else {
            if constexpr (kAllNative) {
                if (top.arr_it != top.arr_end) {
                    next_child = &(*top.arr_it);
                    ++top.arr_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    next_child = &(*top.gen_it);
                    ++top.gen_it;
                }
            }
            if (next_child) {
                if (!top.first) {
                    top.sizes.charged = canon_checked_size(top.sizes.charged, 1, max_bytes);
                    if constexpr (kWritten) top.sizes.written += 1;
                }
                top.first = false;
            }
        }
        if (!next_child) {
            if (top.depth > out.deepest) out.deepest = top.depth;
            if (watch_part && static_cast<const void*>(top.v) == watch_part) {
                out.has_part    = true;
                out.part_charge = top.sizes.charged;
            }
            completed     = top.sizes;
            has_completed = true;
            stack.pop_back();
            continue;
        }
        const std::size_t child_depth = top.depth + 1;
        if (child_depth > max_depth) {
            throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
        }
        if (is_nonempty_container(*next_child)) {
            stack.push_back(make_frame(*next_child, child_depth));
        } else {
            const CanonSizes part = canon_measure_node_scalar_or_empty<kAllNative, kHasRaw, kWritten>(
                *next_child, box, child_depth, max_depth, max_bytes, watch_part, out, counts);
            top.sizes.charged = canon_checked_size(top.sizes.charged, part.charged, max_bytes);
            if constexpr (kWritten) top.sizes.written += part.written;
        }
    }
    return completed;
}

template <bool kAllNative, bool kHasRaw, bool kWritten>
CanonSizes canon_measure_node(const neojson::json& v, const JsonMutBox* box, std::size_t depth,
                              std::size_t max_depth, std::size_t max_bytes, const void* watch_part,
                              CanonicalMeasureResult& out, CanonicalJsonWorkCounts* counts) {
    if (depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    if (depth >= 32 && is_nonempty_container(v)) {
        return canon_measure_node_iterative<kAllNative, kHasRaw, kWritten>(
            v, box, depth, max_depth, max_bytes, watch_part, out, counts);
    }
    CanonSizes sizes;
    using vt = neojson::json::value_t;
    switch (v.type()) {
        case vt::null:
            sizes = {4, 4};
            break;
        case vt::boolean: {
            const std::size_t len = (*v.get_ptr<const bool*>()) ? 4 : 5;
            sizes                 = {len, len};
            break;
        }
        case vt::number_unsigned:
            if constexpr (kWritten) {
                sizes = {kCanonMaterializedNumberBytes,
                         canon_decimal_digits(*v.get_ptr<const std::uint64_t*>())};
            } else {
                sizes = {kCanonMaterializedNumberBytes, 0};
            }
            break;
        case vt::number_integer:
            if constexpr (kWritten) {
                const std::int64_t  n   = *v.get_ptr<const std::int64_t*>();
                const std::uint64_t mag = n < 0 ? 0ULL - static_cast<std::uint64_t>(n)
                                                : static_cast<std::uint64_t>(n);
                sizes = {kCanonMaterializedNumberBytes, (n < 0 ? 1u : 0u) + canon_decimal_digits(mag)};
            } else {
                sizes = {kCanonMaterializedNumberBytes, 0};
            }
            break;
        case vt::number_float:
            sizes = {kCanonMaterializedNumberBytes, kWritten ? kCanonMaterializedNumberBytes : 0};
            break;
        case vt::string: {
            if constexpr (kHasRaw) {
                std::string_view raw_sv;
                if (try_decode_raw(&v, box, raw_sv)) {
                    throw std::invalid_argument("Program JSON contains an unsupported value");
                }
            }
            sizes = canon_string_sizes<kWritten>(*v.get_ptr<const std::string*>(), max_bytes, counts);
            break;
        }
        case vt::array: {
            sizes      = {2, 2};
            bool first = true;
            const auto add = [&](const CanonSizes& part) {
                sizes.charged = canon_checked_size(sizes.charged, part.charged, max_bytes);
                if constexpr (kWritten) sizes.written += part.written;
            };
            if constexpr (kAllNative) {
                const auto* arr = v.get_ptr<const neojson::json::array_t*>();
                for (const auto& child : *arr) {
                    if (!first) add({1, 1});
                    first = false;
                    add(canon_measure_node<kAllNative, kHasRaw, kWritten>(
                        child, box, depth + 1, max_depth, max_bytes, watch_part, out, counts));
                }
            } else if (!v.empty()) {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    if (!first) add({1, 1});
                    first = false;
                    add(canon_measure_node<kAllNative, kHasRaw, kWritten>(
                        *it, box, depth + 1, max_depth, max_bytes, watch_part, out, counts));
                }
            }
            break;
        }
        case vt::object: {
            sizes      = {2, 2};
            bool first = true;
            const auto add = [&](const CanonSizes& part) {
                sizes.charged = canon_checked_size(sizes.charged, part.charged, max_bytes);
                if constexpr (kWritten) sizes.written += part.written;
            };
            if constexpr (kAllNative) {
                const auto* obj = v.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) {
                    const std::size_t sep = first ? 1u : 2u;
                    first                 = false;
                    add({sep, sep});
                    add(canon_string_sizes<kWritten>(kv.first, max_bytes, counts));
                    add(canon_measure_node<kAllNative, kHasRaw, kWritten>(
                        kv.second, box, depth + 1, max_depth, max_bytes, watch_part, out, counts));
                }
            } else if (!v.empty()) {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    const std::size_t sep = first ? 1u : 2u;
                    first                 = false;
                    add({sep, sep});
                    add(canon_string_sizes<kWritten>(it.key(), max_bytes, counts));
                    add(canon_measure_node<kAllNative, kHasRaw, kWritten>(
                        it.value(), box, depth + 1, max_depth, max_bytes, watch_part, out, counts));
                }
            }
            break;
        }
        default:
            throw std::invalid_argument("Program JSON contains an unsupported value");
    }
    if (depth > out.deepest) out.deepest = depth;
    if (watch_part && static_cast<const void*>(&v) == watch_part) {
        out.has_part    = true;
        out.part_charge = sizes.charged;
    }
    return sizes;
}

[[noreturn]] void throw_invalid_canon_utf8() {
    throw std::invalid_argument("Program canonical JSON rejects invalid UTF-8");
}

NEOGRAPH_FORCE_INLINE void canon_validate_utf8_multibyte(const char* p, std::size_t n,
                                                         std::size_t& index) {
    const auto byte_at = [p](std::size_t offset) noexcept -> unsigned char {
        return static_cast<unsigned char>(p[offset]);
    };
    const auto is_cont = [p, n](std::size_t offset) noexcept -> bool {
        return offset < n && (static_cast<unsigned char>(p[offset]) & 0xc0u) == 0x80u;
    };
    const unsigned char lead = byte_at(index);
    if (lead >= 0xc2u && lead <= 0xdfu) {
        if (!is_cont(index + 1)) throw_invalid_canon_utf8();
        index += 2;
        return;
    }
    if (lead == 0xe0u) {
        if (index + 1 >= n || byte_at(index + 1) < 0xa0u || byte_at(index + 1) > 0xbfu ||
            !is_cont(index + 2)) {
            throw_invalid_canon_utf8();
        }
        index += 3;
        return;
    }
    if ((lead >= 0xe1u && lead <= 0xecu) || (lead >= 0xeeu && lead <= 0xefu)) {
        if (!is_cont(index + 1) || !is_cont(index + 2)) throw_invalid_canon_utf8();
        index += 3;
        return;
    }
    if (lead == 0xedu) {
        if (index + 1 >= n || byte_at(index + 1) < 0x80u || byte_at(index + 1) > 0x9fu ||
            !is_cont(index + 2)) {
            throw_invalid_canon_utf8();
        }
        index += 3;
        return;
    }
    if (lead == 0xf0u) {
        if (index + 1 >= n || byte_at(index + 1) < 0x90u || byte_at(index + 1) > 0xbfu ||
            !is_cont(index + 2) || !is_cont(index + 3)) {
            throw_invalid_canon_utf8();
        }
        index += 4;
        return;
    }
    if (lead >= 0xf1u && lead <= 0xf3u) {
        if (!is_cont(index + 1) || !is_cont(index + 2) || !is_cont(index + 3)) {
            throw_invalid_canon_utf8();
        }
        index += 4;
        return;
    }
    if (lead == 0xf4u) {
        if (index + 1 >= n || byte_at(index + 1) < 0x80u || byte_at(index + 1) > 0x8fu ||
            !is_cont(index + 2) || !is_cont(index + 3)) {
            throw_invalid_canon_utf8();
        }
        index += 4;
        return;
    }
    throw_invalid_canon_utf8();
}

constexpr std::array<char, 256> make_canon_short_esc_lut() noexcept {
    std::array<char, 256> lut{};
    lut[static_cast<unsigned char>('"')]  = '"';
    lut[static_cast<unsigned char>('\\')] = '\\';
    lut[static_cast<unsigned char>('\b')] = 'b';
    lut[static_cast<unsigned char>('\f')] = 'f';
    lut[static_cast<unsigned char>('\n')] = 'n';
    lut[static_cast<unsigned char>('\r')] = 'r';
    lut[static_cast<unsigned char>('\t')] = 't';
    return lut;
}

constexpr std::array<char, 256> kCanonShortEsc = make_canon_short_esc_lut();

NEOGRAPH_NOINLINE void append_bytes_no_4k_alias(std::string& out, const char* src, std::size_t len) {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    if (len >= 1024 && out.capacity() - out.size() >= len) {
        const std::uintptr_t src_addr = reinterpret_cast<std::uintptr_t>(src);
        const std::uintptr_t dst_addr = reinterpret_cast<std::uintptr_t>(out.data() + out.size());
        const std::uintptr_t diff     = (dst_addr - src_addr) & 4095u;
        if (diff < 256u || diff > (4096u - 64u)) {
            alignas(64) char     stage_buf[1536];
            const std::uintptr_t base_mod = reinterpret_cast<std::uintptr_t>(stage_buf) & 4095u;
            const auto           close_4k = [](std::uintptr_t a, std::uintptr_t b) noexcept {
                const std::uintptr_t d = (a - b) & 4095u;
                return d < 256u || d > (4096u - 256u);
            };
            for (std::size_t pos = 0; pos < len;) {
                const std::size_t    chunk   = std::min<std::size_t>(512, len - pos);
                const std::uintptr_t src_mod = (src_addr + pos) & 4095u;
                const std::uintptr_t dst_mod = (dst_addr + pos) & 4095u;
                std::size_t          off     = 0;
                for (const std::size_t candidate : {std::size_t{0}, std::size_t{512}, std::size_t{1024}}) {
                    const std::uintptr_t stg_mod = (base_mod + candidate) & 4095u;
                    if (!close_4k(stg_mod, src_mod) && !close_4k(stg_mod, dst_mod)) {
                        off = candidate;
                        break;
                    }
                }
                std::memcpy(stage_buf + off, src + pos, chunk);
                out.append(stage_buf + off, chunk);
                pos += chunk;
            }
            return;
        }
    }
#endif
    out.append(src, len);
}

struct CanonOut {
    static constexpr std::size_t kBufSize = 4096;
    std::string&                 out;
    std::size_t                  len = 0;
    char                         buf[kBufSize];

    explicit CanonOut(std::string& s) noexcept : out(s) {}

    void flush() {
        if (len > 0) {
            out.append(buf, len);
            len = 0;
        }
    }

    NEOGRAPH_FORCE_INLINE void ensure(std::size_t n) {
        if (len + n > kBufSize) [[unlikely]] flush();
    }

    NEOGRAPH_FORCE_INLINE void put(char c) {
        if (len == kBufSize) [[unlikely]] flush();
        buf[len++] = c;
    }

    NEOGRAPH_FORCE_INLINE char* alloc_small(std::size_t n) {
        ensure(n);
        char* dst = buf + len;
        len += n;
        return dst;
    }

    NEOGRAPH_FORCE_INLINE void write_small(const char* src, std::size_t n) {
        if (n == 0) return;
        std::memcpy(alloc_small(n), src, n);
    }

    NEOGRAPH_NOINLINE void write_bytes_slow(const char* src, std::size_t n) {
        if (n <= kBufSize - len) {
            std::memcpy(buf + len, src, n);
            len += n;
            return;
        }
        flush();
        if (n >= 1024) {
            append_bytes_no_4k_alias(out, src, n);
        } else {
            out.append(src, n);
        }
    }

    NEOGRAPH_FORCE_INLINE void write_bytes(const char* src, std::size_t n) {
        if (n <= 64) {
            write_small(src, n);
            return;
        }
        write_bytes_slow(src, n);
    }
};

void append_canonical_escaped_slow(CanonOut& w, std::string_view value, std::size_t first) {
    static constexpr char hex[] = "0123456789abcdef";
    const char* const     p     = value.data();
    const std::size_t     n     = value.size();

    w.put('"');
    std::size_t written = 0;
    std::size_t index   = first;
    while (index < n) {
        const unsigned char c = static_cast<unsigned char>(p[index]);
        if (c >= 0x80u) {
            do {
                canon_validate_utf8_multibyte(p, n, index);
            } while (index < n && static_cast<unsigned char>(p[index]) >= 0x80u);
        } else if (canon_needs_escape(c)) {
            if (index > written) w.write_bytes(p + written, index - written);
            do {
                w.ensure(6);
                const unsigned char ec  = static_cast<unsigned char>(p[index]);
                const char          esc = kCanonShortEsc[ec];
                if (esc != 0) {
                    w.buf[w.len]     = '\\';
                    w.buf[w.len + 1] = esc;
                    w.len += 2;
                } else {
                    std::memcpy(w.buf + w.len, "\\u00", 4);
                    w.buf[w.len + 4] = hex[ec >> 4];
                    w.buf[w.len + 5] = hex[ec & 0x0Fu];
                    w.len += 6;
                }
                ++index;
            } while (index < n && canon_needs_escape(static_cast<unsigned char>(p[index])));
            written = index;
        } else {
            index += dump_plain_ascii_prefix(std::string_view(p + index, n - index));
        }
    }
    if (n > written) w.write_bytes(p + written, n - written);
    w.put('"');
}

void append_canonical_escaped(CanonOut& w, std::string_view value, CanonicalJsonWorkCounts* counts) {
    if (counts) ++counts->string_byte_passes;
    const char* const p     = value.data();
    const std::size_t n     = value.size();
    const std::size_t first = dump_plain_ascii_prefix(value);
    if (first == n) {
        if (n <= 62) {
            char* dst = w.alloc_small(n + 2);
            dst[0]    = '"';
            if (n > 0) std::memcpy(dst + 1, p, n);
            dst[n + 1] = '"';
            return;
        }
        w.put('"');
        w.write_bytes(p, n);
        w.put('"');
        return;
    }
    append_canonical_escaped_slow(w, value, first);
}

NEOGRAPH_FORCE_INLINE void append_canonical_member_prefix(CanonOut& w, char open_ch,
                                                          std::string_view key,
                                                          CanonicalJsonWorkCounts* counts) {
    if (counts) ++counts->string_byte_passes;
    const char* const p     = key.data();
    const std::size_t n     = key.size();
    const std::size_t first = dump_plain_ascii_prefix(key);
    if (first == n && n <= 60) {
        char* dst = w.alloc_small(n + 4);
        dst[0]    = open_ch;
        dst[1]    = '"';
        if (n > 0) std::memcpy(dst + 2, p, n);
        dst[n + 2] = '"';
        dst[n + 3] = ':';
        return;
    }
    w.put(open_ch);
    if (first == n) {
        w.put('"');
        w.write_bytes(p, n);
        w.write_small("\":", 2);
    } else {
        append_canonical_escaped_slow(w, key, first);
        w.put(':');
    }
}

char* canon_normalize_exponent(char* text, char* end) noexcept {
    char* exponent = std::find_if(text, end, [](char c) { return c == 'e' || c == 'E'; });
    if (exponent == end) return end;
    *exponent    = 'e';
    char* digits = exponent + 1;
    if (digits < end && *digits == '+') {
        std::memmove(digits, digits + 1, static_cast<std::size_t>(end - digits - 1));
        --end;
    } else if (digits < end && *digits == '-') {
        ++digits;
    }
    while (digits + 1 < end && *digits == '0') {
        std::memmove(digits, digits + 1, static_cast<std::size_t>(end - digits - 1));
        --end;
    }
    return end;
}

void append_canonical_float(CanonOut& w, double value) {
    if (!std::isfinite(value)) {
        throw std::invalid_argument("Program canonical JSON rejects non-finite numbers");
    }
    if (value == 0.0) {
        w.put('0');
        return;
    }
#if defined(__EMSCRIPTEN__)
    std::ostringstream stream;
    stream.imbue(std::locale::classic());
    stream << std::setprecision(std::numeric_limits<double>::max_digits10)
           << std::defaultfloat << value;
    std::string encoded = stream.str();
    encoded.resize(static_cast<std::size_t>(
        canon_normalize_exponent(encoded.data(), encoded.data() + encoded.size()) - encoded.data()));
    w.write_bytes(encoded.data(), encoded.size());
#else
    w.ensure(64);
    char* const start = w.buf + w.len;
    const auto  result =
        std::to_chars(start, start + 64, value,
                      std::chars_format::general, std::numeric_limits<double>::max_digits10);
    if (result.ec != std::errc{}) {
        throw std::runtime_error("Program canonical JSON failed to encode number");
    }
    char* const norm_end = canon_normalize_exponent(start, result.ptr);
    w.len += static_cast<std::size_t>(norm_end - start);
#endif
}

template <bool kAllNative>
bool canon_members_in_order(const neojson::json& obj_val) {
    std::string_view previous;
    bool             first = true;
    if constexpr (kAllNative) {
        const auto* obj = obj_val.get_ptr<const neojson::json::object_t*>();
        for (const auto& kv : *obj) {
            const std::string_view name(kv.first);
            if (!first) {
                const int order = previous.compare(name);
                if (order == 0) {
                    throw std::invalid_argument(
                        "Program canonical JSON rejects duplicate object member names");
                }
                if (order > 0) return false;
            }
            previous = name;
            first    = false;
        }
    } else {
        for (auto it = obj_val.cbegin(), end = obj_val.cend(); it != end; ++it) {
            const std::string_view name(it.key());
            if (!first) {
                const int order = previous.compare(name);
                if (order == 0) {
                    throw std::invalid_argument(
                        "Program canonical JSON rejects duplicate object member names");
                }
                if (order > 0) return false;
            }
            previous = name;
            first    = false;
        }
    }
    return true;
}

template <bool kAllNative, bool kHasRaw>
void append_canonical_value(CanonOut& w, const neojson::json& v, const JsonMutBox* box,
                            CanonicalJsonWorkCounts* counts, std::size_t depth = 0);

template <bool kAllNative, bool kHasRaw>
NEOGRAPH_NOINLINE void append_canonical_scalar_or_empty(CanonOut& w, const neojson::json& v,
                                                        const JsonMutBox* box,
                                                        CanonicalJsonWorkCounts* counts) {
    using vt = neojson::json::value_t;
    switch (v.type()) {
        case vt::null: w.write_small("null", 4); return;
        case vt::boolean: {
            const bool b = *v.get_ptr<const bool*>();
            w.write_small(b ? "true" : "false", b ? 4 : 5);
            return;
        }
        case vt::number_unsigned: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, *v.get_ptr<const std::uint64_t*>());
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case vt::number_integer: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, *v.get_ptr<const std::int64_t*>());
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case vt::number_float: append_canonical_float(w, *v.get_ptr<const double*>()); return;
        case vt::string: {
            if constexpr (kHasRaw) {
                std::string_view raw_sv;
                if (try_decode_raw(&v, box, raw_sv)) {
                    throw std::invalid_argument("Program canonical JSON encountered unsupported value");
                }
            }
            append_canonical_escaped(w, *v.get_ptr<const std::string*>(), counts);
            return;
        }
        case vt::array: w.write_small("[]", 2); return;
        case vt::object: w.write_small("{}", 2); return;
        default:
            throw std::invalid_argument("Program canonical JSON encountered unsupported value");
    }
}

template <bool kAllNative, bool kHasRaw>
NEOGRAPH_NOINLINE void append_canonical_value_iterative(CanonOut& w, const neojson::json& root,
                                                        const JsonMutBox* box,
                                                        CanonicalJsonWorkCounts* counts) {
    if (!is_nonempty_container(root)) {
        append_canonical_scalar_or_empty<kAllNative, kHasRaw>(w, root, box, counts);
        return;
    }
    using FieldPair = std::pair<std::string_view, const neojson::json*>;
    struct WriteFrame {
        bool                                    is_object = false;
        bool                                    sorted    = false;
        bool                                    first     = true;
        neojson::json::object_t::const_iterator obj_it{};
        neojson::json::object_t::const_iterator obj_end{};
        neojson::json::array_t::const_iterator  arr_it{};
        neojson::json::array_t::const_iterator  arr_end{};
        neojson::json::const_iterator           gen_it{};
        neojson::json::const_iterator           gen_end{};
        std::vector<FieldPair>                  fields;
        std::size_t                             field_idx = 0;
    };
    const auto start_frame = [&](const neojson::json& container) {
        WriteFrame f;
        f.is_object = container.is_object();
        if (f.is_object) {
            w.put('{');
            const bool in_order = kAllNative
                                      ? (container.get_ptr<const neojson::json::object_t*>()->size() <= 1 ||
                                         canon_members_in_order<true>(container))
                                      : canon_members_in_order<false>(container);
            if (in_order) {
                if constexpr (kAllNative) {
                    const auto* obj = container.get_ptr<const neojson::json::object_t*>();
                    f.obj_it        = obj->cbegin();
                    f.obj_end       = obj->cend();
                } else {
                    f.gen_it  = container.cbegin();
                    f.gen_end = container.cend();
                }
            } else {
                f.sorted = true;
                if constexpr (kAllNative) {
                    const auto* obj = container.get_ptr<const neojson::json::object_t*>();
                    f.fields.reserve(obj->size());
                    for (const auto& kv : *obj) f.fields.emplace_back(kv.first, &kv.second);
                } else {
                    f.fields.reserve(container.size());
                    for (auto it = container.cbegin(), end = container.cend(); it != end; ++it) {
                        f.fields.emplace_back(it.key(), &it.value());
                    }
                }
                if (counts) ++counts->object_sorts;
                std::sort(f.fields.begin(), f.fields.end(),
                          [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
                if (std::adjacent_find(f.fields.begin(), f.fields.end(), [](const auto& lhs, const auto& rhs) {
                        return lhs.first == rhs.first;
                    }) != f.fields.end()) {
                    throw std::invalid_argument(
                        "Program canonical JSON rejects duplicate object member names");
                }
            }
        } else {
            w.put('[');
            if constexpr (kAllNative) {
                const auto* arr = container.get_ptr<const neojson::json::array_t*>();
                f.arr_it        = arr->cbegin();
                f.arr_end       = arr->cend();
            } else {
                f.gen_it  = container.cbegin();
                f.gen_end = container.cend();
            }
        }
        return f;
    };

    std::vector<WriteFrame> stack;
    stack.push_back(start_frame(root));
    while (!stack.empty()) {
        WriteFrame& top = stack.back();
        const neojson::json* next_child = nullptr;
        std::string_view     key;
        if (top.is_object) {
            if (top.sorted) {
                if (top.field_idx < top.fields.size()) {
                    key        = top.fields[top.field_idx].first;
                    next_child = top.fields[top.field_idx].second;
                    ++top.field_idx;
                }
            } else if constexpr (kAllNative) {
                if (top.obj_it != top.obj_end) {
                    key        = top.obj_it->first;
                    next_child = &top.obj_it->second;
                    ++top.obj_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    key        = top.gen_it.key();
                    next_child = &top.gen_it.value();
                    ++top.gen_it;
                }
            }
            if (!next_child) {
                w.put('}');
                stack.pop_back();
                continue;
            }
            const char open_ch = top.first ? 0 : ',';
            top.first          = false;
            if (open_ch != 0) w.put(',');
            append_canonical_escaped(w, key, counts);
            w.put(':');
        } else {
            if constexpr (kAllNative) {
                if (top.arr_it != top.arr_end) {
                    next_child = &(*top.arr_it);
                    ++top.arr_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    next_child = &(*top.gen_it);
                    ++top.gen_it;
                }
            }
            if (!next_child) {
                w.put(']');
                stack.pop_back();
                continue;
            }
            if (!top.first) w.put(',');
            top.first = false;
        }
        if (is_nonempty_container(*next_child)) {
            stack.push_back(start_frame(*next_child));
        } else {
            append_canonical_scalar_or_empty<kAllNative, kHasRaw>(w, *next_child, box, counts);
        }
    }
}

template <bool kAllNative, bool kHasRaw>
NEOGRAPH_NOINLINE void append_canonical_object_unsorted(CanonOut& w, const neojson::json& v,
                                                        const JsonMutBox* box,
                                                        CanonicalJsonWorkCounts* counts,
                                                        std::size_t depth) {
    std::vector<std::pair<std::string_view, const neojson::json*>> fields;
    if constexpr (kAllNative) {
        const auto* obj = v.get_ptr<const neojson::json::object_t*>();
        fields.reserve(obj->size());
        for (const auto& kv : *obj) fields.emplace_back(kv.first, &kv.second);
    } else {
        fields.reserve(v.size());
        for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
            fields.emplace_back(it.key(), &it.value());
        }
    }
    if (counts) ++counts->object_sorts;
    if (fields.size() <= 16) {
        for (std::size_t i = 1; i < fields.size(); ++i) {
            const auto  key_val = fields[i];
            std::size_t j       = i;
            while (j > 0 && key_val.first < fields[j - 1].first) {
                fields[j] = fields[j - 1];
                --j;
            }
            fields[j] = key_val;
        }
    } else {
        std::sort(fields.begin(), fields.end(),
                  [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    }
    if (std::adjacent_find(fields.begin(), fields.end(), [](const auto& lhs, const auto& rhs) {
            return lhs.first == rhs.first;
        }) != fields.end()) {
        throw std::invalid_argument("Program canonical JSON rejects duplicate object member names");
    }
    char open_ch = '{';
    for (const auto& [key, child] : fields) {
        append_canonical_member_prefix(w, open_ch, key, counts);
        open_ch = ',';
        append_canonical_value<kAllNative, kHasRaw>(w, *child, box, counts, depth + 1);
    }
    w.put('}');
}

template <bool kAllNative, bool kHasRaw>
void append_canonical_value(CanonOut& w, const neojson::json& v, const JsonMutBox* box,
                            CanonicalJsonWorkCounts* counts, std::size_t depth) {
    if (depth >= 32 && is_nonempty_container(v)) {
        append_canonical_value_iterative<kAllNative, kHasRaw>(w, v, box, counts);
        return;
    }
    using vt = neojson::json::value_t;
    switch (v.type()) {
        case vt::null: w.write_small("null", 4); return;
        case vt::boolean: {
            const bool b = *v.get_ptr<const bool*>();
            w.write_small(b ? "true" : "false", b ? 4 : 5);
            return;
        }
        case vt::number_unsigned: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, *v.get_ptr<const std::uint64_t*>());
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case vt::number_integer: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, *v.get_ptr<const std::int64_t*>());
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case vt::number_float: append_canonical_float(w, *v.get_ptr<const double*>()); return;
        case vt::string: {
            if constexpr (kHasRaw) {
                std::string_view raw_sv;
                if (try_decode_raw(&v, box, raw_sv)) {
                    throw std::invalid_argument("Program canonical JSON encountered unsupported value");
                }
            }
            append_canonical_escaped(w, *v.get_ptr<const std::string*>(), counts);
            return;
        }
        case vt::array: {
            if constexpr (kAllNative) {
                const auto* arr = v.get_ptr<const neojson::json::array_t*>();
                if (arr->empty()) {
                    w.write_small("[]", 2);
                    return;
                }
                w.put('[');
                bool first = true;
                for (const auto& child : *arr) {
                    if (!first) w.put(',');
                    first = false;
                    append_canonical_value<kAllNative, kHasRaw>(w, child, box, counts, depth + 1);
                }
            } else {
                if (v.empty()) {
                    w.write_small("[]", 2);
                    return;
                }
                w.put('[');
                bool first = true;
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    if (!first) w.put(',');
                    first = false;
                    append_canonical_value<kAllNative, kHasRaw>(w, *it, box, counts, depth + 1);
                }
            }
            w.put(']');
            return;
        }
        case vt::object: {
            if constexpr (kAllNative) {
                if (v.get_ptr<const neojson::json::object_t*>()->empty()) {
                    w.write_small("{}", 2);
                    return;
                }
            } else if (v.empty()) {
                w.write_small("{}", 2);
                return;
            }
            bool in_order = true;
            if constexpr (kAllNative) {
                if (v.get_ptr<const neojson::json::object_t*>()->size() > 1) {
                    in_order = canon_members_in_order<true>(v);
                }
            } else {
                in_order = canon_members_in_order<false>(v);
            }
            if (!in_order) {
                append_canonical_object_unsorted<kAllNative, kHasRaw>(w, v, box, counts, depth);
                return;
            }
            char       open_ch       = '{';
            const auto append_member = [&](std::string_view key, const neojson::json& child) {
                append_canonical_member_prefix(w, open_ch, key, counts);
                open_ch = ',';
                append_canonical_value<kAllNative, kHasRaw>(w, child, box, counts, depth + 1);
            };
            if constexpr (kAllNative) {
                const auto* obj = v.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) append_member(kv.first, kv.second);
            } else {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    append_member(it.key(), it.value());
                }
            }
            w.put('}');
            return;
        }
        default:
            throw std::invalid_argument("Program canonical JSON encountered unsupported value");
    }
}

template <bool kAllNative>
bool canon_names_strictly_increasing(const neojson::json& obj_val) noexcept {
    std::string_view previous;
    bool             first = true;
    if constexpr (kAllNative) {
        const auto* obj = obj_val.get_ptr<const neojson::json::object_t*>();
        for (const auto& kv : *obj) {
            const std::string_view name(kv.first);
            if (!first && !(previous < name)) return false;
            previous = name;
            first    = false;
        }
    } else {
        for (auto it = obj_val.cbegin(), end = obj_val.cend(); it != end; ++it) {
            const std::string_view name(it.key());
            if (!first && !(previous < name)) return false;
            previous = name;
            first    = false;
        }
    }
    return true;
}

template <bool kAllNative>
void canon_validate_strict_unique(const neojson::json& v, CanonicalJsonWorkCounts* counts,
                                  std::size_t depth = 0);

template <bool kAllNative>
NEOGRAPH_NOINLINE void canon_validate_strict_unique_iterative(const neojson::json& root,
                                                              CanonicalJsonWorkCounts* counts) {
    struct ValFrame {
        const neojson::json*                    v         = nullptr;
        bool                                    is_object = false;
        neojson::json::object_t::const_iterator obj_it{};
        neojson::json::object_t::const_iterator obj_end{};
        neojson::json::array_t::const_iterator  arr_it{};
        neojson::json::array_t::const_iterator  arr_end{};
        neojson::json::const_iterator           gen_it{};
        neojson::json::const_iterator           gen_end{};
    };
    const auto make_frame = [counts](const neojson::json& container) {
        ValFrame f;
        f.v         = &container;
        f.is_object = container.is_object();
        if (f.is_object && !canon_names_strictly_increasing<kAllNative>(container)) {
            if (counts) ++counts->member_name_sets;
            std::set<std::string_view> fields;
            if constexpr (kAllNative) {
                const auto* obj = container.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) {
                    const std::string_view field(kv.first);
                    if (!fields.insert(field).second) {
                        throw std::invalid_argument("Program JSON contains duplicate object field '" +
                                                    std::string(field) + "'");
                    }
                }
            } else {
                for (auto it = container.cbegin(), end = container.cend(); it != end; ++it) {
                    const std::string_view field(it.key());
                    if (!fields.insert(field).second) {
                        throw std::invalid_argument("Program JSON contains duplicate object field '" +
                                                    std::string(field) + "'");
                    }
                }
            }
        }
        if constexpr (kAllNative) {
            if (f.is_object) {
                const auto* obj = container.get_ptr<const neojson::json::object_t*>();
                f.obj_it        = obj->cbegin();
                f.obj_end       = obj->cend();
            } else {
                const auto* arr = container.get_ptr<const neojson::json::array_t*>();
                f.arr_it        = arr->cbegin();
                f.arr_end       = arr->cend();
            }
        } else {
            f.gen_it  = container.cbegin();
            f.gen_end = container.cend();
        }
        return f;
    };

    std::vector<ValFrame> stack;
    if (is_nonempty_container(root)) stack.push_back(make_frame(root));
    while (!stack.empty()) {
        ValFrame&            top        = stack.back();
        const neojson::json* next_child = nullptr;
        if (top.is_object) {
            if constexpr (kAllNative) {
                if (top.obj_it != top.obj_end) {
                    next_child = &top.obj_it->second;
                    ++top.obj_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    next_child = &top.gen_it.value();
                    ++top.gen_it;
                }
            }
        } else {
            if constexpr (kAllNative) {
                if (top.arr_it != top.arr_end) {
                    next_child = &(*top.arr_it);
                    ++top.arr_it;
                }
            } else {
                if (top.gen_it != top.gen_end) {
                    next_child = &(*top.gen_it);
                    ++top.gen_it;
                }
            }
        }
        if (!next_child) {
            stack.pop_back();
            continue;
        }
        if (is_nonempty_container(*next_child)) {
            stack.push_back(make_frame(*next_child));
        }
    }
}

template <bool kAllNative>
void canon_validate_strict_unique(const neojson::json& v, CanonicalJsonWorkCounts* counts, std::size_t depth) {
    if (depth >= 32 && is_nonempty_container(v)) {
        canon_validate_strict_unique_iterative<kAllNative>(v, counts);
        return;
    }
    using vt = neojson::json::value_t;
    const vt t = v.type();
    if (t == vt::object) {
        if (v.empty()) return;
        if (canon_names_strictly_increasing<kAllNative>(v)) {
            if constexpr (kAllNative) {
                const auto* obj = v.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) canon_validate_strict_unique<kAllNative>(kv.second, counts, depth + 1);
            } else {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    canon_validate_strict_unique<kAllNative>(it.value(), counts, depth + 1);
                }
            }
        } else {
            if (counts) ++counts->member_name_sets;
            std::set<std::string_view> fields;
            if constexpr (kAllNative) {
                const auto* obj = v.get_ptr<const neojson::json::object_t*>();
                for (const auto& kv : *obj) {
                    const std::string_view field(kv.first);
                    if (!fields.insert(field).second) {
                        throw std::invalid_argument("Program JSON contains duplicate object field '" +
                                                    std::string(field) + "'");
                    }
                    canon_validate_strict_unique<kAllNative>(kv.second, counts, depth + 1);
                }
            } else {
                for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                    const std::string_view field(it.key());
                    if (!fields.insert(field).second) {
                        throw std::invalid_argument("Program JSON contains duplicate object field '" +
                                                    std::string(field) + "'");
                    }
                    canon_validate_strict_unique<kAllNative>(it.value(), counts, depth + 1);
                }
            }
        }
    } else if (t == vt::array && !v.empty()) {
        if constexpr (kAllNative) {
            const auto* arr = v.get_ptr<const neojson::json::array_t*>();
            for (const auto& child : *arr) canon_validate_strict_unique<kAllNative>(child, counts, depth + 1);
        } else {
            for (auto it = v.cbegin(), end = v.cend(); it != end; ++it) {
                canon_validate_strict_unique<kAllNative>(*it, counts, depth + 1);
            }
        }
    }
}

inline const JsonBuilderNode* unwrap_canon_builder_node(const JsonBuilderNode* node, const void* watch_part,
                                                        bool& watch_matched) noexcept {
    while (node && node->kind == JsonBuilderNode::Kind::BorrowedImm) {
        if (watch_part && tag_builder_node(node) == watch_part) watch_matched = true;
        if (node->borrowed.bnode) {
            node = node->borrowed.bnode;
            continue;
        }
        return node;
    }
    return node;
}

inline bool is_nonempty_builder_container(const JsonBuilderNode* node) noexcept {
    if (!node) return false;
    using K = JsonBuilderNode::Kind;
    return (node->kind == K::Array && node->arr.count > 0) ||
           (node->kind == K::Object && node->obj.count > 0);
}

template <bool kWritten>
NEOGRAPH_NOINLINE CanonSizes canon_measure_builder_leaf(
    const JsonBuilderNode* node, bool wrapper_watch_matched, std::size_t depth, std::size_t max_depth,
    std::size_t max_bytes, const void* watch_part, CanonicalMeasureResult& out,
    CanonicalJsonWorkCounts* counts) {
    bool watch_hit = wrapper_watch_matched || (watch_part && node && tag_builder_node(node) == watch_part);
    if (!node) {
        if (depth > max_depth) {
            throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
        }
        if (depth > out.deepest) out.deepest = depth;
        return {4, kWritten ? 4u : 0u};
    }
    using K = JsonBuilderNode::Kind;
    if (node->kind == K::BorrowedImm) {
        CanonSizes sizes;
        if (node->borrowed.jptr) {
            sizes = node->borrowed.all_native
                        ? canon_measure_node<true, false, kWritten>(*node->borrowed.jptr, nullptr, depth,
                                                                    max_depth, max_bytes, watch_part, out,
                                                                    counts)
                        : canon_measure_node<false, false, kWritten>(*node->borrowed.jptr, nullptr, depth,
                                                                     max_depth, max_bytes, watch_part, out,
                                                                     counts);
        } else {
            if (depth > max_depth) {
                throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
            }
            if (depth > out.deepest) out.deepest = depth;
            sizes = {4, kWritten ? 4u : 0u};
        }
        if (watch_hit) {
            out.has_part    = true;
            out.part_charge = sizes.charged;
        }
        return sizes;
    }
    if (node->kind == K::OwnedJson) {
        const CanonSizes sizes = canon_measure_node<false, false, kWritten>(
            node->owned, nullptr, depth, max_depth, max_bytes, watch_part, out, counts);
        if (watch_hit) {
            out.has_part    = true;
            out.part_charge = sizes.charged;
        }
        return sizes;
    }
    if (depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    CanonSizes sizes;
    switch (node->kind) {
        case K::Null: sizes = {4, 4}; break;
        case K::Bool: {
            const std::size_t len = node->b ? 4 : 5;
            sizes                 = {len, len};
            break;
        }
        case K::Unsigned:
            sizes = {kCanonMaterializedNumberBytes, kWritten ? canon_decimal_digits(node->u) : 0u};
            break;
        case K::Signed:
            if constexpr (kWritten) {
                const std::uint64_t mag = node->s < 0 ? 0ULL - static_cast<std::uint64_t>(node->s)
                                                      : static_cast<std::uint64_t>(node->s);
                sizes = {kCanonMaterializedNumberBytes, (node->s < 0 ? 1u : 0u) + canon_decimal_digits(mag)};
            } else {
                sizes = {kCanonMaterializedNumberBytes, 0u};
            }
            break;
        case K::Real:
            sizes = {kCanonMaterializedNumberBytes, kWritten ? kCanonMaterializedNumberBytes : 0u};
            break;
        case K::String:
            sizes = canon_string_sizes<kWritten>(node->sv, max_bytes, counts);
            break;
        case K::Array:
        case K::Object:
            sizes = {2, 2};
            break;
        default:
            throw std::invalid_argument("Program JSON contains an unsupported value");
    }
    if (depth > out.deepest) out.deepest = depth;
    if (watch_hit) {
        out.has_part    = true;
        out.part_charge = sizes.charged;
    }
    return sizes;
}

template <bool kWritten>
NEOGRAPH_NOINLINE CanonSizes canon_measure_builder_node_iterative(
    const JsonBuilderNode* root, bool root_watch_matched, std::size_t root_depth, std::size_t max_depth,
    std::size_t max_bytes, const void* watch_part, CanonicalMeasureResult& out,
    CanonicalJsonWorkCounts* counts) {
    if (root_depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    struct BuilderMeasureFrame {
        const JsonBuilderNode*         node          = nullptr;
        std::size_t                    depth         = 0;
        CanonSizes                     sizes{2, 2};
        bool                           first         = true;
        bool                           is_object     = false;
        bool                           watch_matched = false;
        const JsonBuilderNode::Item*   arr_cur       = nullptr;
        const JsonBuilderNode::Member* obj_cur       = nullptr;
    };
    const auto make_frame = [watch_part](const JsonBuilderNode* n, bool wrapped_watch, std::size_t d) {
        BuilderMeasureFrame f;
        f.node          = n;
        f.depth         = d;
        f.watch_matched = wrapped_watch || (watch_part && tag_builder_node(n) == watch_part);
        if (n->kind == JsonBuilderNode::Kind::Object) {
            f.is_object = true;
            f.obj_cur   = n->obj.head;
        } else {
            f.arr_cur = n->arr.head;
        }
        return f;
    };

    std::vector<BuilderMeasureFrame> stack;
    stack.push_back(make_frame(root, root_watch_matched, root_depth));
    CanonSizes completed{};
    bool       has_completed = false;

    while (!stack.empty()) {
        BuilderMeasureFrame& top = stack.back();
        if (has_completed) {
            top.sizes.charged = canon_checked_size(top.sizes.charged, completed.charged, max_bytes);
            if constexpr (kWritten) top.sizes.written += completed.written;
            has_completed = false;
        }
        bool                   had_item = false;
        const JsonBuilderNode* next_raw = nullptr;
        if (top.is_object) {
            if (top.obj_cur) {
                had_item              = true;
                const std::size_t sep = top.first ? 1u : 2u;
                top.first             = false;
                top.sizes.charged     = canon_checked_size(top.sizes.charged, sep, max_bytes);
                if constexpr (kWritten) top.sizes.written += sep;
                const CanonSizes ks = canon_string_sizes<kWritten>(top.obj_cur->name, max_bytes, counts);
                top.sizes.charged   = canon_checked_size(top.sizes.charged, ks.charged, max_bytes);
                if constexpr (kWritten) top.sizes.written += ks.written;
                next_raw            = top.obj_cur->value;
                top.obj_cur         = top.obj_cur->next;
            }
        } else {
            if (top.arr_cur) {
                had_item = true;
                if (!top.first) {
                    top.sizes.charged = canon_checked_size(top.sizes.charged, 1, max_bytes);
                    if constexpr (kWritten) top.sizes.written += 1;
                }
                top.first   = false;
                next_raw    = top.arr_cur->value;
                top.arr_cur = top.arr_cur->next;
            }
        }
        if (!had_item) {
            if (top.depth > out.deepest) out.deepest = top.depth;
            if (top.watch_matched) {
                out.has_part    = true;
                out.part_charge = top.sizes.charged;
            }
            completed     = top.sizes;
            has_completed = true;
            stack.pop_back();
            continue;
        }
        const std::size_t child_depth = top.depth + 1;
        bool              child_watch = false;
        const JsonBuilderNode* resolved = unwrap_canon_builder_node(next_raw, watch_part, child_watch);
        if (is_nonempty_builder_container(resolved)) {
            if (child_depth > max_depth) {
                throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
            }
            stack.push_back(make_frame(resolved, child_watch, child_depth));
        } else {
            const CanonSizes part = canon_measure_builder_leaf<kWritten>(
                resolved, child_watch, child_depth, max_depth, max_bytes, watch_part, out, counts);
            top.sizes.charged = canon_checked_size(top.sizes.charged, part.charged, max_bytes);
            if constexpr (kWritten) top.sizes.written += part.written;
        }
    }
    return completed;
}

template <bool kWritten>
CanonSizes canon_measure_builder_node(const JsonBuilderNode* node, std::size_t depth, std::size_t max_depth,
                                      std::size_t max_bytes, const void* watch_part,
                                      CanonicalMeasureResult& out, CanonicalJsonWorkCounts* counts) {
    bool wrapped_watch = false;
    node               = unwrap_canon_builder_node(node, watch_part, wrapped_watch);
    if (!is_nonempty_builder_container(node)) {
        return canon_measure_builder_leaf<kWritten>(node, wrapped_watch, depth, max_depth, max_bytes,
                                                    watch_part, out, counts);
    }
    if (depth > max_depth) {
        throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
    }
    if (depth >= 32) {
        return canon_measure_builder_node_iterative<kWritten>(
            node, wrapped_watch, depth, max_depth, max_bytes, watch_part, out, counts);
    }
    CanonSizes sizes;
    using K = JsonBuilderNode::Kind;
    switch (node->kind) {
        case K::Array: {
            sizes          = {2, 2};
            bool       fst = true;
            const auto add = [&](const CanonSizes& part) {
                sizes.charged = canon_checked_size(sizes.charged, part.charged, max_bytes);
                if constexpr (kWritten) sizes.written += part.written;
            };
            for (const JsonBuilderNode::Item* it = node->arr.head; it; it = it->next) {
                if (!fst) add({1, 1});
                fst = false;
                add(canon_measure_builder_node<kWritten>(it->value, depth + 1, max_depth, max_bytes,
                                                         watch_part, out, counts));
            }
            break;
        }
        case K::Object: {
            sizes          = {2, 2};
            bool       fst = true;
            const auto add = [&](const CanonSizes& part) {
                sizes.charged = canon_checked_size(sizes.charged, part.charged, max_bytes);
                if constexpr (kWritten) sizes.written += part.written;
            };
            for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
                const std::size_t sep = fst ? 1u : 2u;
                fst                   = false;
                add({sep, sep});
                add(canon_string_sizes<kWritten>(cur->name, max_bytes, counts));
                add(canon_measure_builder_node<kWritten>(cur->value, depth + 1, max_depth, max_bytes,
                                                         watch_part, out, counts));
            }
            break;
        }
        default:
            throw std::invalid_argument("Program JSON contains an unsupported value");
    }
    if (depth > out.deepest) out.deepest = depth;
    if (wrapped_watch || (watch_part && tag_builder_node(node) == watch_part)) {
        out.has_part    = true;
        out.part_charge = sizes.charged;
    }
    return sizes;
}

bool canon_members_in_order_builder(const JsonBuilderNode* obj) {
    std::string_view previous;
    bool             first = true;
    for (const JsonBuilderNode::Member* cur = obj->obj.head; cur; cur = cur->next) {
        if (!first) {
            const int order = previous.compare(cur->name);
            if (order == 0) {
                throw std::invalid_argument(
                    "Program canonical JSON rejects duplicate object member names");
            }
            if (order > 0) return false;
        }
        previous = cur->name;
        first    = false;
    }
    return true;
}

void append_canonical_builder_node(CanonOut& w, const JsonBuilderNode* node,
                                   CanonicalJsonWorkCounts* counts, std::size_t depth = 0);

NEOGRAPH_NOINLINE void append_canonical_builder_leaf(CanonOut& w, const JsonBuilderNode* node,
                                                     CanonicalJsonWorkCounts* counts) {
    if (!node) {
        w.write_small("null", 4);
        return;
    }
    using K = JsonBuilderNode::Kind;
    switch (node->kind) {
        case K::BorrowedImm:
            if (node->borrowed.jptr) {
                if (node->borrowed.all_native) {
                    append_canonical_value<true, false>(w, *node->borrowed.jptr, nullptr, counts);
                } else {
                    append_canonical_value<false, false>(w, *node->borrowed.jptr, nullptr, counts);
                }
            } else {
                w.write_small("null", 4);
            }
            return;
        case K::Null: w.write_small("null", 4); return;
        case K::Bool: w.write_small(node->b ? "true" : "false", node->b ? 4 : 5); return;
        case K::Unsigned: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, node->u);
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case K::Signed: {
            w.ensure(24);
            char* const start = w.buf + w.len;
            const auto  res   = std::to_chars(start, start + 24, node->s);
            w.len += static_cast<std::size_t>(res.ptr - start);
            return;
        }
        case K::Real: append_canonical_float(w, node->r); return;
        case K::String: append_canonical_escaped(w, node->sv, counts); return;
        case K::OwnedJson: append_canonical_value<false, false>(w, node->owned, nullptr, counts); return;
        case K::Array: w.write_small("[]", 2); return;
        case K::Object: w.write_small("{}", 2); return;
        default:
            throw std::invalid_argument("Program canonical JSON encountered unsupported value");
    }
}

NEOGRAPH_NOINLINE void append_canonical_builder_node_iterative(CanonOut& w, const JsonBuilderNode* root,
                                                               CanonicalJsonWorkCounts* counts) {
    using FieldPair = std::pair<std::string_view, const JsonBuilderNode*>;
    struct BuilderWriteFrame {
        bool                           is_object = false;
        bool                           sorted    = false;
        bool                           first     = true;
        const JsonBuilderNode::Item*   arr_cur   = nullptr;
        const JsonBuilderNode::Member* obj_cur   = nullptr;
        std::vector<FieldPair>         fields;
        std::size_t                    field_idx = 0;
    };
    const auto start_frame = [counts, &w](const JsonBuilderNode* container) {
        BuilderWriteFrame f;
        if (container->kind == JsonBuilderNode::Kind::Object) {
            f.is_object = true;
            w.put('{');
            const bool in_order =
                container->obj.count <= 1 || canon_members_in_order_builder(container);
            if (in_order) {
                f.obj_cur = container->obj.head;
            } else {
                f.sorted = true;
                f.fields.reserve(container->obj.count);
                for (const JsonBuilderNode::Member* cur = container->obj.head; cur; cur = cur->next) {
                    f.fields.emplace_back(cur->name, cur->value);
                }
                if (counts) ++counts->object_sorts;
                std::sort(f.fields.begin(), f.fields.end(),
                          [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
            }
        } else {
            w.put('[');
            f.arr_cur = container->arr.head;
        }
        return f;
    };

    std::vector<BuilderWriteFrame> stack;
    stack.push_back(start_frame(root));
    while (!stack.empty()) {
        BuilderWriteFrame&     top      = stack.back();
        bool                   had_item = false;
        const JsonBuilderNode* next_raw = nullptr;
        if (top.is_object) {
            std::string_view key;
            if (top.sorted) {
                if (top.field_idx < top.fields.size()) {
                    had_item = true;
                    key      = top.fields[top.field_idx].first;
                    next_raw = top.fields[top.field_idx].second;
                    ++top.field_idx;
                }
            } else if (top.obj_cur) {
                had_item    = true;
                key         = top.obj_cur->name;
                next_raw    = top.obj_cur->value;
                top.obj_cur = top.obj_cur->next;
            }
            if (!had_item) {
                w.put('}');
                stack.pop_back();
                continue;
            }
            if (!top.first) w.put(',');
            top.first = false;
            append_canonical_escaped(w, key, counts);
            w.put(':');
        } else {
            if (top.arr_cur) {
                had_item    = true;
                next_raw    = top.arr_cur->value;
                top.arr_cur = top.arr_cur->next;
            }
            if (!had_item) {
                w.put(']');
                stack.pop_back();
                continue;
            }
            if (!top.first) w.put(',');
            top.first = false;
        }
        bool                   ignored  = false;
        const JsonBuilderNode* resolved = unwrap_canon_builder_node(next_raw, nullptr, ignored);
        if (is_nonempty_builder_container(resolved)) {
            stack.push_back(start_frame(resolved));
        } else {
            append_canonical_builder_leaf(w, resolved, counts);
        }
    }
}

NEOGRAPH_NOINLINE void append_canonical_builder_object_unsorted(CanonOut& w, const JsonBuilderNode* node,
                                                                CanonicalJsonWorkCounts* counts,
                                                                std::size_t depth) {
    if (counts) ++counts->object_sorts;
    using FieldPair = std::pair<std::string_view, const JsonBuilderNode*>;
    char       open_ch       = '{';
    const auto append_member = [&](std::string_view key, const JsonBuilderNode* child) {
        append_canonical_member_prefix(w, open_ch, key, counts);
        open_ch = ',';
        append_canonical_builder_node(w, child, counts, depth + 1);
    };
    if (node->obj.count <= 16) {
        FieldPair   small_fields[16];
        std::size_t count = 0;
        for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
            small_fields[count++] = {cur->name, cur->value};
        }
        for (std::size_t i = 1; i < count; ++i) {
            const FieldPair key_val = small_fields[i];
            std::size_t     j       = i;
            while (j > 0 && key_val.first < small_fields[j - 1].first) {
                small_fields[j] = small_fields[j - 1];
                --j;
            }
            small_fields[j] = key_val;
        }
        for (std::size_t i = 0; i < count; ++i) {
            append_member(small_fields[i].first, small_fields[i].second);
        }
    } else {
        std::vector<FieldPair> fields;
        fields.reserve(node->obj.count);
        for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
            fields.emplace_back(cur->name, cur->value);
        }
        std::sort(fields.begin(), fields.end(),
                  [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
        for (const auto& [key, child] : fields) append_member(key, child);
    }
    w.put('}');
}

void append_canonical_builder_node(CanonOut& w, const JsonBuilderNode* node,
                                   CanonicalJsonWorkCounts* counts, std::size_t depth) {
    bool ignored = false;
    node         = unwrap_canon_builder_node(node, nullptr, ignored);
    if (!is_nonempty_builder_container(node)) {
        append_canonical_builder_leaf(w, node, counts);
        return;
    }
    if (depth >= 32) {
        append_canonical_builder_node_iterative(w, node, counts);
        return;
    }
    using K = JsonBuilderNode::Kind;
    if (node->kind == K::Array) {
        w.put('[');
        bool first = true;
        for (const JsonBuilderNode::Item* it = node->arr.head; it; it = it->next) {
            if (!first) w.put(',');
            first = false;
            append_canonical_builder_node(w, it->value, counts, depth + 1);
        }
        w.put(']');
        return;
    }
    const bool in_order = node->obj.count <= 1 || canon_members_in_order_builder(node);
    if (!in_order) {
        append_canonical_builder_object_unsorted(w, node, counts, depth);
        return;
    }
    char open_ch = '{';
    for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
        append_canonical_member_prefix(w, open_ch, cur->name, counts);
        open_ch = ',';
        append_canonical_builder_node(w, cur->value, counts, depth + 1);
    }
    w.put('}');
}

NEOGRAPH_NOINLINE void canon_validate_strict_unique_builder_node_iterative(
    const JsonBuilderNode* root, CanonicalJsonWorkCounts* counts) {
    struct BuilderValFrame {
        bool                           is_object = false;
        const JsonBuilderNode::Item*   arr_cur   = nullptr;
        const JsonBuilderNode::Member* obj_cur   = nullptr;
    };
    const auto make_frame = [counts](const JsonBuilderNode* container) {
        BuilderValFrame f;
        if (container->kind == JsonBuilderNode::Kind::Object) {
            f.is_object = true;
            std::string_view previous;
            bool             first    = true;
            bool             in_order = true;
            for (const JsonBuilderNode::Member* cur = container->obj.head; cur; cur = cur->next) {
                if (!first && !(previous < cur->name)) {
                    in_order = false;
                    break;
                }
                previous = cur->name;
                first    = false;
            }
            if (!in_order && counts) ++counts->member_name_sets;
            f.obj_cur = container->obj.head;
        } else {
            f.arr_cur = container->arr.head;
        }
        return f;
    };

    std::vector<BuilderValFrame> stack;
    stack.push_back(make_frame(root));
    while (!stack.empty()) {
        BuilderValFrame&       top      = stack.back();
        const JsonBuilderNode* next_raw = nullptr;
        if (top.is_object) {
            if (top.obj_cur) {
                next_raw    = top.obj_cur->value;
                top.obj_cur = top.obj_cur->next;
            } else {
                stack.pop_back();
                continue;
            }
        } else {
            if (top.arr_cur) {
                next_raw    = top.arr_cur->value;
                top.arr_cur = top.arr_cur->next;
            } else {
                stack.pop_back();
                continue;
            }
        }
        bool                   ignored  = false;
        const JsonBuilderNode* resolved = unwrap_canon_builder_node(next_raw, nullptr, ignored);
        if (is_nonempty_builder_container(resolved)) {
            stack.push_back(make_frame(resolved));
        } else if (resolved) {
            if (resolved->kind == JsonBuilderNode::Kind::BorrowedImm && resolved->borrowed.jptr) {
                if (resolved->borrowed.all_native) {
                    canon_validate_strict_unique<true>(*resolved->borrowed.jptr, counts);
                } else {
                    canon_validate_strict_unique<false>(*resolved->borrowed.jptr, counts);
                }
            } else if (resolved->kind == JsonBuilderNode::Kind::OwnedJson) {
                canon_validate_strict_unique<false>(resolved->owned, counts);
            }
        }
    }
}

void canon_validate_strict_unique_builder_node(const JsonBuilderNode* node,
                                               CanonicalJsonWorkCounts* counts, std::size_t depth = 0) {
    bool ignored = false;
    node         = unwrap_canon_builder_node(node, nullptr, ignored);
    if (!node) return;
    if (depth >= 32 && is_nonempty_builder_container(node)) {
        canon_validate_strict_unique_builder_node_iterative(node, counts);
        return;
    }
    if (node->kind == JsonBuilderNode::Kind::BorrowedImm) {
        if (node->borrowed.jptr) {
            if (node->borrowed.all_native) {
                canon_validate_strict_unique<true>(*node->borrowed.jptr, counts);
            } else {
                canon_validate_strict_unique<false>(*node->borrowed.jptr, counts);
            }
        }
        return;
    }
    if (node->kind == JsonBuilderNode::Kind::Object && node->obj.count > 0) {
        std::string_view previous;
        bool             first    = true;
        bool             in_order = true;
        for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
            if (!first && !(previous < cur->name)) {
                in_order = false;
                break;
            }
            previous = cur->name;
            first    = false;
        }
        if (!in_order && counts) ++counts->member_name_sets;
        for (const JsonBuilderNode::Member* cur = node->obj.head; cur; cur = cur->next) {
            canon_validate_strict_unique_builder_node(cur->value, counts, depth + 1);
        }
    } else if (node->kind == JsonBuilderNode::Kind::Array && node->arr.count > 0) {
        for (const JsonBuilderNode::Item* it = node->arr.head; it; it = it->next) {
            canon_validate_strict_unique_builder_node(it->value, counts, depth + 1);
        }
    } else if (node->kind == JsonBuilderNode::Kind::OwnedJson) {
        canon_validate_strict_unique<false>(node->owned, counts);
    }
}

JsonNode::Kind kind_of_neojson(const neojson::json* v, const JsonMutBox* box) noexcept {
    if (!v) return JsonNode::Kind::Null;
    using vt = neojson::json::value_t;
    switch (v->type()) {
        case vt::null: return JsonNode::Kind::Null;
        case vt::boolean: return JsonNode::Kind::Bool;
        case vt::number_unsigned: return JsonNode::Kind::Unsigned;
        case vt::number_integer: return JsonNode::Kind::Signed;
        case vt::number_float: return JsonNode::Kind::Real;
        case vt::string: {
            if (box && box->has_raw) {
                std::string_view raw_sv;
                if (try_decode_raw(v, box, raw_sv)) return JsonNode::Kind::RawText;
            }
            return JsonNode::Kind::String;
        }
        case vt::array: return JsonNode::Kind::Array;
        case vt::object: return JsonNode::Kind::Object;
        default: return JsonNode::Kind::Null;
    }
}

}  // namespace

JsonNode::Kind JsonNode::kind() const noexcept {
    if (!raw_) return Kind::Null;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) return kind_of_neojson(t.jptr, box_);
        if (!t.bnode) return Kind::Null;
        using BK = JsonBuilderNode::Kind;
        switch (t.bnode->kind) {
            case BK::Null: return Kind::Null;
            case BK::Bool: return Kind::Bool;
            case BK::Unsigned: return Kind::Unsigned;
            case BK::Signed: return Kind::Signed;
            case BK::Real: return Kind::Real;
            case BK::String: return Kind::String;
            case BK::RawText: return Kind::RawText;
            case BK::Array: return Kind::Array;
            case BK::Object: return Kind::Object;
            default: return Kind::Null;
        }
    }
    return kind_of_neojson(static_cast<const neojson::json*>(raw_), box_);
}

bool JsonNode::as_bool() const noexcept {
    if (!raw_) return false;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) return *t.jptr->get_ptr<const bool*>();
        return t.bnode ? t.bnode->b : false;
    }
    return *static_cast<const neojson::json*>(raw_)->get_ptr<const bool*>();
}

std::uint64_t JsonNode::as_unsigned() const noexcept {
    if (!raw_) return 0;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) return *t.jptr->get_ptr<const std::uint64_t*>();
        return t.bnode ? t.bnode->u : 0;
    }
    return *static_cast<const neojson::json*>(raw_)->get_ptr<const std::uint64_t*>();
}

std::int64_t JsonNode::as_signed() const noexcept {
    if (!raw_) return 0;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) return *t.jptr->get_ptr<const std::int64_t*>();
        return t.bnode ? t.bnode->s : 0;
    }
    return *static_cast<const neojson::json*>(raw_)->get_ptr<const std::int64_t*>();
}

double JsonNode::as_real() const noexcept {
    if (!raw_) return 0.0;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) return *t.jptr->get_ptr<const double*>();
        return t.bnode ? t.bnode->r : 0.0;
    }
    return *static_cast<const neojson::json*>(raw_)->get_ptr<const double*>();
}

std::string_view JsonNode::as_string() const noexcept {
    if (!raw_) return {};
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.jptr) {
            const std::string* sp = t.jptr->get_ptr<const std::string*>();
            return sp ? std::string_view(*sp) : std::string_view{};
        }
        return t.bnode ? t.bnode->sv : std::string_view{};
    }
    const std::string* sp = static_cast<const neojson::json*>(raw_)->get_ptr<const std::string*>();
    return sp ? std::string_view(*sp) : std::string_view{};
}

std::string_view JsonNode::as_raw() const noexcept {
    if (!raw_ || is_tagged_builder_node(raw_)) return {};
    std::string_view sv;
    (void)try_decode_raw(static_cast<const neojson::json*>(raw_), box_, sv);
    return sv;
}

JsonNode JsonNode::member(std::string_view key) const noexcept {
    if (!raw_) return {};
    const neojson::json* v          = nullptr;
    const JsonImmDoc*    owner_imm  = owner_imm_;
    bool                 v_native   = all_native_;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_, owner_imm_);
        owner_imm    = t.owner_imm;
        if (t.bnode) {
            if (t.bnode->kind != JsonBuilderNode::Kind::Object) return {};
            const JsonBuilderNode* ch = find_builder_member(t.bnode, key, key_bloom_mask(key));
            return ch ? JsonNode(tag_builder_node(ch), nullptr, t.all_native, owner_imm) : JsonNode{};
        }
        v        = t.jptr;
        v_native = t.all_native;
        if (!v) return {};
    } else {
        v = static_cast<const neojson::json*>(raw_);
    }
    if (!v->is_object()) return {};
    if (v_native) {
        const auto* obj = v->get_ptr<const neojson::json::object_t*>();
        const auto  it  = obj->find(key);
        if (it == obj->cend()) return {};
        return JsonNode(&it->second, box_, true, owner_imm);
    }
    try {
        const auto it = v->find(key);
        if (it == v->cend()) return {};
        return JsonNode(&(*it), box_, false, owner_imm);
    } catch (...) {
        return {};
    }
}

ImmutableNodeIdentity JsonNode::immutable_identity() const noexcept {
    if (!raw_) return {};
    const void*       ptr       = raw_;
    const JsonMutBox* cur_box   = box_;
    const JsonImmDoc* owner_imm = owner_imm_;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_, owner_imm_);
        owner_imm    = t.owner_imm;
        cur_box      = nullptr;
        ptr          = t.bnode ? static_cast<const void*>(t.bnode) : static_cast<const void*>(t.jptr);
    }
    if (!ptr || !owner_imm) return {};
    if (cur_box != nullptr) {
        if (cur_box->has_raw || cur_box->total_path_handles.load(std::memory_order_acquire) != 0 ||
            cur_box->imm.get() != owner_imm) {
            return {};
        }
        const neojson::json* imm_root_ptr =
            owner_imm->pair_state
                ? owner_imm->pair_state->materialized.load(std::memory_order_acquire)
                : (owner_imm->builder_state
                       ? owner_imm->builder_state->materialized.load(std::memory_order_acquire)
                       : &owner_imm->value);
        if (!imm_root_ptr || cur_box->imm_root != imm_root_ptr) return {};
    }
    mark_imm_shared(owner_imm);
    return ImmutableNodeIdentity{owner_imm->imm_id, ptr};
}

std::size_t JsonNode::size() const noexcept {
    if (!raw_) return 0;
    const neojson::json* v        = nullptr;
    bool                 v_native = all_native_;
    if (is_tagged_builder_node(raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(raw_), all_native_);
        if (t.bnode) {
            using BK = JsonBuilderNode::Kind;
            switch (t.bnode->kind) {
                case BK::Array: return t.bnode->arr.count;
                case BK::Object: return t.bnode->obj.count;
                case BK::String: return t.bnode->sv.size();
                default: return 0;
            }
        }
        v        = t.jptr;
        v_native = t.all_native;
        if (!v) return 0;
    } else {
        v = static_cast<const neojson::json*>(raw_);
    }
    switch (kind_of_neojson(v, box_)) {
        case Kind::Array:
            return v_native ? v->get_ptr<const neojson::json::array_t*>()->size() : v->size();
        case Kind::Object:
            return v_native ? v->get_ptr<const neojson::json::object_t*>()->size() : v->size();
        case Kind::String: return v->get_ptr<const std::string*>()->size();
        default: return 0;
    }
}

JsonNode::ArrayCursor::ArrayCursor(JsonNode array) noexcept
    : container_(nullptr),
      box_(nullptr),
      owner_imm_(array.owner_imm_),
      iter_state_{0, 0},
      remaining_(0),
      native_mode_(false) {
    if (!array.raw_) return;
    const neojson::json* j        = nullptr;
    bool                 j_native = array.all_native_;
    if (is_tagged_builder_node(array.raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(array.raw_), array.all_native_, array.owner_imm_);
        owner_imm_   = t.owner_imm;
        if (t.bnode) {
            if (t.bnode->kind != JsonBuilderNode::Kind::Array || t.bnode->arr.count == 0) return;
            const JsonBuilderNode::Item* ptr = t.bnode->arr.head;
            std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
            container_   = tag_builder_node(t.bnode);
            remaining_   = t.bnode->arr.count;
            native_mode_ = t.all_native;
            return;
        }
        j        = t.jptr;
        j_native = t.all_native;
        if (!j) return;
    } else {
        j = static_cast<const neojson::json*>(array.raw_);
    }
    if (!j->is_array() || j->empty()) return;
    box_       = array.box_;
    container_ = j;
    if (j_native) {
        const auto*          arr = j->get_ptr<const neojson::json::array_t*>();
        const neojson::json* ptr = arr->data();
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        remaining_   = arr->size();
        native_mode_ = true;
        return;
    }
    const std::size_t             n  = j->size();
    remaining_                       = n;
    neojson::json::const_iterator it = j->cbegin();
    std::memcpy(iter_state_, &it, sizeof(it));
}

JsonNode JsonNode::ArrayCursor::next() noexcept {
    if (remaining_ == 0 || !container_) return {};
    if (is_tagged_builder_node(container_)) {
        const JsonBuilderNode::Item* ptr = nullptr;
        std::memcpy(&ptr, &iter_state_[0], sizeof(ptr));
        const JsonBuilderNode* elem = ptr->value;
        ptr                         = ptr->next;
        --remaining_;
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        return elem ? JsonNode(tag_builder_node(elem), nullptr, native_mode_, owner_imm_) : JsonNode{};
    }
    if (native_mode_) {
        const neojson::json* ptr = nullptr;
        std::memcpy(&ptr, &iter_state_[0], sizeof(ptr));
        const neojson::json* elem = ptr++;
        --remaining_;
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        return JsonNode(elem, box_, true, owner_imm_);
    }
    neojson::json::const_iterator it;
    std::memcpy(&it, iter_state_, sizeof(it));
    const neojson::json& elem = *it;
    ++it;
    --remaining_;
    std::memcpy(iter_state_, &it, sizeof(it));
    return JsonNode(&elem, box_, false, owner_imm_);
}

JsonNode::ObjectCursor::ObjectCursor(JsonNode object) noexcept
    : container_(nullptr),
      box_(nullptr),
      owner_imm_(object.owner_imm_),
      iter_state_{0, 0},
      remaining_(0),
      native_mode_(false) {
    if (!object.raw_) return;
    const neojson::json* j        = nullptr;
    bool                 j_native = object.all_native_;
    if (is_tagged_builder_node(object.raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(object.raw_), object.all_native_, object.owner_imm_);
        owner_imm_   = t.owner_imm;
        if (t.bnode) {
            if (t.bnode->kind != JsonBuilderNode::Kind::Object || t.bnode->obj.count == 0) return;
            const JsonBuilderNode::Member* ptr = t.bnode->obj.head;
            std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
            container_   = tag_builder_node(t.bnode);
            remaining_   = t.bnode->obj.count;
            native_mode_ = t.all_native;
            return;
        }
        j        = t.jptr;
        j_native = t.all_native;
        if (!j) return;
    } else {
        j = static_cast<const neojson::json*>(object.raw_);
    }
    if (!j->is_object() || j->empty()) return;
    box_       = object.box_;
    container_ = j;
    if (j_native) {
        const auto*                                obj = j->get_ptr<const neojson::json::object_t*>();
        const neojson::json::object_t::value_type* ptr = obj->data();
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        remaining_   = obj->size();
        native_mode_ = true;
        return;
    }
    const std::size_t             n  = j->size();
    remaining_                       = n;
    neojson::json::const_iterator it = j->cbegin();
    std::memcpy(iter_state_, &it, sizeof(it));
}

bool JsonNode::ObjectCursor::next(std::string_view& key_out, JsonNode& value_out) noexcept {
    if (remaining_ == 0 || !container_) return false;
    if (is_tagged_builder_node(container_)) {
        const JsonBuilderNode::Member* ptr = nullptr;
        std::memcpy(&ptr, &iter_state_[0], sizeof(ptr));
        key_out = ptr->name;
        value_out =
            ptr->value ? JsonNode(tag_builder_node(ptr->value), nullptr, native_mode_, owner_imm_) : JsonNode{};
        ptr = ptr->next;
        --remaining_;
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        return true;
    }
    if (native_mode_) {
        const neojson::json::object_t::value_type* ptr = nullptr;
        std::memcpy(&ptr, &iter_state_[0], sizeof(ptr));
        key_out   = std::string_view(ptr->first);
        value_out = JsonNode(&ptr->second, box_, true, owner_imm_);
        ++ptr;
        --remaining_;
        std::memcpy(&iter_state_[0], &ptr, sizeof(ptr));
        return true;
    }
    neojson::json::const_iterator it;
    std::memcpy(&it, iter_state_, sizeof(it));
    key_out   = std::string_view(it.key());
    value_out = JsonNode(&it.value(), box_, false, owner_imm_);
    ++it;
    --remaining_;
    std::memcpy(iter_state_, &it, sizeof(it));
    return true;
}

JsonNode JsonTree::root(const json& value) noexcept {
    if (const auto* bs = JsonAccess::fast_builder_state(value)) {
        return JsonNode(tag_builder_node(bs->root), nullptr, value.imm_->all_native_containers, value.imm_.get());
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = JsonAccess::resolve_const_full(value, b, imm, all_native);
    const JsonImmDoc*    owner_imm  = nullptr;
    if (imm != nullptr) {
        if (b == nullptr) {
            owner_imm = imm;
        } else if (!b->has_raw && b->imm.get() == imm && !value.path_ && !value.is_subview_ &&
                   b->total_path_handles.load(std::memory_order_acquire) == 0) {
            const neojson::json* imm_root_ptr =
                imm->pair_state
                    ? imm->pair_state->materialized.load(std::memory_order_acquire)
                    : (imm->builder_state
                           ? imm->builder_state->materialized.load(std::memory_order_acquire)
                           : &imm->value);
            if (imm_root_ptr && b->imm_root == imm_root_ptr) {
                owner_imm = imm;
            }
        }
    }
    return JsonNode(v, b, all_native, owner_imm);
}

JsonNode JsonTree::mutable_root(json& value) {
    if (value.doc_id_ == 0) {
        value = json(nullptr);
    }
    neojson::json* r = nullptr;
    if (value.box_ && value.box_.use_count() == 1 && !value.box_->imm && !value.path_ &&
        !value.view_node_ && !value.is_subview_) {
        inline_slot(value.storage_) = neojson::json();
        r                           = &value.box_->root;
    } else if (!value.box_ && value.imm_ && !value.view_node_ && !value.is_subview_ &&
               !value.imm_->pair_state && !value.imm_->builder_state &&
               !value.imm_->shared_ever.load(std::memory_order_acquire)) {
        auto       box              = make_json_box();
        const bool was_native       = value.imm_->all_native_containers;
        box->root                   = std::move(const_cast<JsonImmDoc*>(value.imm_.get())->value);
        box->all_native_containers  = was_native;
        value.imm_.reset();
        JsonAccess::set_box_exclusive(value, std::move(box));
        value.path_depth_           = 0;
        value.handle_epoch_         = 0;
        value.write_through_assign_ = false;
        inline_slot(value.storage_) = neojson::json();
        r                           = &value.box_->root;
    } else if (value.is_subview_ || (value.box_ && value.box_.use_count() > 1) ||
               (value.box_ && value.box_->imm) || value.imm_ || value.path_ || value.view_node_) {
        const JsonMutBox*    vb         = nullptr;
        const JsonImmDoc*    vi         = nullptr;
        bool                 src_native = false;
        const neojson::json* src        = JsonAccess::resolve_const_full(value, vb, vi, src_native);
        auto                 box        = make_json_box();
        if (src) {
            if (vb && vb->has_raw) {
                JsonAccess::clone_node_for_box(JsonNode(src, vb, src_native), *box, box->root);
            } else if (is_nonempty_container(*src)) {
                box->root                  = clone_to_native_tree(*src, src_native);
                box->all_native_containers = true;
            } else {
                box->root                  = copy_leaf_or_empty(*src);
                box->all_native_containers = true;
            }
        } else {
            box->all_native_containers = true;
        }
        unregister_path_handle(value.box_, value.path_depth_);
        value.imm_.reset();
        JsonAccess::set_box_exclusive(value, std::move(box));
        value.path_.reset();
        value.path_depth_           = 0;
        value.handle_epoch_         = 0;
        value.view_node_            = nullptr;
        value.is_subview_           = false;
        value.write_through_assign_ = false;
        inline_slot(value.storage_) = neojson::json();
        r                           = &value.box_->root;
    } else {
        auto box                   = make_json_box();
        box->root                  = std::move(inline_slot(value.storage_));
        box->all_native_containers = value.inline_native_;
        inline_slot(value.storage_) = neojson::json();
        JsonAccess::set_box_exclusive(value, std::move(box));
        value.path_depth_           = 0;
        value.handle_epoch_         = 0;
        value.write_through_assign_ = false;
        value.inline_native_        = true;
        r                           = &value.box_->root;
    }
    if (!value.box_->all_native_containers) {
        detach_containers_keeping_strings(*r);
        value.box_->all_native_containers = true;
    }
    return JsonNode(r, value.box_.get(), true);
}

bool JsonTree::same_document(const json& left, const json& right) noexcept {
    return left.doc_id_ != 0 && left.doc_id_ == right.doc_id_;
}

bool JsonTree::same_immutable_root(const json& left, const json& right) noexcept {
    const auto immutable_root = [](const json& value) noexcept -> const JsonImmDoc* {
        if (value.doc_id_ == 0 || value.is_subview_ || value.path_ || value.view_node_) {
            return nullptr;
        }
        const JsonMutBox* b = value.box_raw_.load(std::memory_order_acquire);
        if (!b) return value.imm_.get();
        if (b->has_raw || !b->imm ||
            b->total_path_handles.load(std::memory_order_acquire) != 0) {
            return nullptr;
        }
        const neojson::json* imm_root_ptr =
            b->imm->pair_state
                ? b->imm->pair_state->materialized.load(std::memory_order_acquire)
                : (b->imm->builder_state
                       ? b->imm->builder_state->materialized.load(std::memory_order_acquire)
                       : &b->imm->value);
        if (!imm_root_ptr || b->imm_root != imm_root_ptr) return nullptr;
        return b->imm.get();
    };
    const JsonImmDoc* li = immutable_root(left);
    return li != nullptr && li == immutable_root(right);
}

bool JsonTree::holds_document_root(const json& value) noexcept {
    return value.doc_id_ != 0 && !value.is_subview_ && !value.path_ && !value.view_node_;
}

bool JsonTree::equal(const json& left, const json& right) noexcept {
    const JsonMutBox*    lb = nullptr;
    const JsonMutBox*    rb = nullptr;
    const neojson::json* l  = JsonAccess::resolve_const_with_box(left, lb);
    const neojson::json* r  = JsonAccess::resolve_const_with_box(right, rb);
    if (!l || !r) return false;
    return nodes_equal_iterative(l, lb, r, rb);
}

std::size_t JsonTree::allocated_bytes(const json& value) noexcept {
    const JsonMutBox*    b = nullptr;
    const neojson::json* v = JsonAccess::resolve_const_with_box(value, b);
    if (!v) return 0;
    try {
        return estimate_subtree_bytes(*v, b);
    } catch (...) {
        return kNodeStorageBytes;
    }
}

json JsonTree::view(const json& owner, JsonNode value) {
    if (!value.is_valid() || owner.doc_id_ == 0) return json();
    if (is_tagged_builder_node(value.raw_)) {
        json scalar_out;
        if (JsonAccess::try_make_builder_scalar_subview(
                untag_builder_node(value.raw_), value.all_native_, owner.doc_id_, scalar_out)) {
            const JsonImmBuilderState* bs = JsonAccess::fast_builder_state(owner);
            const bool is_root            = (bs && value.raw_ == tag_builder_node(bs->root));
            if (!is_root) return scalar_out;
            // scalar/empty cannot be a lazy builder root anyway, fall through if somehow root
        }
        const JsonImmBuilderState* bs = JsonAccess::fast_builder_state(owner);
        if (bs && value.raw_ == tag_builder_node(bs->root)) {
            mark_imm_shared(owner.imm_.get());
            json out;
            out.imm_        = owner.imm_;
            out.doc_id_     = owner.doc_id_;
            out.is_subview_ = false;
            return out;
        }
        const auto t = unwrap_builder_node(untag_builder_node(value.raw_), value.all_native_);
        if (t.bnode) {
            json out;
            out.imm_ = make_imm_doc(materialize_builder_node(t.bnode, nullptr), t.all_native);
            out.doc_id_     = owner.doc_id_;
            out.is_subview_ = true;
            return out;
        }
        if (t.jptr) {
            json out;
            if (is_nonempty_container(*t.jptr)) {
                out.imm_ = make_imm_doc(neojson::json(*t.jptr), t.all_native);
            } else {
                out = JsonAccess::make_standalone(copy_leaf_or_empty(*t.jptr));
            }
            out.doc_id_     = owner.doc_id_;
            out.is_subview_ = true;
            return out;
        }
        return JsonAccess::make_subview_standalone(neojson::json(), owner.doc_id_);
    }
    const JsonMutBox*    ob         = nullptr;
    const JsonImmDoc*    oimm       = nullptr;
    bool                 onative    = false;
    const neojson::json* owner_root = JsonAccess::resolve_const_full(owner, ob, oimm, onative);
    const bool           is_root    = (owner_root == value.raw_);
    if (value.box_ && value.box_ == ob && !ob->imm) {
        json out;
        JsonAccess::set_box_exclusive(out, owner.box_);
        out.view_node_  = const_cast<void*>(value.raw_);
        out.doc_id_     = owner.doc_id_;
        out.is_subview_ = !is_root;
        return out;
    }
    const auto& imm_ref = JsonAccess::owner_imm_ptr(owner, ob);
    if (imm_ref && is_nonempty_container(*static_cast<const neojson::json*>(value.raw_))) {
        mark_imm_shared(imm_ref.get());
        json out;
        out.imm_ = imm_ref;
        const neojson::json* imm_root_ptr =
            imm_ref->pair_state
                ? imm_ref->pair_state->materialized.load(std::memory_order_acquire)
                : (imm_ref->builder_state
                       ? imm_ref->builder_state->materialized.load(std::memory_order_acquire)
                       : &imm_ref->value);
        const bool at_imm_root = (value.raw_ == imm_root_ptr);
        out.view_node_         = at_imm_root ? nullptr : const_cast<void*>(value.raw_);
        out.doc_id_            = owner.doc_id_;
        out.is_subview_        = !is_root;
        return out;
    }
    const auto*   raw    = static_cast<const neojson::json*>(value.raw_);
    neojson::json copied = is_nonempty_container(*raw) ? neojson::json(*raw) : copy_leaf_or_empty(*raw);
    json          out;
    inline_slot(out.storage_).~json();
    ::new (out.storage_) neojson::json(std::move(copied));
    out.inline_native_ = !is_nonempty_container(inline_slot(out.storage_));
    out.doc_id_        = owner.doc_id_;
    out.is_subview_    = !is_root;
    return out;
}

json JsonTree::detached_view(const json& owner, JsonNode value) {
    if (!value.is_valid() || owner.doc_id_ == 0) return json();
    if (is_tagged_builder_node(value.raw_)) {
        const auto* raw_bnode = untag_builder_node(value.raw_);
        if (raw_bnode && raw_bnode->kind == JsonBuilderNode::Kind::BorrowedImm &&
            raw_bnode->borrowed.hold != nullptr && raw_bnode->borrowed.hold->imm) {
            const auto& held = raw_bnode->borrowed.hold->imm;
            mark_imm_shared(held.get());
            json out;
            out.imm_    = held;
            out.doc_id_ = next_doc_id();
            return out;
        }
        const auto t = unwrap_builder_node(raw_bnode, value.all_native_);
        if (t.bnode) {
            return JsonAccess::make_owned_value(materialize_builder_node(t.bnode, nullptr), t.all_native);
        }
        if (t.jptr) {
            if (is_nonempty_container(*t.jptr)) {
                return JsonAccess::make_owned_value(clone_to_native_tree(*t.jptr, t.all_native), true);
            }
            return JsonAccess::make_standalone(copy_leaf_or_empty(*t.jptr));
        }
        return JsonAccess::make_standalone(neojson::json());
    }
    if (value.box_ && value.box_->has_raw) {
        JsonBuilder b;
        return std::move(b).finish(b.copy(value));
    }
    const auto* v = static_cast<const neojson::json*>(value.raw_);
    if (is_nonempty_container(*v)) {
        return JsonAccess::make_owned_value(clone_to_native_tree(*v, value.all_native_), true);
    }
    return JsonAccess::make_standalone(copy_leaf_or_empty(*v));
}

void JsonTree::freeze_immutable(json& value) {
    if (value.doc_id_ == 0) return;
    if (value.path_ || value.view_node_ || value.is_subview_) {
        json detached(value);
        // Clear write_through_assign_ after copy succeeds so moving `detached`
        // replaces `value`'s handle instead of writing back into the parent box.
        value.write_through_assign_ = false;
        value = std::move(detached);
        return;
    }
    JsonMutBox* box = value.box_raw_.load(std::memory_order_acquire);
    if (!box) {
        if (!value.imm_ && is_nonempty_container(inline_slot(value.storage_))) {
            neojson::json moved = std::move(inline_slot(value.storage_));
            value.imm_ = make_imm_doc(value.inline_native_ ? std::move(moved)
                                                           : clone_to_native_tree(moved, false),
                                      true);
            value.inline_native_        = true;
            value.view_node_            = nullptr;
            value.is_subview_           = false;
            value.write_through_assign_ = false;
            inline_slot(value.storage_) = neojson::json();
        }
        return;
    }
    if (box->has_raw) {
        return;
    }
    if (box->imm) {
        mark_imm_shared(box->imm.get());
        std::shared_ptr<const JsonImmDoc> imm = box->imm;
        const neojson::json*              imm_root_ptr =
            imm->pair_state
                ? imm->pair_state->materialized.load(std::memory_order_acquire)
                : (imm->builder_state
                       ? imm->builder_state->materialized.load(std::memory_order_acquire)
                       : &imm->value);
        if (imm_root_ptr && (!box->imm_root || box->imm_root == imm_root_ptr)) {
            value.imm_ = std::move(imm);
            JsonAccess::clear_box_exclusive(value);
            value.view_node_            = nullptr;
            value.is_subview_           = false;
            value.write_through_assign_ = false;
            value.inline_native_        = true;
            return;
        }
        const neojson::json& src = box->imm_root ? *box->imm_root : imm_doc_root_value(*imm);
        if (!is_nonempty_container(src)) {
            value.write_through_assign_ = false;
            value = JsonAccess::make_standalone(copy_leaf_or_empty(src));
            return;
        }
        value.imm_ = make_imm_doc(clone_to_native_tree(src, imm->all_native_containers), true);
        JsonAccess::clear_box_exclusive(value);
        value.view_node_            = nullptr;
        value.is_subview_           = false;
        value.write_through_assign_ = false;
        value.inline_native_        = true;
        return;
    }
    if (!is_nonempty_container(box->root)) {
        value.write_through_assign_ = false;
        value = JsonAccess::make_standalone(copy_leaf_or_empty(box->root));
        return;
    }
    if (value.box_.use_count() == 1 && box->total_path_handles.load(std::memory_order_acquire) == 0) {
        neojson::json owned_root = std::move(box->root);
        const bool    native     = box->all_native_containers;
        value.imm_               = make_imm_doc(std::move(owned_root), native);
    } else {
        value.imm_ = make_imm_doc(clone_to_native_tree(box->root, box->all_native_containers), true);
    }
    JsonAccess::clear_box_exclusive(value);
    value.view_node_            = nullptr;
    value.is_subview_           = false;
    value.write_through_assign_ = false;
    value.inline_native_        = true;
    inline_slot(value.storage_) = neojson::json();
}

void JsonTree::append_array_in_place(json& target, const json& incoming) {
    if (target.is_array() && incoming.is_array() && incoming.empty()) {
        return;
    }
    std::optional<json> owned_incoming;
    if (&target == &incoming || JsonTree::same_document(target, incoming)) {
        owned_incoming = JsonTree::clone_owned_root(incoming);
    }
    const json& safe_incoming = owned_incoming ? *owned_incoming : incoming;

    if (!target.is_array()) {
        json replacement = json::array();
        JsonTree::append_array_in_place(replacement, safe_incoming);
        target = std::move(replacement);
        return;
    }
    (void)mutable_root(target);
    JsonMutBox* target_box = target.box_.get();
    auto*       arr        = target_box->root.get_ptr<neojson::json::array_t*>();

    const JsonMutBox*    src_box    = nullptr;
    const JsonImmDoc*    src_imm    = nullptr;
    bool                 src_native = false;
    const neojson::json* src        = JsonAccess::resolve_const_full(safe_incoming, src_box, src_imm, src_native);
    const bool           src_raw    = (src_box && src_box->has_raw);

    const std::size_t old_size       = arr->size();
    const bool        old_all_native = target_box->all_native_containers;
    const bool        old_has_raw    = target_box->has_raw;

    const auto clone_element = [&](const neojson::json* elem, bool elem_native) -> neojson::json {
        if (!elem) return neojson::json();
        if (src_raw && src_box) {
            neojson::json copied;
            JsonAccess::clone_node_for_box(JsonNode(elem, src_box, elem_native), *target_box, copied);
            return copied;
        }
        if (is_nonempty_container(*elem)) {
            if (elem_native) return clone_to_native_tree(*elem, true);
            if (is_small_container_tree(*elem)) return clone_to_native_tree(*elem, false);
            target_box->all_native_containers = false;
            return neojson::json(*elem);
        }
        return elem->is_object()
                   ? neojson::json::object()
                   : (elem->is_array() ? neojson::json::array() : neojson::json(*elem));
    };

    try {
        if (src && src->is_array()) {
            const std::size_t add_count = src->size();
            if (add_count == 0) return;
            if (add_count > std::numeric_limits<std::size_t>::max() - old_size) {
                throw std::length_error("Json array append overflows size_t");
            }
            if (add_count > arr->capacity() - old_size) {
                const std::size_t cap     = arr->capacity();
                const std::size_t doubled = cap <= std::numeric_limits<std::size_t>::max() / 2u
                                                ? cap * 2u
                                                : std::numeric_limits<std::size_t>::max();
                arr->reserve(std::max(old_size + add_count, doubled));
            }
            if (src_native) {
                const auto* src_arr = src->get_ptr<const neojson::json::array_t*>();
                for (const auto& elem : *src_arr) {
                    arr->push_back(clone_element(&elem, true));
                }
            } else {
                for (auto it = src->cbegin(), end = src->cend(); it != end; ++it) {
                    arr->push_back(clone_element(&(*it), false));
                }
            }
        } else {
            arr->push_back(clone_element(src, src_native));
        }
    } catch (...) {
        arr->resize(old_size);
        target_box->all_native_containers = old_all_native;
        target_box->has_raw               = old_has_raw;
        throw;
    }
}

JsonNode JsonTree::make_null(json& owner) {
    return JsonAccess::alloc_pool_node(owner, neojson::json());
}

JsonNode JsonTree::make_bool(json& owner, bool value) {
    return JsonAccess::alloc_pool_node(owner, neojson::json(value));
}

JsonNode JsonTree::make_uint(json& owner, std::uint64_t value) {
    return JsonAccess::alloc_pool_node(owner, neojson::json(value));
}

JsonNode JsonTree::make_sint(json& owner, std::int64_t value) {
    return JsonAccess::alloc_pool_node(owner, neojson::json(value));
}

JsonNode JsonTree::make_real(json& owner, double value) {
    return JsonAccess::alloc_pool_node(owner, neojson::json(value));
}

JsonNode JsonTree::make_string(json& owner, std::string_view value) {
    return JsonAccess::alloc_pool_node(owner, neojson::json(value));
}

JsonNode JsonTree::make_cstring(json& owner, const char* value) {
    return value ? JsonAccess::alloc_pool_node(owner, neojson::json(std::string_view(value))) : make_null(owner);
}

JsonNode JsonTree::make_raw(json& owner, std::string_view value) {
    if (!owner.box_ || owner.box_->imm) (void)mutable_root(owner);
    owner.box_->has_raw = true;
    if (!owner.box_->raw_texts) owner.box_->raw_texts = std::make_unique<std::deque<std::string>>();
    const std::uint64_t id = static_cast<std::uint64_t>(owner.box_->raw_texts->size());
    owner.box_->raw_texts->emplace_back(value);
    return JsonAccess::alloc_pool_node(owner, neojson::json(make_raw_sentinel(owner.box_.get(), id)));
}

JsonNode JsonTree::make_array(json& owner) {
    neojson::json a = neojson::json::array();
    (void)a.get_ptr<neojson::json::array_t*>();
    return JsonAccess::alloc_pool_node(owner, std::move(a));
}

JsonNode JsonTree::make_object(json& owner) {
    neojson::json o = neojson::json::object();
    (void)o.get_ptr<neojson::json::object_t*>();
    return JsonAccess::alloc_pool_node(owner, std::move(o));
}

void JsonTree::arr_append(JsonNode array, JsonNode item) {
    if (!array.raw_ || is_tagged_builder_node(array.raw_) || !item.raw_) return;
    auto* arr = const_cast<neojson::json*>(static_cast<const neojson::json*>(array.raw_));
    if (!arr->is_array()) return;
    auto* vec = arr->get_ptr<neojson::json::array_t*>();
    if (is_tagged_builder_node(item.raw_)) {
        neojson::json mat = materialize_builder_node(untag_builder_node(item.raw_), nullptr);
        if (!item.all_native_ && is_nonempty_container(mat)) {
            mat = clone_to_native_tree(mat, false);
        }
        vec->push_back(std::move(mat));
        return;
    }
    if (item.is_raw() && item.box_ != array.box_ && array.box_) {
        auto*         box = const_cast<JsonMutBox*>(array.box_);
        neojson::json copied;
        JsonAccess::clone_node_for_box(item, *box, copied);
        vec->push_back(std::move(copied));
        return;
    }
    const auto* iv = static_cast<const neojson::json*>(item.raw_);
    if (is_nonempty_container(*iv) && array.box_) {
        vec->push_back(clone_to_native_tree(*iv, item.all_native_));
        return;
    }
    vec->push_back(iv->is_object()
                       ? neojson::json::object()
                       : (iv->is_array() ? neojson::json::array() : neojson::json(*iv)));
}

void JsonTree::obj_add(json& owner, JsonNode object, std::string_view key, JsonNode value) {
    put_member(owner, object, key, value);
}

void JsonTree::put_member(json& owner, JsonNode object, std::string_view key, JsonNode value) {
    if (!object.raw_ || is_tagged_builder_node(object.raw_)) return;
    auto* obj = const_cast<neojson::json*>(static_cast<const neojson::json*>(object.raw_));
    if (!obj->is_object()) return;
    if (!owner.box_ || owner.box_->imm) (void)mutable_root(owner);
    if (!value.raw_) {
        set_native_member(*obj, key, neojson::json());
        return;
    }
    if (is_tagged_builder_node(value.raw_)) {
        neojson::json mat = materialize_builder_node(untag_builder_node(value.raw_), nullptr);
        if (!value.all_native_ && is_nonempty_container(mat)) {
            mat = clone_to_native_tree(mat, false);
        }
        set_native_member(*obj, key, std::move(mat));
        return;
    }
    if (value.is_raw() && value.box_ != owner.box_.get()) {
        neojson::json copied;
        JsonAccess::clone_node_for_box(value, *owner.box_, copied);
        set_native_member(*obj, key, std::move(copied));
        return;
    }
    const auto* vv = static_cast<const neojson::json*>(value.raw_);
    if (is_nonempty_container(*vv)) {
        set_native_member(*obj, key, clone_to_native_tree(*vv, value.all_native_));
        return;
    }
    set_native_member(*obj, key,
                      vv->is_object()
                          ? neojson::json::object()
                          : (vv->is_array() ? neojson::json::array() : neojson::json(*vv)));
}

void JsonTree::put_string(json& owner, JsonNode object, std::string_view key, std::string_view value) {
    auto* obj = const_cast<neojson::json*>(static_cast<const neojson::json*>(object.raw_));
    if (!obj || !obj->is_object()) return;
    if (!owner.box_ || owner.box_->imm) (void)mutable_root(owner);
    set_native_member(*obj, key, neojson::json(value));
}

bool JsonTree::erase_member(JsonNode object, std::string_view key) noexcept {
    if (!object.raw_) return false;
    auto* obj = const_cast<neojson::json*>(static_cast<const neojson::json*>(object.raw_));
    if (!obj->is_object() || obj->empty()) return false;
    try {
        if (auto* map = obj->get_ptr<neojson::json::object_t*>()) {
            return map->erase(key) > 0;
        }
        return obj->erase(key) > 0;
    } catch (...) {
        return false;
    }
}

void JsonTree::append_member(json& object, std::string_view key, const json& value) {
    const JsonMutBox*    vbox_pre = value.box_raw_.load(std::memory_order_acquire);
    const bool           raw_src  = (vbox_pre && vbox_pre->has_raw);
    neojson::json*       obj      = raw_src ? JsonAccess::resolve_mutable(object, false)
                                            : JsonAccess::resolve_direct_mutable(object, false);
    if (!obj || !obj->is_object()) return;
    const JsonMutBox*    vbox       = nullptr;
    const JsonImmDoc*    vimm       = nullptr;
    bool                 v_native   = false;
    const neojson::json* v          = JsonAccess::resolve_const_full(value, vbox, vimm, v_native);
    if (!v) {
        set_native_member(*obj, key, neojson::json());
    } else if (raw_src && vbox) {
        neojson::json copied;
        JsonAccess::clone_node_for_box(JsonNode(v, vbox, v_native), *object.box_, copied);
        set_native_member(*obj, key, std::move(copied));
    } else if (is_nonempty_container(*v)) {
        if (v_native) {
            set_native_member(*obj, key, clone_to_native_tree(*v, true));
        } else if (is_small_container_tree(*v)) {
            set_native_member(*obj, key, clone_to_native_tree(*v, false));
        } else {
            if (object.box_) object.box_->all_native_containers = false;
            else object.inline_native_ = false;
            set_native_member(*obj, key, neojson::json(*v));
        }
    } else {
        set_native_member(*obj, key,
                          v->is_object()
                              ? neojson::json::object()
                              : (v->is_array() ? neojson::json::array() : neojson::json(*v)));
    }
}

void JsonTree::set_string_ref(JsonNode node, std::string_view value) noexcept {
    if (!node.raw_) return;
    try {
        *const_cast<neojson::json*>(static_cast<const neojson::json*>(node.raw_)) = neojson::json(value);
    } catch (...) {
    }
}

json JsonTree::parse_checked(std::string_view text, std::size_t max_depth, bool check_duplicates,
                             void (*on_unsorted_object)() noexcept) {
    neojson::json parsed = parse_neojson(text, max_depth);
    if (check_duplicates && (parsed.is_object() || parsed.is_array())) {
        scan_no_duplicate_keys(text, on_unsorted_object);
    }
    return JsonAccess::make_owned_value(std::move(parsed), false);
}

CanonicalMeasureResult JsonTree::measure_canonical(const json& value, std::size_t max_depth,
                                                   std::size_t max_bytes, bool compute_written,
                                                   const void* watch_part,
                                                   CanonicalJsonWorkCounts* counts) {
    CanonicalMeasureResult out;
    if (const auto* bs = JsonAccess::fast_builder_state(value)) {
        const CanonSizes sizes =
            compute_written
                ? canon_measure_builder_node<true>(bs->root, 1, max_depth, max_bytes, watch_part, out, counts)
                : canon_measure_builder_node<false>(bs->root, 1, max_depth, max_bytes, watch_part, out, counts);
        out.charged = sizes.charged;
        out.written = sizes.written;
        return out;
    }
    const JsonMutBox*      box        = nullptr;
    const JsonImmDoc*      imm        = nullptr;
    bool                   all_native = false;
    const neojson::json*   v          = JsonAccess::resolve_const_full(value, box, imm, all_native);
    if (!v) {
        if (1 > max_depth) {
            throw JsonLimitExceeded(JsonLimit::Depth, "Program JSON exceeds the maximum nesting depth");
        }
        out.charged = 4;
        out.written = compute_written ? 4 : 0;
        out.deepest = 1;
        return out;
    }
    const bool has_raw = (box && box->has_raw);
    CanonSizes sizes;
    if (all_native) {
        if (has_raw) {
            sizes = compute_written
                        ? canon_measure_node<true, true, true>(*v, box, 1, max_depth, max_bytes, watch_part, out, counts)
                        : canon_measure_node<true, true, false>(*v, box, 1, max_depth, max_bytes, watch_part, out, counts);
        } else {
            sizes = compute_written
                        ? canon_measure_node<true, false, true>(*v, nullptr, 1, max_depth, max_bytes, watch_part, out, counts)
                        : canon_measure_node<true, false, false>(*v, nullptr, 1, max_depth, max_bytes, watch_part, out, counts);
        }
    } else if (!has_raw) {
        sizes = compute_written
                    ? canon_measure_node<false, false, true>(*v, nullptr, 1, max_depth, max_bytes, watch_part, out, counts)
                    : canon_measure_node<false, false, false>(*v, nullptr, 1, max_depth, max_bytes, watch_part, out, counts);
    } else {
        sizes = compute_written
                    ? canon_measure_node<false, true, true>(*v, box, 1, max_depth, max_bytes, watch_part, out, counts)
                    : canon_measure_node<false, true, false>(*v, box, 1, max_depth, max_bytes, watch_part, out, counts);
    }
    out.charged = sizes.charged;
    out.written = sizes.written;
    return out;
}

void JsonTree::append_canonical(std::string& out, const json& value, CanonicalJsonWorkCounts* counts) {
    if (const auto* bs = JsonAccess::fast_builder_state(value)) {
        CanonOut w(out);
        append_canonical_builder_node(w, bs->root, counts);
        w.flush();
        return;
    }
    const JsonMutBox*    box        = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = JsonAccess::resolve_const_full(value, box, imm, all_native);
    if (!v) {
        out += "null";
        return;
    }
    CanonOut   w(out);
    const bool has_raw = (box && box->has_raw);
    if (all_native) {
        if (has_raw) {
            append_canonical_value<true, true>(w, *v, box, counts);
        } else {
            append_canonical_value<true, false>(w, *v, nullptr, counts);
        }
    } else if (!has_raw) {
        append_canonical_value<false, false>(w, *v, nullptr, counts);
    } else {
        append_canonical_value<false, true>(w, *v, box, counts);
    }
    w.flush();
}

std::size_t JsonTree::append_canonical_string(std::string& out, std::string_view value,
                                              std::size_t current_charge, std::size_t max_bytes,
                                              CanonicalJsonWorkCounts* counts) {
    if (current_charge > max_bytes || max_bytes - current_charge < 2u ||
        value.size() > max_bytes - current_charge - 2u) {
        throw JsonLimitExceeded(JsonLimit::Bytes, "Program JSON exceeds the 16 MiB materialized limit");
    }
    const std::size_t n     = value.size();
    const std::size_t first = dump_plain_ascii_prefix(value);
    if (first == n) {
        if (counts) ++counts->string_byte_passes;
        out.push_back('"');
        if (n > 0) out.append(value.data(), n);
        out.push_back('"');
        return current_charge + n + 2u;
    }
    const CanonSizes sizes = canon_string_sizes<false>(value, max_bytes - current_charge, counts);
    CanonOut         w(out);
    append_canonical_escaped_slow(w, value, first);
    w.flush();
    return current_charge + sizes.charged;
}

void JsonTree::validate_strict_unique_keys(const json& value, CanonicalJsonWorkCounts* counts) {
    if (const auto* bs = JsonAccess::fast_builder_state(value)) {
        canon_validate_strict_unique_builder_node(bs->root, counts);
        return;
    }
    const JsonMutBox*    box        = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = JsonAccess::resolve_const_full(value, box, imm, all_native);
    if (!v) return;
    if (all_native) {
        canon_validate_strict_unique<true>(*v, counts);
    } else {
        canon_validate_strict_unique<false>(*v, counts);
    }
}

json JsonTree::clone_owned_root(const json& value) {
    if (value.doc_id_ == 0) return json(nullptr);
    const JsonMutBox* b = value.box_raw_.load(std::memory_order_acquire);
    if (!b && value.imm_ && !value.view_node_ && !value.is_subview_) {
        mark_imm_shared(value.imm_.get());
        json out;
        out.imm_    = value.imm_;
        out.doc_id_ = next_doc_id();
        return out;
    }
    if (b && !b->has_raw && b->imm && !value.path_ && !value.view_node_ && !value.is_subview_) {
        const neojson::json* imm_root_ptr =
            b->imm->pair_state
                ? b->imm->pair_state->materialized.load(std::memory_order_acquire)
                : (b->imm->builder_state
                       ? b->imm->builder_state->materialized.load(std::memory_order_acquire)
                       : &b->imm->value);
        if (imm_root_ptr && b->imm_root == imm_root_ptr) {
            mark_imm_shared(b->imm.get());
            json out;
            out.imm_    = b->imm;
            out.doc_id_ = next_doc_id();
            return out;
        }
    }
    const JsonMutBox*    rb         = nullptr;
    const JsonImmDoc*    ri         = nullptr;
    bool                 all_native = false;
    const neojson::json* src        = JsonAccess::resolve_const_full(value, rb, ri, all_native);
    if (!src) return json(nullptr);
    if (rb && rb->has_raw) {
        JsonBuilder builder;
        return std::move(builder).finish(builder.copy(JsonNode(src, rb, all_native)));
    }
    if (is_nonempty_container(*src)) {
        return JsonAccess::make_owned_value(clone_to_native_tree(*src, all_native), true);
    }
    return JsonAccess::make_standalone(copy_leaf_or_empty(*src));
}

// ===========================================================================
// detail::JsonBuilder
// ===========================================================================

namespace {

NEOGRAPH_NOINLINE void* builder_alloc_chunk(JsonBuilderChunk*& chunks_head, std::size_t size,
                                            std::size_t align) {
    const std::size_t hdr_bytes   = sizeof(JsonBuilderChunk) - 1;
    const std::size_t min_total   = chunks_head ? 4096u : 1024u;
    const std::size_t needed      = hdr_bytes + size + align;
    const std::size_t alloc_bytes = std::max<std::size_t>(needed, min_total);
    auto* c = static_cast<JsonBuilderChunk*>(neojson::detail::tcache_alloc(alloc_bytes));
    c->next       = chunks_head;
    c->alloc_size = alloc_bytes;
    c->capacity   = alloc_bytes - hdr_bytes;
    c->used       = size;
    chunks_head   = c;
    return c->data;
}

NEOGRAPH_FORCE_INLINE void* builder_alloc_bytes_fast(JsonBuilderChunk*& chunks_head,
                                                     std::size_t size, std::size_t align) {
    if (size == 0) size = 1;
    const std::size_t mask = align - 1;
    if (chunks_head) {
        const std::size_t off = (chunks_head->used + mask) & ~mask;
        if (off + size <= chunks_head->capacity) {
            chunks_head->used = off + size;
            return chunks_head->data + off;
        }
    }
    return builder_alloc_chunk(chunks_head, size, align);
}

NEOGRAPH_FORCE_INLINE std::string_view builder_copy_string_fast(JsonBuilderChunk*& chunks_head,
                                                                std::string_view text) {
    if (text.empty()) return {};
    char* const dst = static_cast<char*>(builder_alloc_bytes_fast(chunks_head, text.size(), 1));
    std::memcpy(dst, text.data(), text.size());
    return std::string_view(dst, text.size());
}

void builder_obj_put(JsonBuilderChunk*& chunks_head, JsonBuilderNode* object_node,
                     std::string_view key, bool key_already_copied, JsonBuilderNode* value,
                     JsonBuilderNode* fallback_null) {
    if (!object_node || object_node->kind != JsonBuilderNode::Kind::Object) return;
    const std::uint64_t bit = key_bloom_mask(key);
    if ((object_node->obj.seen_bloom & bit) == bit) {
        for (JsonBuilderNode::Member* cur = object_node->obj.head; cur; cur = cur->next) {
            if (cur->name == key) {
                cur->value = value ? value : fallback_null;
                return;
            }
        }
    }
    object_node->obj.seen_bloom |= bit;
    auto* entry = static_cast<JsonBuilderNode::Member*>(
        builder_alloc_bytes_fast(chunks_head, sizeof(JsonBuilderNode::Member), alignof(JsonBuilderNode::Member)));
    entry->name  = key_already_copied ? key : builder_copy_string_fast(chunks_head, key);
    entry->value = value ? value : fallback_null;
    entry->next  = nullptr;
    if (object_node->obj.tail) {
        object_node->obj.tail->next = entry;
    } else {
        object_node->obj.head = entry;
    }
    object_node->obj.tail = entry;
    ++object_node->obj.count;
}

}  // namespace

JsonBuilder::JsonBuilder() = default;

JsonBuilder::~JsonBuilder() {
    release_builder_arena(nodes_head_, borrowed_head_, chunks_head_);
}

void* JsonBuilder::alloc_bytes(std::size_t size, std::size_t align) {
    return builder_alloc_bytes_fast(chunks_head_, size, align);
}

std::string_view JsonBuilder::copy_string(std::string_view text) {
    return builder_copy_string_fast(chunks_head_, text);
}

JsonBuilder::Value JsonBuilder::alloc_leaf() {
    void* mem = builder_alloc_bytes_fast(chunks_head_, sizeof(JsonBuilderNode), alignof(JsonBuilderNode));
    return ::new (mem) JsonBuilderNode();
}

JsonBuilder::Value JsonBuilder::make(std::nullptr_t) {
    return alloc_leaf();
}

JsonBuilder::Value JsonBuilder::make(bool value) {
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::Bool;
    n->b    = value;
    return n;
}

JsonBuilder::Value JsonBuilder::make(int value) {
    return make(static_cast<long long>(value));
}

JsonBuilder::Value JsonBuilder::make(unsigned value) {
    return make(static_cast<unsigned long long>(value));
}

JsonBuilder::Value JsonBuilder::make(long value) {
    return make(static_cast<long long>(value));
}

JsonBuilder::Value JsonBuilder::make(unsigned long value) {
    return make(static_cast<unsigned long long>(value));
}

JsonBuilder::Value JsonBuilder::make(long long value) {
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::Signed;
    n->s    = static_cast<std::int64_t>(value);
    return n;
}

JsonBuilder::Value JsonBuilder::make(unsigned long long value) {
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::Unsigned;
    n->u    = static_cast<std::uint64_t>(value);
    return n;
}

JsonBuilder::Value JsonBuilder::make(double value) {
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::Real;
    n->r    = value;
    return n;
}

JsonBuilder::Value JsonBuilder::make(float value) {
    return make(static_cast<double>(value));
}

JsonBuilder::Value JsonBuilder::make(const char* value) {
    return value ? make(std::string_view(value)) : make(nullptr);
}

JsonBuilder::Value JsonBuilder::make(const std::string& value) {
    return make(std::string_view(value));
}

JsonBuilder::Value JsonBuilder::make(std::string_view value) {
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::String;
    n->sv   = copy_string(value);
    return n;
}

JsonBuilder::Value JsonBuilder::make(const std::vector<std::string>& value) {
    Value arr = array();
    for (const auto& s : value) push(arr, make(s));
    return arr;
}

JsonBuilder::Value JsonBuilder::make(const json& value) {
    if (!value.box_raw_.load(std::memory_order_acquire) && value.imm_) {
        mark_imm_shared(value.imm_.get());
        void* hold_mem = builder_alloc_bytes_fast(chunks_head_, sizeof(BorrowedImmHold), alignof(BorrowedImmHold));
        auto* hold     = ::new (hold_mem) BorrowedImmHold{value.imm_, borrowed_head_};
        borrowed_head_ = hold;
        if (!value.imm_->all_native_containers) all_native_ = false;
        Value n                = alloc_leaf();
        n->kind                = JsonBuilderNode::Kind::BorrowedImm;
        n->borrowed.all_native = value.imm_->all_native_containers;
        n->borrowed.owner_imm  = value.imm_.get();
        n->borrowed.hold       = (!value.view_node_ && !value.is_subview_) ? hold : nullptr;
        if (!value.view_node_ && value.imm_->builder_state) {
            n->borrowed.bnode = value.imm_->builder_state->root;
            n->borrowed.jptr  = nullptr;
        } else {
            const neojson::json* src = value.view_node_
                                           ? static_cast<const neojson::json*>(value.view_node_)
                                           : &imm_doc_root_value(*value.imm_);
            n->borrowed.bnode        = nullptr;
            n->borrowed.jptr         = src;
        }
        return n;
    }
    const JsonMutBox*    b          = nullptr;
    const JsonImmDoc*    imm        = nullptr;
    bool                 all_native = false;
    const neojson::json* v          = JsonAccess::resolve_const_full(value, b, imm, all_native);
    if (!v) return make(nullptr);
    if (b && b->has_raw) return copy(JsonNode(v, b, all_native));
    Value n = alloc_leaf();
    n->kind = JsonBuilderNode::Kind::OwnedJson;
    if (is_nonempty_container(*v)) {
        if (all_native) {
            ::new (&n->owned) neojson::json(clone_to_native_tree(*v, true));
        } else if (is_small_container_tree(*v)) {
            ::new (&n->owned) neojson::json(clone_to_native_tree(*v, false));
        } else {
            ::new (&n->owned) neojson::json(*v);
            all_native_ = false;
        }
    } else {
        ::new (&n->owned) neojson::json(copy_leaf_or_empty(*v));
    }
    n->owned_next = nodes_head_;
    nodes_head_   = n;
    return n;
}

JsonBuilder::Value JsonBuilder::copy(JsonNode root) {
    if (!root.is_valid()) return make(nullptr);
    if (is_tagged_builder_node(root.raw_)) {
        const auto t = unwrap_builder_node(untag_builder_node(root.raw_), root.all_native_);
        if (t.bnode) {
            using K = JsonBuilderNode::Kind;
            switch (t.bnode->kind) {
                case K::Null: return make(nullptr);
                case K::Bool: return make(t.bnode->b);
                case K::Unsigned: return make(static_cast<unsigned long long>(t.bnode->u));
                case K::Signed: return make(static_cast<long long>(t.bnode->s));
                case K::Real: return make(t.bnode->r);
                case K::String: return make(t.bnode->sv);
                case K::Array:
                case K::Object: break;
                default: return make(nullptr);
            }
        } else if (t.jptr) {
            const neojson::json* v = t.jptr;
            Value                n = alloc_leaf();
            n->kind                = JsonBuilderNode::Kind::OwnedJson;
            if (is_nonempty_container(*v)) {
                if (t.all_native) {
                    ::new (&n->owned) neojson::json(clone_to_native_tree(*v, true));
                } else if (is_small_container_tree(*v)) {
                    ::new (&n->owned) neojson::json(clone_to_native_tree(*v, false));
                } else {
                    ::new (&n->owned) neojson::json(*v);
                    all_native_ = false;
                }
            } else {
                ::new (&n->owned) neojson::json(copy_leaf_or_empty(*v));
            }
            n->owned_next = nodes_head_;
            nodes_head_   = n;
            return n;
        } else {
            return make(nullptr);
        }
    } else if (!root.box_ || !root.box_->has_raw) {
        const auto* v = static_cast<const neojson::json*>(root.raw_);
        Value       n = alloc_leaf();
        n->kind       = JsonBuilderNode::Kind::OwnedJson;
        if (is_nonempty_container(*v)) {
            if (root.all_native_) {
                ::new (&n->owned) neojson::json(clone_to_native_tree(*v, true));
            } else if (is_small_container_tree(*v)) {
                ::new (&n->owned) neojson::json(clone_to_native_tree(*v, false));
            } else {
                ::new (&n->owned) neojson::json(*v);
                all_native_ = false;
            }
        } else {
            ::new (&n->owned) neojson::json(copy_leaf_or_empty(*v));
        }
        n->owned_next = nodes_head_;
        nodes_head_   = n;
        return n;
    }
    const auto copy_scalar_or_raw = [this](JsonNode v) -> Value {
        switch (v.kind()) {
            case JsonNode::Kind::Null: return make(nullptr);
            case JsonNode::Kind::Bool: return make(v.as_bool());
            case JsonNode::Kind::Unsigned: return make(static_cast<unsigned long long>(v.as_unsigned()));
            case JsonNode::Kind::Signed: return make(static_cast<long long>(v.as_signed()));
            case JsonNode::Kind::Real: return make(v.as_real());
            case JsonNode::Kind::String: return make(v.as_string());
            case JsonNode::Kind::RawText: {
                has_raw_ = true;
                Value n  = alloc_leaf();
                n->kind  = JsonBuilderNode::Kind::RawText;
                n->sv    = copy_string(v.as_raw());
                return n;
            }
            default: return make(nullptr);
        }
    };
    if (!root.is_container()) return copy_scalar_or_raw(root);

    struct CopyFrame {
        Value node      = nullptr;
        bool  is_object = false;
        union {
            JsonNode::ArrayCursor  arr;
            JsonNode::ObjectCursor obj;
        };
        CopyFrame() noexcept : arr() {}
    };
    const auto init_frame = [&](JsonNode ctn, Value node) {
        CopyFrame f;
        f.node = node;
        if (ctn.kind() == JsonNode::Kind::Array) {
            f.is_object = false;
            f.arr       = JsonNode::ArrayCursor(ctn);
        } else {
            f.is_object = true;
            f.obj       = JsonNode::ObjectCursor(ctn);
        }
        return f;
    };

    const Value            result = (root.kind() == JsonNode::Kind::Array) ? array() : object();
    std::vector<CopyFrame> stack;
    stack.push_back(init_frame(root, result));
    while (!stack.empty()) {
        CopyFrame& top = stack.back();
        if (top.is_object) {
            std::string_view k;
            JsonNode         child;
            if (!top.obj.next(k, child)) {
                stack.pop_back();
                continue;
            }
            if (!child.is_container()) {
                add(top.node, k, copy_scalar_or_raw(child));
                continue;
            }
            const Value ctn_node = (child.kind() == JsonNode::Kind::Array) ? array() : object();
            add(top.node, k, ctn_node);
            stack.push_back(init_frame(child, ctn_node));
        } else {
            const JsonNode child = top.arr.next();
            if (!child.is_valid()) {
                stack.pop_back();
                continue;
            }
            if (!child.is_container()) {
                push(top.node, copy_scalar_or_raw(child));
                continue;
            }
            const Value ctn_node = (child.kind() == JsonNode::Kind::Array) ? array() : object();
            push(top.node, ctn_node);
            stack.push_back(init_frame(child, ctn_node));
        }
    }
    return result;
}

JsonBuilder::Value JsonBuilder::object(std::initializer_list<Member> members) {
    Value n           = alloc_leaf();
    n->kind           = JsonBuilderNode::Kind::Object;
    n->obj.head       = nullptr;
    n->obj.tail       = nullptr;
    n->obj.count      = 0;
    n->obj.seen_bloom = 0;
    for (const auto& m : members) add(n, m.first, m.second);
    return n;
}

JsonBuilder::Value JsonBuilder::array(std::initializer_list<Value> items) {
    Value n      = alloc_leaf();
    n->kind      = JsonBuilderNode::Kind::Array;
    n->arr.head  = nullptr;
    n->arr.tail  = nullptr;
    n->arr.count = 0;
    for (Value item : items) push(n, item);
    return n;
}

void JsonBuilder::push(Value array_node, Value item) {
    if (!array_node || array_node->kind != JsonBuilderNode::Kind::Array) return;
    auto* entry = static_cast<JsonBuilderNode::Item*>(
        builder_alloc_bytes_fast(chunks_head_, sizeof(JsonBuilderNode::Item), alignof(JsonBuilderNode::Item)));
    entry->value = item ? item : make(nullptr);
    entry->next  = nullptr;
    if (array_node->arr.tail) {
        array_node->arr.tail->next = entry;
    } else {
        array_node->arr.head = entry;
    }
    array_node->arr.tail = entry;
    ++array_node->arr.count;
}

void JsonBuilder::add(Value object_node, Value name, Value value) {
    if (!object_node || object_node->kind != JsonBuilderNode::Kind::Object || !name ||
        name->kind != JsonBuilderNode::Kind::String) {
        return;
    }
    builder_obj_put(chunks_head_, object_node, name->sv, true, value, value ? nullptr : make(nullptr));
}

void JsonBuilder::add(Value object_node, std::string_view name, Value value) {
    if (!object_node || object_node->kind != JsonBuilderNode::Kind::Object) return;
    builder_obj_put(chunks_head_, object_node, name, false, value, value ? nullptr : make(nullptr));
}

void JsonBuilder::set(Value object_node, std::string_view key, Value value) {
    if (!object_node || object_node->kind != JsonBuilderNode::Kind::Object) return;
    builder_obj_put(chunks_head_, object_node, key, false, value, value ? nullptr : make(nullptr));
}

json JsonBuilder::finish(Value root) && {
    if (!root) return json();
    if (!has_raw_ &&
        ((root->kind == JsonBuilderNode::Kind::Object && root->obj.count > 0) ||
         (root->kind == JsonBuilderNode::Kind::Array && root->arr.count > 0))) {
        json out;
        out.imm_ = make_imm_builder(root, nodes_head_, borrowed_head_, chunks_head_, all_native_);
        out.doc_id_    = next_doc_id();
        nodes_head_    = nullptr;
        borrowed_head_ = nullptr;
        chunks_head_   = nullptr;
        return out;
    }
    if (!has_raw_) {
        return JsonAccess::make_owned_value(materialize_builder_node(root, nullptr), all_native_);
    }
    auto box                  = make_json_box();
    box->root                 = materialize_builder_node(root, box.get());
    box->all_native_containers = all_native_;
    json out;
    JsonAccess::set_box_exclusive(out, std::move(box));
    out.doc_id_ = next_doc_id();
    return out;
}

}  // namespace detail

}  // namespace neograph

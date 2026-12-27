/**
 * @file neograph/wasm_guest.h
 * @brief Freestanding zero-WASI C/C++ SDK for NeoGraph WASM nodes and conditions.
 *
 * Designed for clang `--target=wasm32 -nostdlib` modules running under NeoGraph's
 * embedded WAMR sandbox (`core.wasm_node` / `core.wasm_condition`) and the
 * `neograph_host` import bridge.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEOGRAPH_WASM_GUEST_ABI_V1 1

#define NEOGRAPH_WASM_HOST_OK                 0
#define NEOGRAPH_WASM_HOST_ERR_INVALID_ARG   (-1)
#define NEOGRAPH_WASM_HOST_ERR_NOT_FOUND     (-2)
#define NEOGRAPH_WASM_HOST_ERR_ACCESS_DENIED (-3)
#define NEOGRAPH_WASM_HOST_ERR_BUF_TOO_SMALL (-4)
#define NEOGRAPH_WASM_HOST_ERR_LIMIT_EXCEEDED (-5)
#define NEOGRAPH_WASM_HOST_ERR_OP_FAILED     (-6)

#if defined(__wasm__)
#define NEOGRAPH_WASM_EXPORT(name) __attribute__((export_name(#name)))
#define NEOGRAPH_WASM_IMPORT(mod, name) \
    __attribute__((import_module(#mod), import_name(#name)))
#else
#define NEOGRAPH_WASM_EXPORT(name)
#define NEOGRAPH_WASM_IMPORT(mod, name)
#endif

NEOGRAPH_WASM_IMPORT(neograph_host, artifact_info)
int32_t neograph_host_artifact_info(int64_t handle_id, int32_t out_ptr, int32_t out_cap);

NEOGRAPH_WASM_IMPORT(neograph_host, artifact_read_slice)
int32_t neograph_host_artifact_read_slice(
    int64_t handle_id, int64_t offset, int32_t out_ptr, int32_t out_cap);

NEOGRAPH_WASM_IMPORT(neograph_host, artifact_release)
int32_t neograph_host_artifact_release(int64_t handle_id);

NEOGRAPH_WASM_IMPORT(neograph_host, invoke_op)
int32_t neograph_host_invoke_op(int32_t cap_ptr,
                                int32_t cap_len,
                                int32_t op_ptr,
                                int32_t op_len,
                                int32_t args_ptr,
                                int32_t args_len,
                                int32_t out_ptr,
                                int32_t out_cap);

static inline int32_t ng_host_ptr_i32(const void* ptr) {
    return (int32_t)(uintptr_t)ptr;
}

static inline int64_t ng_pack_result(const void* ptr, uint32_t len) {
    const uint64_t addr = (uint64_t)(uint32_t)(uintptr_t)ptr;
    return (int64_t)((addr << 32u) | (uint64_t)len);
}

static inline size_t ng_strlen(const char* s) {
    if (!s) return 0;
    size_t n = 0;
    while (s[n] != '\0') ++n;
    return n;
}

static inline void ng_memcpy(void* dst, const void* src, size_t n) {
    uint8_t*       d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static inline void ng_memset(void* dst, int v, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) d[i] = (uint8_t)v;
}

static inline int ng_memcmp(const void* a, const void* b, size_t n) {
    const uint8_t* pa = (const uint8_t*)a;
    const uint8_t* pb = (const uint8_t*)b;
    for (size_t i = 0; i < n; ++i) {
        if (pa[i] != pb[i]) return pa[i] < pb[i] ? -1 : 1;
    }
    return 0;
}

static inline int32_t ng_artifact_info(uint64_t handle_id, char* out_buf, int32_t out_cap) {
    return neograph_host_artifact_info((int64_t)handle_id, ng_host_ptr_i32(out_buf), out_cap);
}

static inline int32_t ng_artifact_read_slice(
    uint64_t handle_id, uint64_t offset, uint8_t* out_buf, int32_t out_cap) {
    return neograph_host_artifact_read_slice(
        (int64_t)handle_id, (int64_t)offset, ng_host_ptr_i32(out_buf), out_cap);
}

static inline int32_t ng_artifact_release(uint64_t handle_id) {
    return neograph_host_artifact_release((int64_t)handle_id);
}

static inline int32_t ng_invoke_op_n(const char* cap,
                                      size_t      cap_len,
                                      const char* op,
                                      size_t      op_len,
                                      const char* args_json,
                                      size_t      args_len,
                                      char*       out_buf,
                                      int32_t     out_cap) {
    return neograph_host_invoke_op(ng_host_ptr_i32(cap), (int32_t)cap_len,
                                   ng_host_ptr_i32(op), (int32_t)op_len,
                                   ng_host_ptr_i32(args_json), (int32_t)args_len,
                                   ng_host_ptr_i32(out_buf), out_cap);
}

static inline int32_t ng_invoke_op(const char* cap,
                                   const char* op,
                                   const char* args_json,
                                   char*       out_buf,
                                   int32_t     out_cap) {
    return ng_invoke_op_n(cap, ng_strlen(cap), op, ng_strlen(op),
                          args_json, ng_strlen(args_json), out_buf, out_cap);
}

/* Minimal bounds-checked JSON writer for freestanding WASM outputs. */
typedef struct ng_buf {
    char*  data;
    size_t len;
    size_t cap;
    int    overflow;
} ng_buf;

static inline void ng_buf_init(ng_buf* b, char* storage, size_t cap) {
    b->data     = storage;
    b->len      = 0;
    b->cap      = cap;
    b->overflow = 0;
}

static inline void ng_buf_append_bytes(ng_buf* b, const char* s, size_t n) {
    if (!b || b->overflow) return;
    if (n > b->cap || b->len > b->cap - n) {
        b->overflow = 1;
        return;
    }
    ng_memcpy(b->data + b->len, s, n);
    b->len += n;
}

static inline void ng_buf_append_cstr(ng_buf* b, const char* s) {
    ng_buf_append_bytes(b, s, ng_strlen(s));
}

static inline void ng_buf_append_char(ng_buf* b, char c) {
    ng_buf_append_bytes(b, &c, 1);
}

static inline void ng_buf_append_u64(ng_buf* b, uint64_t v) {
    char   tmp[24];
    size_t idx = sizeof(tmp);
    do {
        --idx;
        tmp[idx] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u);
    ng_buf_append_bytes(b, tmp + idx, sizeof(tmp) - idx);
}

static inline void ng_buf_append_i64(ng_buf* b, int64_t v) {
    if (v < 0) {
        ng_buf_append_char(b, '-');
        uint64_t uv = (uint64_t)(-(v + 1)) + 1u;
        ng_buf_append_u64(b, uv);
    } else {
        ng_buf_append_u64(b, (uint64_t)v);
    }
}

static inline int ng_is_json_ws_(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static inline int ng_is_json_delim_(char c) {
    return c == ',' || c == '}' || c == ']' || ng_is_json_ws_(c);
}

/* Locate JSON value offset after `"key":` outside escaped string literals. */
static inline int ng_find_json_value_start_(
    const char* json_str, size_t json_len, const char* key, size_t* out_val_pos) {
    if (!json_str || !key || !out_val_pos) return 0;
    const size_t klen = ng_strlen(key);
    if (klen == 0u || json_len < klen + 3u) return 0;

    size_t i = 0u;
    while (i < json_len) {
        if (json_str[i] != '"') {
            ++i;
            continue;
        }
        const size_t str_start = i + 1u;
        size_t       p         = str_start;
        int          has_esc   = 0;
        while (p < json_len) {
            if (json_str[p] == '\\') {
                has_esc = 1;
                p += 2u;
                continue;
            }
            if (json_str[p] == '"') break;
            ++p;
        }
        if (p >= json_len) return 0;
        const size_t str_len = p - str_start;
        size_t       after   = p + 1u;
        i                    = after;

        if (has_esc || str_len != klen) continue;
        if (ng_memcmp(json_str + str_start, key, klen) != 0) continue;

        while (after < json_len && ng_is_json_ws_(json_str[after])) ++after;
        if (after >= json_len || json_str[after] != ':') continue;
        ++after;
        while (after < json_len && ng_is_json_ws_(json_str[after])) ++after;
        if (after >= json_len) continue;
        *out_val_pos = after;
        return 1;
    }
    return 0;
}

/* Extract unsigned integer field `"<key>": <digits>` from canonical JSON. */
static inline int ng_find_json_u64(
    const char* json_str, size_t json_len, const char* key, uint64_t* out_val) {
    if (!out_val) return 0;
    size_t j = 0u;
    if (!ng_find_json_value_start_(json_str, json_len, key, &j)) return 0;
    if (j >= json_len || json_str[j] < '0' || json_str[j] > '9') return 0;
    uint64_t val = 0u;
    while (j < json_len && json_str[j] >= '0' && json_str[j] <= '9') {
        const uint64_t d = (uint64_t)(json_str[j] - '0');
        if (val > (UINT64_MAX - d) / 10u) return 0;
        val = val * 10u + d;
        ++j;
    }
    if (j < json_len && !ng_is_json_delim_(json_str[j])) return 0;
    *out_val = val;
    return 1;
}

/* Extract boolean field `"<key>": true|false` from canonical JSON. */
static inline int ng_find_json_bool(
    const char* json_str, size_t json_len, const char* key, int* out_val) {
    if (!out_val) return 0;
    size_t j = 0u;
    if (!ng_find_json_value_start_(json_str, json_len, key, &j)) return 0;
    if (j + 4u <= json_len && ng_memcmp(json_str + j, "true", 4u) == 0 &&
        (j + 4u == json_len || ng_is_json_delim_(json_str[j + 4u]))) {
        *out_val = 1;
        return 1;
    }
    if (j + 5u <= json_len && ng_memcmp(json_str + j, "false", 5u) == 0 &&
        (j + 5u == json_len || ng_is_json_delim_(json_str[j + 5u]))) {
        *out_val = 0;
        return 1;
    }
    return 0;
}

/* Check substring occurrence in non-null-terminated byte slice. */
static inline int ng_contains_ascii(
    const char* hay, size_t hay_len, const char* needle) {
    const size_t nlen = ng_strlen(needle);
    if (nlen == 0) return 1;
    if (!hay || hay_len < nlen) return 0;
    for (size_t i = 0; i + nlen <= hay_len; ++i) {
        if (ng_memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

/**
 * Defines a non-zero bump allocator exporting `alloc(i32) -> i32`.
 * Skips offset 0 of the aligned static pool so returned pointers are always non-zero.
 */
#define NEOGRAPH_WASM_DEFINE_BUMP_ALLOCATOR(pool_bytes)                                  \
    enum {                                                                               \
        ng_wasm_pool_bytes_ = (size_t)(pool_bytes) < 64u ? 64u : (size_t)(pool_bytes)    \
    };                                                                                   \
    static uint8_t ng_wasm_heap_pool_[ng_wasm_pool_bytes_] __attribute__((aligned(8)));  \
    static size_t  ng_wasm_heap_pos_ = 8u;                                               \
                                                                                         \
    NEOGRAPH_WASM_EXPORT(alloc)                                                          \
    int32_t alloc(int32_t size) {                                                        \
        if (size < 0) return 0;                                                          \
        const size_t req = (size_t)size;                                                 \
        if (req > (size_t)SIZE_MAX - 7u) return 0;                                       \
        const size_t aligned = req == 0u ? 8u : ((req + 7u) & ~(size_t)7u);              \
        const size_t cap     = sizeof(ng_wasm_heap_pool_);                               \
        if (aligned > cap || ng_wasm_heap_pos_ > cap - aligned) {                        \
            return 0;                                                                    \
        }                                                                                \
        uint8_t* out = &ng_wasm_heap_pool_[ng_wasm_heap_pos_];                           \
        ng_wasm_heap_pos_ += aligned;                                                    \
        return ng_host_ptr_i32(out);                                                     \
    }                                                                                    \
                                                                                         \
    static inline void* ng_alloc(size_t size) {                                          \
        if (size > (size_t)INT32_MAX) return NULL;                                       \
        int32_t p = alloc((int32_t)size);                                                \
        return p == 0 ? NULL : (void*)(uintptr_t)(uint32_t)p;                            \
    }

#ifdef __cplusplus
}
#endif

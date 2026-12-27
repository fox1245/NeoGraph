/**
 * @file plugin_abi.h
 * @brief Stable C v1 dynamic plugin ABI for custom NeoGraph nodes, tools, and Program controls.
 *
 * This header is strictly C99/C11- and C++-compatible and uses 64-bit natural-aligned C layouts
 * only. A dynamic library (.so / .dylib / .dll) built from C, C++, Rust, Zig, or any C-ABI
 * language exports the single entry function named by @ref NEOGRAPH_PLUGIN_ENTRY_SYMBOL.
 *
 * Ownership and lifetime rules:
 *   - No C++ exception or foreign panic may cross any C ABI boundary.
 *   - Every versioned struct carries `abi_version` and `struct_size`. A host rejects structs
 *     whose size is smaller than the minimum v1 prefix it reads and ignores trailing fields
 *     beyond v1 so future minor additions remain binary-compatible.
 *   - Borrowed byte spans (`neograph_plugin_byte_span_v1`) are valid only for the duration of
 *     the synchronous callback receiving them; plugins must copy any data needed beyond return.
 *   - Owned byte buffers (`neograph_plugin_owned_bytes_v1`) returned by a plugin are copied by
 *     NeoGraph before calling `release(release_userdata, data, size)` at most once. Empty buffers
 *     must be `{NULL, 0, NULL, NULL}`; a zero-size buffer with non-null fields is malformed.
 *   - Node instances are shared across concurrent graph runs on the compiled GraphEngine. Plugin
 *     implementations must be stateless or internally synchronized.
 *   - NeoGraph retains a handle lease on the loaded shared library across every live node
 *     factory, node instance, tool, in-flight worker call, and Program binding, and calls
 *     `plugin_destroy` and OS unload only after all leases quiesce.
 *
 * Node response JSON contract (`out_response_json`):
 *   May be null/empty (no writes) or a JSON object containing any subset of:
 *     - `"writes"`: array of `{"channel": "<name>", "value": <json>, "mode": "reduce"|"overwrite"}`
 *       (`"mode"` is optional and defaults to `"reduce"`).
 *     - `"command"`: `{"goto": "<node_name>", "updates": [...]}` (`"updates"` optional array).
 *     - `"sends"`: array of `{"target": "<node_name>", "input": <json>}`.
 *
 * Special status payloads (`out_error_utf8`):
 *   - `NEOGRAPH_PLUGIN_ERR_INTERRUPT`: JSON `{"reason": "...", "value": <json>}` or plain UTF-8
 *     reason text (translated into `neograph::graph::NodeInterrupt` for checkpoint/resume).
 *   - `NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE`: JSON `{"code": "app.domain_error", "public_message":
 *     "...", "retryable": false}` (`public_message` and `retryable` optional).
 *
 * Tool result contract (`out_result_utf8`):
 *   - Any valid UTF-8 text fed back to the model as the tool result (defaults to `""` if empty).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <neograph/program/native_abi.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NEOGRAPH_PLUGIN_ABI_V1 UINT32_C(1)
#define NEOGRAPH_PLUGIN_ENTRY_SYMBOL "neograph_plugin_entry_v1"

#if defined(_WIN32) || defined(__CYGWIN__)
#define NEOGRAPH_PLUGIN_EXPORT __declspec(dllexport)
#elif (defined(__GNUC__) && __GNUC__ >= 4) || defined(__clang__)
#define NEOGRAPH_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define NEOGRAPH_PLUGIN_EXPORT
#endif

#define NEOGRAPH_PLUGIN_OK INT32_C(0)
#define NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT INT32_C(1)
#define NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI INT32_C(2)
#define NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED INT32_C(3)
#define NEOGRAPH_PLUGIN_ERR_CANCELLED INT32_C(4)
#define NEOGRAPH_PLUGIN_ERR_INTERRUPT INT32_C(5)
#define NEOGRAPH_PLUGIN_ERR_OUTPUT_TOO_LARGE INT32_C(6)
#define NEOGRAPH_PLUGIN_ERR_AUTHOR_FAILURE INT32_C(7)
#define NEOGRAPH_PLUGIN_ERR_NOT_FOUND INT32_C(8)
#define NEOGRAPH_PLUGIN_ERR_LIMIT_EXCEEDED INT32_C(9)

#define NEOGRAPH_PLUGIN_NODE_FLAG_NONE UINT32_C(0)
#define NEOGRAPH_PLUGIN_NODE_FLAG_INLINE UINT32_C(1)

#define NEOGRAPH_PLUGIN_ARTIFACT_KIND_BUFFER UINT32_C(1)
#define NEOGRAPH_PLUGIN_ARTIFACT_KIND_IMAGE UINT32_C(2)
#define NEOGRAPH_PLUGIN_ARTIFACT_KIND_TENSOR UINT32_C(3)

#define NEOGRAPH_PLUGIN_ARTIFACT_FLAG_NONE UINT32_C(0)
#define NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ UINT32_C(1)
#define NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY UINT32_C(2)

/** Borrowed, non-owning byte view. `data` may be null only when `size` is zero. */
typedef struct neograph_plugin_byte_span_v1 {
    const uint8_t* data;
    size_t         size;
} neograph_plugin_byte_span_v1;

/**
 * Releases one plugin-allocated byte buffer after NeoGraph copies its bytes.
 * Must run in the same allocator domain as the plugin and must never throw.
 */
typedef void (*neograph_plugin_release_v1)(void*          userdata,
                                           const uint8_t* data,
                                           size_t         size);

/**
 * Plugin-owned UTF-8 / JSON output buffer. An empty payload must be zeroed
 * (`{NULL, 0, NULL, NULL}`); a non-empty payload must supply both `data` and `release`.
 */
typedef struct neograph_plugin_owned_bytes_v1 {
    const uint8_t*               data;
    size_t                       size;
    void*                        release_userdata;
    neograph_plugin_release_v1   release;
} neograph_plugin_owned_bytes_v1;

/**
 * Borrowed cooperative cancellation view valid for the duration of one synchronous
 * node `run` or tool `execute` call. Plugins must not retain or poll after returning.
 */
typedef struct neograph_plugin_cancellation_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    void*    userdata;
    int32_t (*is_cancel_requested)(void* userdata);
} neograph_plugin_cancellation_v1;

/** Immutable per-invocation node input passed to `neograph_plugin_node_run_v1`. */
typedef struct neograph_plugin_node_request_v1 {
    uint32_t                               abi_version;
    uint32_t                               struct_size;
    neograph_plugin_byte_span_v1           node_name_utf8;
    neograph_plugin_byte_span_v1           state_json;
    neograph_plugin_byte_span_v1           context_json;
    const neograph_plugin_cancellation_v1* cancellation;
} neograph_plugin_node_request_v1;

/** Instantiates a graph node instance for the compiled GraphEngine. */
typedef int32_t (*neograph_plugin_node_create_v1)(
    void*                           factory_userdata,
    neograph_plugin_byte_span_v1    node_name_utf8,
    neograph_plugin_byte_span_v1    config_json,
    void**                          out_instance_userdata,
    neograph_plugin_owned_bytes_v1* out_error_utf8);

/** Executes one node dispatch synchronously; may run concurrently across invocations. */
typedef int32_t (*neograph_plugin_node_run_v1)(
    void*                                  instance_userdata,
    const neograph_plugin_node_request_v1* request,
    neograph_plugin_owned_bytes_v1*        out_response_json,
    neograph_plugin_owned_bytes_v1*        out_error_utf8);

/** Destroys a node instance after the owning GraphEngine finishes teardown. */
typedef void (*neograph_plugin_node_destroy_v1)(void* instance_userdata);

/** Descriptor for one custom graph node type exported by the plugin. */
typedef struct neograph_plugin_node_descriptor_v1 {
    uint32_t                        abi_version;
    uint32_t                        struct_size;
    neograph_plugin_byte_span_v1    type_name_utf8;
    neograph_plugin_byte_span_v1    config_schema_json;
    neograph_plugin_byte_span_v1    effects_json;
    uint32_t                        flags;
    uint32_t                        reserved;
    void*                           factory_userdata;
    neograph_plugin_node_create_v1  create;
    neograph_plugin_node_run_v1     run;
    neograph_plugin_node_destroy_v1 destroy;
} neograph_plugin_node_descriptor_v1;

/** Immutable per-call input passed to `neograph_plugin_tool_execute_v1`. */
typedef struct neograph_plugin_tool_request_v1 {
    uint32_t                               abi_version;
    uint32_t                               struct_size;
    neograph_plugin_byte_span_v1           arguments_json;
    const neograph_plugin_cancellation_v1* cancellation;
} neograph_plugin_tool_request_v1;

/** Executes one tool call synchronously; may run concurrently on worker threads. */
typedef int32_t (*neograph_plugin_tool_execute_v1)(
    void*                                  userdata,
    const neograph_plugin_tool_request_v1* request,
    neograph_plugin_owned_bytes_v1*        out_result_utf8,
    neograph_plugin_owned_bytes_v1*        out_error_utf8);

/** Optional destructor for tool `userdata` invoked once during plugin module teardown. */
typedef void (*neograph_plugin_tool_destroy_v1)(void* userdata);

/** Descriptor for one callable tool exported by the plugin. */
typedef struct neograph_plugin_tool_descriptor_v1 {
    uint32_t                        abi_version;
    uint32_t                        struct_size;
    neograph_plugin_byte_span_v1    name_utf8;
    neograph_plugin_byte_span_v1    description_utf8;
    neograph_plugin_byte_span_v1    parameters_schema_json;
    uint8_t                         strict;
    uint8_t                         reserved_bytes[3];
    uint32_t                        flags;
    void*                           userdata;
    neograph_plugin_tool_execute_v1 execute;
    neograph_plugin_tool_destroy_v1 destroy;
} neograph_plugin_tool_descriptor_v1;

/** Materializes a Program C v1 native binding (`neograph/program/native_abi.h`). */
typedef int32_t (*neograph_plugin_program_control_create_v1)(
    void*                                userdata,
    neograph_program_native_binding_v1*  out_binding,
    neograph_plugin_owned_bytes_v1*      out_error_utf8);

/** Descriptor for one Program native control binding exported by the plugin. */
typedef struct neograph_plugin_program_control_descriptor_v1 {
    uint32_t                                   abi_version;
    uint32_t                                   struct_size;
    neograph_plugin_byte_span_v1               name_utf8;
    void*                                      userdata;
    neograph_plugin_program_control_create_v1  create_binding;
} neograph_plugin_program_control_descriptor_v1;

/** Borrowed view of an existing host/device artifact in the active run arena. */
typedef struct neograph_plugin_artifact_view_v1 {
    uint32_t                     abi_version;
    uint32_t                     struct_size;
    uint64_t                     handle_id;
    uint32_t                     kind;
    uint32_t                     flags;
    neograph_plugin_byte_span_v1 media_type_utf8;
    neograph_plugin_byte_span_v1 metadata_json;
    const void*                  data;
    size_t                       byte_length;
    const void*                  opaque_handle;
} neograph_plugin_artifact_view_v1;

/** Releases one adopted artifact buffer or opaque device handle when the arena drops it. */
typedef void (*neograph_plugin_artifact_release_v1)(void*       release_userdata,
                                                    const void* data_or_handle,
                                                    size_t      byte_length);

/** Plugin-allocated host buffer or opaque device handle handed to `adopt_artifact` for zero-copy adoption. */
typedef struct neograph_plugin_owned_artifact_v1 {
    uint32_t                            abi_version;
    uint32_t                            struct_size;
    uint32_t                            kind;
    uint32_t                            flags;
    neograph_plugin_byte_span_v1        media_type_utf8;
    neograph_plugin_byte_span_v1        metadata_json;
    const void*                         data;
    size_t                              byte_length;
    const void*                         opaque_handle;
    void*                               release_userdata;
    neograph_plugin_artifact_release_v1 release;
} neograph_plugin_owned_artifact_v1;

/** Borrowed host callback table allowing a native WASM host pack to resolve/adopt zero-copy handles. */
typedef struct neograph_plugin_wasm_host_arena_v1 {
    uint32_t abi_version;
    uint32_t struct_size;
    void*    userdata;
    int32_t (*resolve_artifact)(void*                             userdata,
                                uint64_t                          handle_id,
                                neograph_plugin_artifact_view_v1* out_view);
    int32_t (*adopt_artifact)(void*                                    userdata,
                              const neograph_plugin_owned_artifact_v1* artifact,
                              uint64_t*                                out_handle_id);
} neograph_plugin_wasm_host_arena_v1;

/** Immutable per-call request passed into `neograph_plugin_wasm_host_op_invoke_v1`. */
typedef struct neograph_plugin_wasm_host_op_request_v1 {
    uint32_t                                     abi_version;
    uint32_t                                     struct_size;
    neograph_plugin_byte_span_v1                 op_name_utf8;
    neograph_plugin_byte_span_v1                 args_json;
    const neograph_plugin_wasm_host_arena_v1*    arena;
    const neograph_plugin_cancellation_v1*       cancellation;
} neograph_plugin_wasm_host_op_request_v1;

/** Invokes one capability-gated native operation on behalf of a WASM node/condition. */
typedef int32_t (*neograph_plugin_wasm_host_op_invoke_v1)(
    void*                                           userdata,
    const neograph_plugin_wasm_host_op_request_v1*  request,
    neograph_plugin_owned_bytes_v1*                 out_result_json,
    neograph_plugin_owned_bytes_v1*                 out_error_utf8);

/** Optional destructor for WASM host capability pack `userdata` called before `plugin_destroy`. */
typedef void (*neograph_plugin_wasm_host_pack_destroy_v1)(void* userdata);

/** Descriptor for one capability-gated WASM Host Import pack exported by a NativePlugin. */
typedef struct neograph_plugin_wasm_host_pack_descriptor_v1 {
    uint32_t                                  abi_version;
    uint32_t                                  struct_size;
    neograph_plugin_byte_span_v1              pack_name_utf8;
    neograph_plugin_byte_span_v1              capability_name_utf8;
    uint32_t                                  flags;
    uint32_t                                  reserved;
    void*                                     userdata;
    neograph_plugin_wasm_host_op_invoke_v1    invoke_op;
    neograph_plugin_wasm_host_pack_destroy_v1 destroy;
} neograph_plugin_wasm_host_pack_descriptor_v1;

/**
 * Optional, separately queried extension. Keep the caller-allocated entry_v1
 * descriptor exactly the size understood by pre-0.18.1 hosts. Resource spans
 * are borrowed until plugin_destroy, never freed by the host. Empty = {NULL,0}.
 * A successful query transfers pack cleanup responsibility to the host.
 */
#define NEOGRAPH_PLUGIN_RESOURCES_SYMBOL "neograph_plugin_query_resources_v1"
typedef struct neograph_plugin_resources_v1 {
    uint32_t                                           abi_version;
    uint32_t                                           struct_size;
    neograph_plugin_byte_span_v1                       manifest_json;
    neograph_plugin_byte_span_v1                       skill_markdown;
    neograph_plugin_byte_span_v1                       wasm_module;
    const neograph_plugin_wasm_host_pack_descriptor_v1* wasm_host_packs;
    size_t                                             wasm_host_pack_count;
} neograph_plugin_resources_v1;

typedef int32_t (*neograph_plugin_resources_fn_v1)(
    uint32_t abi_version, void* plugin_userdata, neograph_plugin_resources_v1* out_resources);

/** Optional module destructor called after all node instances, tools, and Program bindings end. */
typedef void (*neograph_plugin_destroy_v1)(void* plugin_userdata);

/** Root plugin manifest populated by `neograph_plugin_entry_v1`. */
typedef struct neograph_plugin_descriptor_v1 {
    uint32_t                                            abi_version;
    uint32_t                                            struct_size;
    neograph_plugin_byte_span_v1                        plugin_name_utf8;
    neograph_plugin_byte_span_v1                        plugin_version_utf8;
    void*                                               plugin_userdata;
    neograph_plugin_destroy_v1                          plugin_destroy;
    const neograph_plugin_node_descriptor_v1*           nodes;
    size_t                                              node_count;
    const neograph_plugin_tool_descriptor_v1*           tools;
    size_t                                              tool_count;
    const neograph_plugin_program_control_descriptor_v1* program_controls;
    size_t                                              program_control_count;
} neograph_plugin_descriptor_v1;

/** Required exported entry point symbol (`NEOGRAPH_PLUGIN_EXPORT`). */
typedef int32_t (*neograph_plugin_entry_fn_v1)(
    uint32_t                        abi_version,
    neograph_plugin_descriptor_v1*  out_descriptor,
    neograph_plugin_owned_bytes_v1* out_error_utf8);

#ifdef __cplusplus
}  // extern "C"
#endif

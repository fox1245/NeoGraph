#include <neograph/plugin_abi.h>

#include <stddef.h>

#if !defined(__wasm32__) && !defined(__EMSCRIPTEN__) && !defined(__wasi__)
typedef char plugin_cancellation_layout_must_be_complete
    [offsetof(neograph_plugin_cancellation_v1, is_cancel_requested) +
                 sizeof(int32_t (*)(void*)) ==
             sizeof(neograph_plugin_cancellation_v1)
         ? 1
         : -1];

typedef char plugin_node_request_layout_must_be_complete
    [offsetof(neograph_plugin_node_request_v1, cancellation) +
                 sizeof(const neograph_plugin_cancellation_v1*) ==
             sizeof(neograph_plugin_node_request_v1)
         ? 1
         : -1];

typedef char plugin_node_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_node_descriptor_v1, destroy) +
                 sizeof(neograph_plugin_node_destroy_v1) ==
             sizeof(neograph_plugin_node_descriptor_v1)
         ? 1
         : -1];

typedef char plugin_tool_request_layout_must_be_complete
    [offsetof(neograph_plugin_tool_request_v1, cancellation) +
                 sizeof(const neograph_plugin_cancellation_v1*) ==
             sizeof(neograph_plugin_tool_request_v1)
         ? 1
         : -1];

typedef char plugin_tool_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_tool_descriptor_v1, destroy) +
                 sizeof(neograph_plugin_tool_destroy_v1) ==
             sizeof(neograph_plugin_tool_descriptor_v1)
         ? 1
         : -1];

typedef char plugin_program_control_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_program_control_descriptor_v1, create_binding) +
                 sizeof(neograph_plugin_program_control_create_v1) ==
             sizeof(neograph_plugin_program_control_descriptor_v1)
         ? 1
         : -1];

typedef char plugin_artifact_view_layout_must_be_complete
    [offsetof(neograph_plugin_artifact_view_v1, opaque_handle) + sizeof(const void*) ==
             sizeof(neograph_plugin_artifact_view_v1)
         ? 1
         : -1];

typedef char plugin_owned_artifact_layout_must_be_complete
    [offsetof(neograph_plugin_owned_artifact_v1, release) +
                 sizeof(neograph_plugin_artifact_release_v1) ==
             sizeof(neograph_plugin_owned_artifact_v1)
         ? 1
         : -1];

typedef char plugin_wasm_host_arena_layout_must_be_complete
    [offsetof(neograph_plugin_wasm_host_arena_v1, adopt_artifact) +
                 sizeof(int32_t (*)(void*, const neograph_plugin_owned_artifact_v1*, uint64_t*)) ==
             sizeof(neograph_plugin_wasm_host_arena_v1)
         ? 1
         : -1];

typedef char plugin_wasm_host_op_request_layout_must_be_complete
    [offsetof(neograph_plugin_wasm_host_op_request_v1, cancellation) +
                 sizeof(const neograph_plugin_cancellation_v1*) ==
             sizeof(neograph_plugin_wasm_host_op_request_v1)
         ? 1
         : -1];

typedef char plugin_wasm_host_pack_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_wasm_host_pack_descriptor_v1, destroy) +
                 sizeof(neograph_plugin_wasm_host_pack_destroy_v1) ==
             sizeof(neograph_plugin_wasm_host_pack_descriptor_v1)
         ? 1
         : -1];

typedef char plugin_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_resources_v1, wasm_host_pack_count) + sizeof(size_t) ==
             sizeof(neograph_plugin_resources_v1)
         ? 1
         : -1];
#endif

int neograph_plugin_abi_c_smoke(void) {
    neograph_plugin_descriptor_v1 desc = {0};
    desc.abi_version                 = NEOGRAPH_PLUGIN_ABI_V1;
    desc.struct_size                 = sizeof(desc);
    return desc.abi_version == NEOGRAPH_PLUGIN_ABI_V1 &&
                   desc.struct_size == sizeof(neograph_plugin_descriptor_v1)
               ? 0
               : 1;
}

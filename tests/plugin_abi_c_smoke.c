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

typedef char plugin_descriptor_layout_must_be_complete
    [offsetof(neograph_plugin_descriptor_v1, program_control_count) + sizeof(size_t) ==
             sizeof(neograph_plugin_descriptor_v1)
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

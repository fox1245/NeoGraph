#include <neograph/plugin_abi.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static void bad_plugin_free(void* userdata, const uint8_t* data, size_t size) {
    (void)userdata;
    (void)size;
    free((void*)data);
}

NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_entry_v1(
    uint32_t                        abi_version,
    neograph_plugin_descriptor_v1*  out_descriptor,
    neograph_plugin_owned_bytes_v1* out_error_utf8) {
    (void)abi_version;
    (void)out_descriptor;
    if (out_error_utf8) {
        const char* msg = "intentional bad plugin failure";
        size_t      len = strlen(msg);
        uint8_t*    buf = (uint8_t*)malloc(len);
        if (buf) {
            memcpy(buf, msg, len);
            out_error_utf8->data             = buf;
            out_error_utf8->size             = len;
            out_error_utf8->release_userdata = NULL;
            out_error_utf8->release          = bad_plugin_free;
        }
    }
    return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
}

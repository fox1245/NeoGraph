#include <neograph/plugin_abi.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <string>
#include <string_view>

namespace {

std::string json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size() + 8);
    for (unsigned char ch : text) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(ch));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(ch));
                }
                break;
        }
    }
    return out;
}

void free_plugin_bytes(void*, const uint8_t* data, size_t) noexcept {
    std::free(const_cast<uint8_t*>(data));
}

neograph_plugin_byte_span_v1 span_of(std::string_view text) noexcept {
    if (text.empty()) return {nullptr, 0};
    return {reinterpret_cast<const uint8_t*>(text.data()), text.size()};
}

int32_t copy_owned(neograph_plugin_owned_bytes_v1* out, std::string_view text) noexcept {
    if (!out) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    *out = {};
    if (text.empty()) return NEOGRAPH_PLUGIN_OK;
    auto* buf = static_cast<uint8_t*>(std::malloc(text.size()));
    if (!buf) return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    std::memcpy(buf, text.data(), text.size());
    out->data             = buf;
    out->size             = text.size();
    out->release_userdata = nullptr;
    out->release          = free_plugin_bytes;
    return NEOGRAPH_PLUGIN_OK;
}

int32_t node_create(void*,
                    neograph_plugin_byte_span_v1,
                    neograph_plugin_byte_span_v1,
                    void** out_instance,
                    neograph_plugin_owned_bytes_v1*) noexcept {
    *out_instance = nullptr;
    return NEOGRAPH_PLUGIN_OK;
}

int32_t node_run(void*,
                 const neograph_plugin_node_request_v1* request,
                 neograph_plugin_owned_bytes_v1*        out_response,
                 neograph_plugin_owned_bytes_v1*        out_error) noexcept {
    try {
        std::string node_name;
        if (request && request->node_name_utf8.data && request->node_name_utf8.size > 0) {
            node_name.assign(reinterpret_cast<const char*>(request->node_name_utf8.data),
                             request->node_name_utf8.size);
        }
        const std::string body =
            R"({"writes":[{"channel":"output","value":"hello from cpp plugin: )" +
            json_escape(node_name) + R"("}]})";
        return copy_owned(out_response, body);
    } catch (const std::exception& err) {
        (void)copy_owned(out_error, err.what());
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    } catch (...) {
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
}

void node_destroy(void*) noexcept {}

int32_t tool_execute(void*,
                     const neograph_plugin_tool_request_v1*,
                     neograph_plugin_owned_bytes_v1* out_result,
                     neograph_plugin_owned_bytes_v1*) noexcept {
    return copy_owned(out_result, R"({"ok":true})");
}

struct ExampleBundle {
    neograph_plugin_node_descriptor_v1 nodes[1]{};
    neograph_plugin_tool_descriptor_v1 tools[1]{};
};

void plugin_destroy(void* userdata) noexcept {
    delete static_cast<ExampleBundle*>(userdata);
}

}  // namespace

extern "C" NEOGRAPH_PLUGIN_EXPORT int32_t neograph_plugin_entry_v1(
    uint32_t                        abi_version,
    neograph_plugin_descriptor_v1*  out_descriptor,
    neograph_plugin_owned_bytes_v1* out_error_utf8) {
    if (abi_version != NEOGRAPH_PLUGIN_ABI_V1 || !out_descriptor) {
        (void)copy_owned(out_error_utf8, "Unsupported NeoGraph plugin ABI version");
        return NEOGRAPH_PLUGIN_ERR_UNSUPPORTED_ABI;
    }

    try {
        auto* bundle = new (std::nothrow) ExampleBundle();
        if (!bundle) {
            (void)copy_owned(out_error_utf8, "Out of memory allocating ExampleBundle");
            return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        }
        bundle->nodes[0] = {
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_node_descriptor_v1),
            span_of("cpp_greet"),
            span_of(R"({"type":"object"})"),
            span_of(R"({"reads":[],"writes":["output"],"exports":["output"]})"),
            NEOGRAPH_PLUGIN_NODE_FLAG_INLINE,
            0,
            nullptr,
            node_create,
            node_run,
            node_destroy,
        };
        bundle->tools[0] = {
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_tool_descriptor_v1),
            span_of("cpp_ping"),
            span_of("Return a fixed ping JSON object."),
            span_of(R"({"type":"object"})"),
            1,
            {0, 0, 0},
            0,
            nullptr,
            tool_execute,
            nullptr,
        };

        *out_descriptor = {
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_descriptor_v1),
            span_of("example.cpp_plugin"),
            span_of("0.1.0"),
            bundle,
            plugin_destroy,
            bundle->nodes,
            1,
            bundle->tools,
            1,
            nullptr,
            0,
        };
        return NEOGRAPH_PLUGIN_OK;
    } catch (const std::exception& err) {
        (void)copy_owned(out_error_utf8, err.what());
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    } catch (...) {
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
}

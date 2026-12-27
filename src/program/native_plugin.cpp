#include <neograph/program/native_plugin.h>

#include "../core/canonical_json.h"
#include "../core/text_safety.h"

#include <neograph/graph/cancel.h>

#if NEOGRAPH_BUILD_THREADS
#include "../core/process_owned.h"

#include <asio/post.hpp>
#include <asio/thread_pool.hpp>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace neograph::program {
namespace detail {
bool in_native_completion() noexcept;
}  // namespace detail

namespace {

constexpr std::size_t kMinProgramErrorBytes = 4096;

bool valid_owned_error(const neograph_plugin_owned_bytes_v1& value) noexcept {
    if (value.size == 0) {
        return value.data == nullptr && value.release_userdata == nullptr &&
               value.release == nullptr;
    }
    return value.data != nullptr && value.release != nullptr;
}

std::string consume_plugin_error(neograph_plugin_owned_bytes_v1& value,
                                 std::size_t                     max_bytes) noexcept {
    std::string out;
    if (valid_owned_error(value) && value.size > 0) {
        const std::size_t target_max = std::min(max_bytes, kMinProgramErrorBytes);
        const std::size_t scan_limit = std::min(value.size, target_max + 4);
        std::string       cleaned;
        cleaned.reserve(scan_limit);
        for (std::size_t i = 0; i < scan_limit; ++i) {
            const char ch = static_cast<char>(value.data[i]);
            if (ch == '\0') break;
            cleaned.push_back((ch == '\n' || ch == '\r' || ch == '\t') ? ' ' : ch);
        }
        try {
            out = ::neograph::detail::sanitize_untrusted_text(
                cleaned, target_max, ::neograph::detail::InvalidUtf8Policy::Replace);
        } catch (...) {
            out.clear();
        }
    }
    if (value.data && value.release) {
        try {
            value.release(value.release_userdata, value.data, value.size);
        } catch (...) {
        }
    }
    return out;
}

struct LeasedProgramBinding {
    std::shared_ptr<const void>        module_lease;
    neograph_program_native_binding_v1 inner{};
};

int32_t leased_invoke(void*                                            userdata,
                      const neograph_program_native_invoke_request_v1* request,
                      neograph_program_native_completion_v1            completion,
                      void*                                            completion_userdata) {
    auto* leased = static_cast<LeasedProgramBinding*>(userdata);
    return leased->inner.invoke(leased->inner.userdata, request, completion, completion_userdata);
}

void leased_cancel(void* userdata, uint64_t invocation_id) {
    auto* leased = static_cast<LeasedProgramBinding*>(userdata);
    leased->inner.cancel(leased->inner.userdata, invocation_id);
}

void destroy_leased_binding_now(LeasedProgramBinding* leased) noexcept {
    if (!leased) return;
    if (leased->inner.destroy) {
        try {
            leased->inner.destroy(leased->inner.userdata);
        } catch (...) {
        }
    }
    delete leased;
}

#if NEOGRAPH_BUILD_THREADS
asio::thread_pool& plugin_binding_teardown_pool() {
    static auto* const holder = new ::neograph::detail::ProcessOwned<asio::thread_pool>();
    return holder->get([] { return std::make_unique<asio::thread_pool>(1); });
}
#endif

void leased_destroy(void* userdata) {
    auto* leased = static_cast<LeasedProgramBinding*>(userdata);
    if (!leased) return;
#if NEOGRAPH_BUILD_THREADS
    if (detail::in_native_completion()) {
        try {
            asio::post(plugin_binding_teardown_pool().get_executor(),
                       [leased]() noexcept { destroy_leased_binding_now(leased); });
            return;
        } catch (...) {
        }
    }
#endif
    destroy_leased_binding_now(leased);
}

}  // namespace

NativeControlBinding load_plugin_native_control(const NativePlugin&   plugin,
                                                std::string_view      control_name,
                                                NativeControlMetadata metadata) {
    if (!NATIVE_CONTROLS_AVAILABLE) {
        throw NativeControlUnavailable();
    }
    auto resolved = detail::NativePluginProgramAccess::resolve_control(plugin, control_name);

    auto leased          = std::make_unique<LeasedProgramBinding>();
    leased->module_lease = std::move(resolved.module_lease);

    neograph_plugin_owned_bytes_v1 err_bytes{};
    std::int32_t                   rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    try {
        rc = resolved.create_binding(resolved.userdata, &leased->inner, &err_bytes);
    } catch (const std::exception& err) {
        (void)consume_plugin_error(err_bytes, resolved.max_output_bytes);
        throw std::runtime_error("Native plugin program_control '" + std::string(control_name) +
                                 "' threw across C ABI boundary: " + err.what());
    } catch (...) {
        (void)consume_plugin_error(err_bytes, resolved.max_output_bytes);
        throw std::runtime_error("Native plugin program_control '" + std::string(control_name) +
                                 "' threw unknown exception across C ABI boundary");
    }
    const std::string err_text = consume_plugin_error(err_bytes, resolved.max_output_bytes);
    if (rc != NEOGRAPH_PLUGIN_OK) {
        std::string msg = "Native plugin failed to create program_control '" +
                          std::string(control_name) + "' (status=" + std::to_string(rc) + ")";
        if (!err_text.empty()) msg += ": " + err_text;
        throw std::runtime_error(msg);
    }

    constexpr std::size_t kMinInnerBindingSize =
        offsetof(neograph_program_native_binding_v1, destroy) +
        sizeof(((neograph_program_native_binding_v1*)nullptr)->destroy);
    const bool can_destroy =
        leased->inner.abi_version == NEOGRAPH_PROGRAM_NATIVE_ABI_V1 &&
        leased->inner.struct_size >= kMinInnerBindingSize &&
        leased->inner.destroy != nullptr;
    if (!can_destroy || !leased->inner.invoke || !leased->inner.cancel) {
        if (can_destroy) {
            try {
                leased->inner.destroy(leased->inner.userdata);
            } catch (...) {
            }
        }
        throw std::invalid_argument(
            "Native plugin program_control returned invalid native binding v1 descriptor");
    }

    neograph_program_native_binding_v1 wrapped{
        NEOGRAPH_PROGRAM_NATIVE_ABI_V1,
        sizeof(neograph_program_native_binding_v1),
        leased.get(),
        &leased_invoke,
        &leased_cancel,
        &leased_destroy,
    };

    try {
        auto binding = NativeControlBinding::create(wrapped, std::move(metadata));
        static_cast<void>(leased.release());
        return binding;
    } catch (...) {
        // NativeControlBinding::create rejected binding/metadata cleanly without adopting
        // wrapped.destroy; call inner.destroy before leased drops module_lease.
        if (leased->inner.destroy) {
            try {
                leased->inner.destroy(leased->inner.userdata);
            } catch (...) {
            }
        }
        throw;
    }
}

ExecutableManifest make_plugin_native_manifest(const NativePlugin&      plugin,
                                               std::string_view         name,
                                               std::string              semantic_version,
                                               std::string              attestation_id,
                                               std::vector<std::string> required_capabilities,
                                               std::vector<std::string> declared_effects,
                                               ExecutionGuarantee       execution_guarantee) {
    if (!plugin.valid()) {
        throw std::logic_error("NativePlugin handle is empty");
    }
    ExecutableManifest manifest;
    manifest.identity.kind                  = ExecutableKind::Imported;
    manifest.identity.name                  = std::string(name);
    manifest.identity.semantic_version      = std::move(semantic_version);
    manifest.identity.implementation_digest = plugin.sha256_digest();
    manifest.effect_mode                    = EffectMode::TrustedNative;
    manifest.attestation_id =
        attestation_id.empty() ? ("native-plugin:" + plugin.sha256_hex()) : std::move(attestation_id);
    manifest.required_capabilities = std::move(required_capabilities);
    manifest.declared_effects      = std::move(declared_effects);
    manifest.execution_guarantee   = execution_guarantee;
    return manifest;
}

namespace {

constexpr std::size_t kMinArtifactViewSize =
    offsetof(neograph_plugin_artifact_view_v1, opaque_handle) +
    sizeof(((neograph_plugin_artifact_view_v1*)nullptr)->opaque_handle);
constexpr std::size_t kMinOwnedArtifactSize =
    offsetof(neograph_plugin_owned_artifact_v1, release) +
    sizeof(((neograph_plugin_owned_artifact_v1*)nullptr)->release);

struct WasmArenaBridgeState {
    WasmArtifactArena*                              arena = nullptr;
    std::shared_ptr<const void>                     module_lease;
    std::vector<WasmArtifactArena::PinnedArtifact>  pinned;
    std::deque<std::string>                         pinned_strings;
};

int32_t c_bridge_is_cancelled(void* cancel_userdata) noexcept {
    if (!cancel_userdata) return 0;
    try {
        const auto* token = static_cast<const graph::CancelToken*>(cancel_userdata);
        return token->is_cancelled() ? 1 : 0;
    } catch (...) {
        return 1;
    }
}

int32_t c_bridge_resolve_artifact(void*                             userdata,
                                    uint64_t                          handle_id,
                                    neograph_plugin_artifact_view_v1* out_view) noexcept {
    if (!userdata || !out_view) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    if (out_view->abi_version != NEOGRAPH_PLUGIN_ABI_V1 ||
        out_view->struct_size < kMinArtifactViewSize) {
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* bridge = static_cast<WasmArenaBridgeState*>(userdata);
        if (!bridge->arena) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        auto pinned = bridge->arena->pin(WasmArtifactHandle{handle_id});
        if (!pinned) return NEOGRAPH_PLUGIN_ERR_NOT_FOUND;

        bridge->pinned_strings.push_back(pinned->descriptor.media_type);
        const std::string& media_ref = bridge->pinned_strings.back();
        bridge->pinned_strings.push_back(pinned->descriptor.metadata.dump());
        const std::string& meta_ref = bridge->pinned_strings.back();

        out_view->handle_id = pinned->descriptor.handle.id;
        out_view->kind      = static_cast<std::uint32_t>(pinned->descriptor.kind);
        out_view->flags =
            (pinned->descriptor.host_readable ? NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ
                                              : NEOGRAPH_PLUGIN_ARTIFACT_FLAG_NONE) |
            (pinned->descriptor.device_only ? NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY
                                            : NEOGRAPH_PLUGIN_ARTIFACT_FLAG_NONE);
        out_view->media_type_utf8 = neograph_plugin_byte_span_v1{
            media_ref.empty() ? nullptr : reinterpret_cast<const std::uint8_t*>(media_ref.data()),
            media_ref.size(),
        };
        out_view->metadata_json = neograph_plugin_byte_span_v1{
            meta_ref.empty() ? nullptr : reinterpret_cast<const std::uint8_t*>(meta_ref.data()),
            meta_ref.size(),
        };
        out_view->data          = pinned->data;
        out_view->byte_length   = pinned->descriptor.byte_length;
        out_view->opaque_handle = pinned->opaque_handle;

        bridge->pinned.push_back(std::move(*pinned));
        return NEOGRAPH_PLUGIN_OK;
    } catch (...) {
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
}

int32_t c_bridge_adopt_artifact(void*                                    userdata,
                                  const neograph_plugin_owned_artifact_v1* artifact,
                                  uint64_t*                                out_handle_id) noexcept {
    if (out_handle_id) *out_handle_id = 0;
    if (!userdata || !artifact || !out_handle_id) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    if (artifact->abi_version != NEOGRAPH_PLUGIN_ABI_V1 ||
        artifact->struct_size < kMinOwnedArtifactSize) {
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* bridge = static_cast<WasmArenaBridgeState*>(userdata);
        if (!bridge->arena) return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;

        WasmArtifactKind kind = WasmArtifactKind::Buffer;
        switch (artifact->kind) {
            case NEOGRAPH_PLUGIN_ARTIFACT_KIND_BUFFER:
                kind = WasmArtifactKind::Buffer;
                break;
            case NEOGRAPH_PLUGIN_ARTIFACT_KIND_IMAGE:
                kind = WasmArtifactKind::Image;
                break;
            case NEOGRAPH_PLUGIN_ARTIFACT_KIND_TENSOR:
                kind = WasmArtifactKind::Tensor;
                break;
            default:
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }

        const std::uint32_t known_flags =
            NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ | NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY;
        if ((artifact->flags & ~known_flags) != 0) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        const bool host_readable =
            (artifact->flags & NEOGRAPH_PLUGIN_ARTIFACT_FLAG_HOST_READ) != 0;
        const bool device_only =
            (artifact->flags & NEOGRAPH_PLUGIN_ARTIFACT_FLAG_DEVICE_ONLY) != 0;
        if (host_readable && device_only) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        if (device_only) {
            if (artifact->data != nullptr || artifact->opaque_handle == nullptr) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
        } else {
            if (artifact->opaque_handle != nullptr ||
                (artifact->byte_length > 0 && artifact->data == nullptr)) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
        }
        if ((artifact->data != nullptr || artifact->opaque_handle != nullptr) &&
            artifact->release == nullptr) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }

        if (!artifact->media_type_utf8.data || artifact->media_type_utf8.size == 0 ||
            artifact->media_type_utf8.size > 256u) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        std::string media_type(reinterpret_cast<const char*>(artifact->media_type_utf8.data),
                               artifact->media_type_utf8.size);
        if (media_type.find('\0') != std::string::npos) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }
        try {
            neograph::detail::validate_utf8(media_type);
        } catch (...) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }

        json metadata = json::object();
        if (artifact->metadata_json.size > 0) {
            if (!artifact->metadata_json.data || artifact->metadata_json.size > 65536u) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
            const std::string_view meta_sv(
                reinterpret_cast<const char*>(artifact->metadata_json.data),
                artifact->metadata_json.size);
            if (meta_sv.find('\0') != std::string::npos) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
            try {
                metadata = neograph::detail::parse_json_strict(meta_sv);
            } catch (...) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
            if (!metadata.is_object()) {
                return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
            }
        } else if (artifact->metadata_json.data != nullptr) {
            return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
        }

        auto  release_fn       = artifact->release;
        void* release_userdata = artifact->release_userdata;
        const void* ptr        = device_only ? artifact->opaque_handle : artifact->data;
        const std::size_t len  = artifact->byte_length;
        auto              releaser = [release_fn, release_userdata, ptr, len]() noexcept {
            if (!release_fn) return;
            try {
                release_fn(release_userdata, ptr, len);
            } catch (...) {
            }
        };

        const auto handle = bridge->arena->adopt_external(
            artifact->data, artifact->byte_length, artifact->opaque_handle, kind,
            std::move(media_type), std::move(metadata), host_readable, device_only,
            bridge->module_lease, std::move(releaser));
        *out_handle_id = handle.id;
        return NEOGRAPH_PLUGIN_OK;
    } catch (const std::length_error&) {
        return NEOGRAPH_PLUGIN_ERR_LIMIT_EXCEEDED;
    } catch (const std::invalid_argument&) {
        return NEOGRAPH_PLUGIN_ERR_INVALID_ARGUMENT;
    } catch (...) {
        return NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
    }
}

void release_plugin_owned_bytes(neograph_plugin_owned_bytes_v1& value) noexcept {
    if (value.data && value.release) {
        try {
            value.release(value.release_userdata, value.data, value.size);
        } catch (...) {
        }
    }
    value = {};
}

}  // namespace

WasmHostCapabilityPack load_plugin_wasm_host_pack(const NativePlugin& plugin,
                                                   std::string_view    pack_name) {
    auto resolved = detail::NativePluginProgramAccess::resolve_wasm_host_pack(plugin, pack_name);
    auto module_lease = resolved.module_lease;
    const std::string pack_name_str    = resolved.pack_name;
    const std::string cap_name_str     = resolved.capability_name;
    const std::string digest_str       = resolved.plugin_sha256_digest;
    void*             userdata         = resolved.userdata;
    auto              invoke_op        = resolved.invoke_op;
    const std::size_t max_output_bytes = resolved.max_output_bytes;

    WasmHostOpInvokeFn invoke_fn =
        [module_lease, pack_name_str, userdata, invoke_op, max_output_bytes](
            std::string_view op_name, const json& args_json, WasmArtifactArena& arena,
            const graph::CancelToken* cancel_token,
            std::size_t               max_result_bytes) -> WasmHostOpResult {
        if (cancel_token && cancel_token->is_cancelled()) {
            return WasmHostOpResult{false, json::object(), "WASM host operation cancelled", true};
        }

        const std::string op_name_str(op_name);
        const std::string args_str = args_json.is_null() ? std::string("{}") : args_json.dump();

        WasmArenaBridgeState bridge;
        bridge.arena        = &arena;
        bridge.module_lease = module_lease;

        neograph_plugin_wasm_host_arena_v1 c_arena{
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_wasm_host_arena_v1),
            &bridge,
            &c_bridge_resolve_artifact,
            &c_bridge_adopt_artifact,
        };
        neograph_plugin_cancellation_v1 c_cancel{
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_cancellation_v1),
            const_cast<void*>(static_cast<const void*>(cancel_token)),
            &c_bridge_is_cancelled,
        };
        neograph_plugin_wasm_host_op_request_v1 req{
            NEOGRAPH_PLUGIN_ABI_V1,
            sizeof(neograph_plugin_wasm_host_op_request_v1),
            neograph_plugin_byte_span_v1{
                op_name_str.empty()
                    ? nullptr
                    : reinterpret_cast<const std::uint8_t*>(op_name_str.data()),
                op_name_str.size(),
            },
            neograph_plugin_byte_span_v1{
                args_str.empty() ? nullptr
                                 : reinterpret_cast<const std::uint8_t*>(args_str.data()),
                args_str.size(),
            },
            &c_arena,
            cancel_token ? &c_cancel : nullptr,
        };

        neograph_plugin_owned_bytes_v1 out_result{};
        neograph_plugin_owned_bytes_v1 out_error{};
        std::int32_t                   rc = NEOGRAPH_PLUGIN_ERR_EXECUTION_FAILED;
        try {
            rc = invoke_op(userdata, &req, &out_result, &out_error);
        } catch (const std::exception& err) {
            release_plugin_owned_bytes(out_result);
            (void)consume_plugin_error(out_error, max_output_bytes);
            return WasmHostOpResult{
                false, json::object(),
                "Native plugin wasm_host_pack '" + pack_name_str +
                    "' threw across C ABI boundary: " + err.what(),
                false};
        } catch (...) {
            release_plugin_owned_bytes(out_result);
            (void)consume_plugin_error(out_error, max_output_bytes);
            return WasmHostOpResult{
                false, json::object(),
                "Native plugin wasm_host_pack '" + pack_name_str +
                    "' threw unknown exception across C ABI boundary",
                false};
        }

        const std::string err_text = consume_plugin_error(out_error, max_output_bytes);
        if (rc == NEOGRAPH_PLUGIN_ERR_CANCELLED) {
            release_plugin_owned_bytes(out_result);
            return WasmHostOpResult{
                false, json::object(),
                err_text.empty() ? "WASM host operation cancelled" : err_text, true};
        }
        if (rc != NEOGRAPH_PLUGIN_OK) {
            release_plugin_owned_bytes(out_result);
            std::string msg = "Native plugin wasm_host_pack '" + pack_name_str + "' op '" +
                              op_name_str + "' failed (status=" + std::to_string(rc) + ")";
            if (!err_text.empty()) msg += ": " + err_text;
            return WasmHostOpResult{false, json::object(), std::move(msg), false};
        }
        if (!valid_owned_error(out_result)) {
            release_plugin_owned_bytes(out_result);
            return WasmHostOpResult{false, json::object(),
                                    "Plugin host op returned malformed owned result buffer", false};
        }
        const std::size_t cap = std::min(max_result_bytes, max_output_bytes);
        if (out_result.size > cap) {
            release_plugin_owned_bytes(out_result);
            return WasmHostOpResult{false, json::object(),
                                    "Plugin host op result exceeds max_host_result_bytes", false};
        }
        json parsed = json::object();
        if (out_result.size > 0) {
            try {
                const std::string_view sv(reinterpret_cast<const char*>(out_result.data),
                                          out_result.size);
                neograph::detail::validate_utf8(sv);
                parsed = neograph::detail::parse_json_strict(sv);
            } catch (const std::exception& err) {
                release_plugin_owned_bytes(out_result);
                return WasmHostOpResult{
                    false, json::object(),
                    std::string("Plugin host op returned invalid JSON result: ") + err.what(),
                    false};
            }
        }
        release_plugin_owned_bytes(out_result);
        return WasmHostOpResult{true, std::move(parsed), {}, false};
    };

    return WasmHostCapabilityPack::create(pack_name_str, cap_name_str, digest_str,
                                          std::move(invoke_fn), std::move(module_lease));
}

ExecutableManifest make_plugin_wasm_host_pack_manifest(
    const NativePlugin&      plugin,
    std::string_view         pack_name,
    std::string              semantic_version,
    std::string              attestation_id,
    std::vector<std::string> extra_required_capabilities,
    std::vector<std::string> declared_effects,
    ExecutionGuarantee       execution_guarantee) {
    const auto resolved =
        detail::NativePluginProgramAccess::resolve_wasm_host_pack(plugin, pack_name);
    std::vector<std::string> caps;
    std::set<std::string>    seen;
    caps.push_back(resolved.capability_name);
    seen.insert(resolved.capability_name);
    for (auto& cap : extra_required_capabilities) {
        if (!cap.empty() && seen.insert(cap).second) {
            caps.push_back(std::move(cap));
        }
    }
    return make_plugin_native_manifest(plugin, resolved.pack_name, std::move(semantic_version),
                                       std::move(attestation_id), std::move(caps),
                                       std::move(declared_effects), execution_guarantee);
}

}  // namespace neograph::program

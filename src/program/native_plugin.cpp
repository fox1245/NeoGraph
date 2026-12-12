#include <neograph/program/native_plugin.h>

#include "../core/text_safety.h"

#if NEOGRAPH_BUILD_THREADS
#include "../core/process_owned.h"

#include <asio/post.hpp>
#include <asio/thread_pool.hpp>
#endif

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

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

}  // namespace neograph::program

/**
 * @file program/native_plugin.h
 * @brief Program TrustedNative bridge for dynamically loaded C ABI native plugins.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/plugin.h>
#include <neograph/program/native.h>
#include <neograph/program/registry.h>
#include <neograph/program/wasm.h>

#include <string>
#include <string_view>
#include <vector>

namespace neograph::program {

/**
 * Materialize a `NativeControlBinding` from a `program_controls` export of @p plugin.
 *
 * The returned binding retains a lease on the underlying dynamic library until both the binding
 * and every accepted `NativeInvocation` have quiesced and released their callbacks.
 */
NEOGRAPH_PROGRAM_API NativeControlBinding load_plugin_native_control(
    const NativePlugin&   plugin,
    std::string_view      control_name,
    NativeControlMetadata metadata);

/**
 * Build an `ExecutableManifest` (`ExecutableKind::Imported`, `EffectMode::TrustedNative`) whose
 * `implementation_digest` is pinned to @p plugin's verified SHA-256 digest (`sha256:<64-hex>`).
 */
NEOGRAPH_PROGRAM_API ExecutableManifest make_plugin_native_manifest(
    const NativePlugin&      plugin,
    std::string_view         name,
    std::string              semantic_version,
    std::string              attestation_id         = {},
    std::vector<std::string> required_capabilities  = {},
    std::vector<std::string> declared_effects       = {},
    ExecutionGuarantee       execution_guarantee    = ExecutionGuarantee::Recorded);

/**
 * Materialize a `WasmHostCapabilityPack` from one `wasm_host_packs` export of @p plugin.
 *
 * The returned pack and any artifacts adopted through its arena bridge retain a lease on the
 * underlying plugin module so `dlclose` is deferred until all packs and artifacts are released.
 */
NEOGRAPH_PROGRAM_API WasmHostCapabilityPack load_plugin_wasm_host_pack(
    const NativePlugin& plugin,
    std::string_view    pack_name);

/**
 * Build an `ExecutableManifest` (`ExecutableKind::Imported`, `EffectMode::TrustedNative`) matching
 * the `wasm_host_packs` entry @p pack_name exported by @p plugin.
 */
NEOGRAPH_PROGRAM_API ExecutableManifest make_plugin_wasm_host_pack_manifest(
    const NativePlugin&      plugin,
    std::string_view         pack_name,
    std::string              semantic_version,
    std::string              attestation_id              = {},
    std::vector<std::string> extra_required_capabilities = {},
    std::vector<std::string> declared_effects            = {},
    ExecutionGuarantee       execution_guarantee         = ExecutionGuarantee::Recorded);

}  // namespace neograph::program

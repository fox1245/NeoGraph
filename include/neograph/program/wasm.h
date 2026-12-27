/**
 * @file program/wasm.h
 * @brief Sandboxed WebAssembly custom node/condition contracts and resource limits.
 */
#pragma once

#include <neograph/api.h>
#include <neograph/json.h>

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::graph {
class CancelToken;
}

namespace neograph::program {

inline constexpr std::string_view CORE_WASM_NODE_NAME      = "core.wasm_node";
inline constexpr std::string_view CORE_WASM_CONDITION_NAME = "core.wasm_condition";

struct WasmResourceLimits {
    static constexpr std::uint32_t ABI_VERSION_V1      = 1;
    static constexpr std::size_t   kPageBytes          = 65536;
    static constexpr std::uint64_t kMaxInstructionFuel = 2147483647ull;
    static constexpr std::size_t   kMinStackBytes      = 4096;
    static constexpr std::size_t   kMaxPayloadBytes    = 16u * 1024u * 1024u;

    std::size_t   max_module_bytes        = 1u * 1024u * 1024u;
    std::size_t   max_linear_memory_bytes = 4u * 1024u * 1024u;
    std::size_t   max_stack_bytes         = 64u * 1024u;
    std::uint64_t max_instruction_fuel    = 10'000'000u;
    std::size_t   max_input_bytes         = 1u * 1024u * 1024u;
    std::size_t   max_output_bytes        = 1u * 1024u * 1024u;

    bool operator==(const WasmResourceLimits&) const = default;
};

enum class WasmArtifactKind : std::uint32_t {
    Buffer = 1,
    Image  = 2,
    Tensor = 3,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(WasmArtifactKind kind) noexcept;
NEOGRAPH_PROGRAM_API WasmArtifactKind wasm_artifact_kind_from_string(std::string_view value);

struct WasmArtifactHandle {
    std::uint64_t id = 0;

    explicit operator bool() const noexcept { return id != 0; }
    bool     operator==(const WasmArtifactHandle&) const  = default;
    auto     operator<=>(const WasmArtifactHandle&) const = default;
};

struct WasmArtifactDescriptor {
    WasmArtifactHandle handle;
    WasmArtifactKind   kind          = WasmArtifactKind::Buffer;
    std::string        media_type;
    std::size_t        byte_length   = 0;
    bool               host_readable = false;
    bool               device_only   = false;
    json               metadata      = json::object();

    bool operator==(const WasmArtifactDescriptor&) const = default;
};

struct WasmArtifactArenaLimits {
    static constexpr std::size_t kMaxArtifactsHardCap  = 100000u;
    static constexpr std::size_t kMaxTotalBytesHardCap = 16ull * 1024ull * 1024ull * 1024ull;

    std::size_t max_artifacts   = 256u;
    std::size_t max_total_bytes = 256u * 1024u * 1024u;

    bool operator==(const WasmArtifactArenaLimits&) const = default;
};

struct WasmHostCallLimits {
    static constexpr std::uint32_t kMaxHostCallsHardCap      = 100000u;
    static constexpr std::size_t   kMaxHostArgBytesHardCap   = 16u * 1024u * 1024u;
    static constexpr std::size_t   kMaxHostResultBytesHardCap = 16u * 1024u * 1024u;
    static constexpr std::size_t   kMaxSliceReadBytesHardCap = 16u * 1024u * 1024u;
    static constexpr std::uint64_t kMaxFuelCostPerCallHardCap = 1'000'000'000ull;

    std::uint32_t max_host_calls_per_invocation = 64u;
    std::size_t   max_host_arg_bytes            = 256u * 1024u;
    std::size_t   max_host_result_bytes         = 256u * 1024u;
    std::size_t   max_slice_read_bytes          = 256u * 1024u;
    std::uint64_t fuel_cost_per_host_call       = 10'000u;

    bool operator==(const WasmHostCallLimits&) const = default;
};

enum class WasmArtifactRole : std::uint8_t {
    Node,
    Condition,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(WasmArtifactRole role) noexcept;
NEOGRAPH_PROGRAM_API WasmArtifactRole wasm_artifact_role_from_string(std::string_view value);

struct SealedWasmArtifact {
    std::string        target_path;
    WasmArtifactRole   role             = WasmArtifactRole::Node;
    std::string        wasm_sha256;
    std::string        entry_export;
    std::uint32_t      abi_version      = WasmResourceLimits::ABI_VERSION_V1;
    WasmResourceLimits                resource_limits;
    std::uint64_t                     wasm_byte_length       = 0;
    std::vector<std::string>          host_capabilities;
    bool                              allow_artifact_handles = false;
    std::optional<WasmHostCallLimits> host_call_limits;

    bool operator==(const SealedWasmArtifact&) const = default;
};

enum class WasmTrapKind : std::uint8_t {
    FuelExhausted,
    MemoryOutOfBounds,
    MemoryLimitExceeded,
    StackOverflow,
    GuestTrap,
    InvalidOutput,
    InputTooLarge,
    OutputTooLarge,
    DisallowedChannelWrite,
    RuntimeUnavailable,
    HostCallLimitExceeded,
    HostCapabilityDenied,
    HostOpFailed,
    ArtifactNotFound,
    ArtifactAccessDenied,
};

NEOGRAPH_PROGRAM_API std::string_view to_string(WasmTrapKind kind) noexcept;

class NEOGRAPH_PROGRAM_API WasmExecutionError final : public std::runtime_error {
public:
    WasmExecutionError(WasmTrapKind trap_kind, std::string detail);

    WasmTrapKind       trap_kind() const noexcept { return trap_kind_; }
    const std::string& detail() const noexcept { return detail_; }

private:
    WasmTrapKind trap_kind_;
    std::string  detail_;
};

NEOGRAPH_PROGRAM_API bool                     wasm_nodes_runtime_available() noexcept;
NEOGRAPH_PROGRAM_API std::string_view         wasm_runtime_identity() noexcept;
NEOGRAPH_PROGRAM_API std::string              wasm_binary_sha256(std::string_view wasm_bytes);
NEOGRAPH_PROGRAM_API std::string              wasm_encode_base64(std::string_view bytes);
NEOGRAPH_PROGRAM_API std::vector<std::uint8_t> wasm_decode_base64(std::string_view encoded);
NEOGRAPH_PROGRAM_API void validate_wasm_resource_limits(const WasmResourceLimits& limits);
NEOGRAPH_PROGRAM_API void validate_wasm_artifact_arena_limits(const WasmArtifactArenaLimits& limits);
NEOGRAPH_PROGRAM_API void validate_wasm_host_call_limits(const WasmHostCallLimits& limits);

class NEOGRAPH_PROGRAM_API WasmArtifactArena final {
public:
    struct PinnedArtifact {
        WasmArtifactDescriptor      descriptor;
        const void*                 data          = nullptr;
        const void*                 opaque_handle = nullptr;
        std::shared_ptr<const void> lifetime_pin;
    };

    explicit WasmArtifactArena(WasmArtifactArenaLimits limits = {});
    ~WasmArtifactArena();

    WasmArtifactArena(const WasmArtifactArena&)            = delete;
    WasmArtifactArena& operator=(const WasmArtifactArena&) = delete;

    WasmArtifactHandle put_bytes(std::vector<std::uint8_t> bytes,
                                 WasmArtifactKind          kind          = WasmArtifactKind::Buffer,
                                 std::string               media_type    = "application/octet-stream",
                                 json                      metadata      = json::object(),
                                 bool                      host_readable = true);

    WasmArtifactHandle adopt_external(const void*                 data,
                                      std::size_t                 byte_length,
                                      const void*                 opaque_handle,
                                      WasmArtifactKind            kind,
                                      std::string                 media_type,
                                      json                        metadata,
                                      bool                        host_readable,
                                      bool                        device_only,
                                      std::shared_ptr<const void> owner_lease,
                                      std::function<void()>       releaser);

    std::optional<WasmArtifactDescriptor> describe(WasmArtifactHandle handle) const;
    std::optional<std::vector<std::uint8_t>> read_slice(WasmArtifactHandle handle,
                                                        std::uint64_t      offset,
                                                        std::size_t        length) const;
    std::optional<PinnedArtifact> pin(WasmArtifactHandle handle) const;
    bool                          release(WasmArtifactHandle handle);
    void                          clear();

    std::size_t                    live_count() const;
    std::size_t                    live_bytes() const;
    const WasmArtifactArenaLimits& limits() const noexcept;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

struct WasmHostOpResult {
    bool        ok = false;
    json        result_json = json::object();
    std::string error_message;
    bool        cancelled = false;
};

using WasmHostOpInvokeFn = std::function<WasmHostOpResult(std::string_view          op_name,
                                                          const json&               args_json,
                                                          WasmArtifactArena&        arena,
                                                          const graph::CancelToken* cancel_token,
                                                          std::size_t               max_result_bytes)>;

class NEOGRAPH_PROGRAM_API WasmHostCapabilityPack final {
public:
    WasmHostCapabilityPack() = default;

    static WasmHostCapabilityPack create(std::string                 pack_name,
                                         std::string                 capability_name,
                                         std::string                 implementation_digest,
                                         WasmHostOpInvokeFn          invoke_fn,
                                         std::shared_ptr<const void> owner_lease = {});

    bool valid() const noexcept;
    explicit operator bool() const noexcept { return valid(); }

    const std::string& pack_name() const;
    const std::string& capability_name() const;
    const std::string& implementation_digest() const;

    WasmHostOpResult invoke(std::string_view          op_name,
                            const json&               args_json,
                            WasmArtifactArena&        arena,
                            const graph::CancelToken* cancel_token,
                            std::size_t               max_result_bytes) const;

private:
    struct Impl;
    std::shared_ptr<const Impl> impl_;
};

}  // namespace neograph::program

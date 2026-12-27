#include "wasm_runtime.h"

#include "registry_access.h"
#include "../core/canonical_json.h"
#include "../core/sha256.h"

#include <neograph/graph/cancel.h>
#include <neograph/graph/run_context.h>
#include <neograph/graph/state.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(NEOGRAPH_PROGRAM_HAS_WASM_NODES)
#include <wasm_export.h>
#endif

namespace neograph::program {
namespace {

constexpr std::string_view kWasmRuntimeIdDisabled = "disabled";
#if defined(NEOGRAPH_PROGRAM_HAS_WASM_NODES)
constexpr std::string_view kWasmRuntimeIdWamr = "wamr-2.4.6-interp-nowasi-v1";
#endif

int base64_decode_char(unsigned char ch) noexcept {
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return 26 + (ch - 'a');
    if (ch >= '0' && ch <= '9') return 52 + (ch - '0');
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

std::string format_sha256_identity(const std::array<std::uint8_t, 32>& digest) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(7 + 64);
    out.append("sha256:");
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[(byte >> 4) & 0x0Fu]);
        out.push_back(kHex[byte & 0x0Fu]);
    }
    return out;
}

}  // namespace

std::string_view to_string(WasmArtifactKind kind) noexcept {
    switch (kind) {
        case WasmArtifactKind::Buffer:
            return "buffer";
        case WasmArtifactKind::Image:
            return "image";
        case WasmArtifactKind::Tensor:
            return "tensor";
    }
    return "unknown";
}

WasmArtifactKind wasm_artifact_kind_from_string(std::string_view value) {
    if (value == "buffer") return WasmArtifactKind::Buffer;
    if (value == "image") return WasmArtifactKind::Image;
    if (value == "tensor") return WasmArtifactKind::Tensor;
    throw std::invalid_argument("Unknown WASM artifact kind: " + std::string(value));
}

std::string_view to_string(WasmArtifactRole role) noexcept {
    switch (role) {
        case WasmArtifactRole::Node:
            return "node";
        case WasmArtifactRole::Condition:
            return "condition";
    }
    return "unknown";
}

WasmArtifactRole wasm_artifact_role_from_string(std::string_view value) {
    if (value == "node") return WasmArtifactRole::Node;
    if (value == "condition") return WasmArtifactRole::Condition;
    throw std::invalid_argument("Unknown WASM artifact role: " + std::string(value));
}

std::string_view to_string(WasmTrapKind kind) noexcept {
    switch (kind) {
        case WasmTrapKind::FuelExhausted:
            return "fuel_exhausted";
        case WasmTrapKind::MemoryOutOfBounds:
            return "memory_out_of_bounds";
        case WasmTrapKind::MemoryLimitExceeded:
            return "memory_limit_exceeded";
        case WasmTrapKind::StackOverflow:
            return "stack_overflow";
        case WasmTrapKind::GuestTrap:
            return "guest_trap";
        case WasmTrapKind::InvalidOutput:
            return "invalid_output";
        case WasmTrapKind::InputTooLarge:
            return "input_too_large";
        case WasmTrapKind::OutputTooLarge:
            return "output_too_large";
        case WasmTrapKind::DisallowedChannelWrite:
            return "disallowed_channel_write";
        case WasmTrapKind::RuntimeUnavailable:
            return "runtime_unavailable";
        case WasmTrapKind::HostCallLimitExceeded:
            return "host_call_limit_exceeded";
        case WasmTrapKind::HostCapabilityDenied:
            return "host_capability_denied";
        case WasmTrapKind::HostOpFailed:
            return "host_op_failed";
        case WasmTrapKind::ArtifactNotFound:
            return "artifact_not_found";
        case WasmTrapKind::ArtifactAccessDenied:
            return "artifact_access_denied";
    }
    return "unknown";
}

WasmExecutionError::WasmExecutionError(WasmTrapKind trap_kind, std::string detail)
    : std::runtime_error("WASM execution failed (" + std::string(to_string(trap_kind)) +
                         "): " + detail),
      trap_kind_(trap_kind),
      detail_(std::move(detail)) {}

bool wasm_nodes_runtime_available() noexcept {
#if defined(NEOGRAPH_PROGRAM_HAS_WASM_NODES)
    return true;
#else
    return false;
#endif
}

std::string_view wasm_runtime_identity() noexcept {
#if defined(NEOGRAPH_PROGRAM_HAS_WASM_NODES)
    return kWasmRuntimeIdWamr;
#else
    return kWasmRuntimeIdDisabled;
#endif
}

std::string wasm_binary_sha256(std::string_view wasm_bytes) {
    return format_sha256_identity(neograph::detail::sha256_digest(wasm_bytes));
}

std::string wasm_encode_base64(std::string_view bytes) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2u) / 3u) * 4u);
    std::size_t i = 0;
    while (i + 3u <= bytes.size()) {
        const std::uint32_t b0 = static_cast<std::uint8_t>(bytes[i]);
        const std::uint32_t b1 = static_cast<std::uint8_t>(bytes[i + 1u]);
        const std::uint32_t b2 = static_cast<std::uint8_t>(bytes[i + 2u]);
        const std::uint32_t n  = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(n >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(n >> 12) & 0x3Fu]);
        out.push_back(kAlphabet[(n >> 6) & 0x3Fu]);
        out.push_back(kAlphabet[n & 0x3Fu]);
        i += 3u;
    }
    const std::size_t rem = bytes.size() - i;
    if (rem == 1u) {
        const std::uint32_t b0 = static_cast<std::uint8_t>(bytes[i]);
        out.push_back(kAlphabet[(b0 >> 2) & 0x3Fu]);
        out.push_back(kAlphabet[(b0 & 0x03u) << 4]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2u) {
        const std::uint32_t b0 = static_cast<std::uint8_t>(bytes[i]);
        const std::uint32_t b1 = static_cast<std::uint8_t>(bytes[i + 1u]);
        out.push_back(kAlphabet[(b0 >> 2) & 0x3Fu]);
        out.push_back(kAlphabet[((b0 & 0x03u) << 4) | ((b1 >> 4) & 0x0Fu)]);
        out.push_back(kAlphabet[(b1 & 0x0Fu) << 2]);
        out.push_back('=');
    }
    return out;
}

std::vector<std::uint8_t> wasm_decode_base64(std::string_view encoded) {
    if (encoded.empty()) return {};
    if (encoded.size() % 4u != 0) {
        throw std::invalid_argument("WASM base64 payload length must be a multiple of 4");
    }
    std::size_t padding = 0;
    if (encoded.back() == '=') {
        padding = 1;
        if (encoded[encoded.size() - 2u] == '=') padding = 2;
    }
    std::vector<std::uint8_t> out;
    out.reserve((encoded.size() / 4u) * 3u - padding);
    const std::size_t groups = encoded.size() / 4u;
    for (std::size_t g = 0; g < groups; ++g) {
        const std::size_t off     = g * 4u;
        const bool        is_last = (g + 1u == groups);
        const char        c0      = encoded[off];
        const char        c1      = encoded[off + 1u];
        const char        c2      = encoded[off + 2u];
        const char        c3      = encoded[off + 3u];
        const int         v0      = base64_decode_char(static_cast<unsigned char>(c0));
        const int         v1      = base64_decode_char(static_cast<unsigned char>(c1));
        if (v0 < 0 || v1 < 0) {
            throw std::invalid_argument("WASM base64 payload contains invalid characters");
        }
        if (c2 == '=') {
            if (!is_last || c3 != '=') {
                throw std::invalid_argument("WASM base64 payload has invalid padding");
            }
            if ((v1 & 0x0F) != 0) {
                throw std::invalid_argument("WASM base64 payload has non-zero padding bits");
            }
            out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
        } else if (c3 == '=') {
            if (!is_last) {
                throw std::invalid_argument("WASM base64 payload has invalid padding");
            }
            const int v2 = base64_decode_char(static_cast<unsigned char>(c2));
            if (v2 < 0) {
                throw std::invalid_argument("WASM base64 payload contains invalid characters");
            }
            if ((v2 & 0x03) != 0) {
                throw std::invalid_argument("WASM base64 payload has non-zero padding bits");
            }
            out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
            out.push_back(static_cast<std::uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
        } else {
            const int v2 = base64_decode_char(static_cast<unsigned char>(c2));
            const int v3 = base64_decode_char(static_cast<unsigned char>(c3));
            if (v2 < 0 || v3 < 0) {
                throw std::invalid_argument("WASM base64 payload contains invalid characters");
            }
            out.push_back(static_cast<std::uint8_t>((v0 << 2) | (v1 >> 4)));
            out.push_back(static_cast<std::uint8_t>(((v1 & 0x0F) << 4) | (v2 >> 2)));
            out.push_back(static_cast<std::uint8_t>(((v2 & 0x03) << 6) | v3));
        }
    }
    return out;
}

void validate_wasm_resource_limits(const WasmResourceLimits& limits) {
    if (limits.max_module_bytes == 0 ||
        limits.max_module_bytes > WasmResourceLimits::kMaxPayloadBytes) {
        throw std::invalid_argument(
            "WASM max_module_bytes must be in [1, 16777216]");
    }
    if (limits.max_linear_memory_bytes < WasmResourceLimits::kPageBytes ||
        (limits.max_linear_memory_bytes % WasmResourceLimits::kPageBytes) != 0 ||
        (limits.max_linear_memory_bytes / WasmResourceLimits::kPageBytes) > 65536u) {
        throw std::invalid_argument(
            "WASM max_linear_memory_bytes must be a positive 64 KiB page multiple <= 4 GiB");
    }
    if (limits.max_stack_bytes < WasmResourceLimits::kMinStackBytes ||
        limits.max_stack_bytes > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument(
            "WASM max_stack_bytes must be in [4096, UINT32_MAX]");
    }
    if (limits.max_instruction_fuel == 0 ||
        limits.max_instruction_fuel > WasmResourceLimits::kMaxInstructionFuel) {
        throw std::invalid_argument(
            "WASM max_instruction_fuel must be in [1, INT32_MAX]");
    }
    if (limits.max_input_bytes == 0 ||
        limits.max_input_bytes > WasmResourceLimits::kMaxPayloadBytes) {
        throw std::invalid_argument(
            "WASM max_input_bytes must be in [1, 16777216]");
    }
    if (limits.max_output_bytes == 0 ||
        limits.max_output_bytes > WasmResourceLimits::kMaxPayloadBytes) {
        throw std::invalid_argument(
            "WASM max_output_bytes must be in [1, 16777216]");
    }
}

void validate_wasm_artifact_arena_limits(const WasmArtifactArenaLimits& limits) {
    if (limits.max_artifacts == 0 ||
        limits.max_artifacts > WasmArtifactArenaLimits::kMaxArtifactsHardCap) {
        throw std::invalid_argument(
            "WASM artifact arena max_artifacts must be in [1, 100000]");
    }
    if (limits.max_total_bytes == 0 ||
        limits.max_total_bytes > WasmArtifactArenaLimits::kMaxTotalBytesHardCap) {
        throw std::invalid_argument(
            "WASM artifact arena max_total_bytes must be in [1, 16 GiB]");
    }
}

void validate_wasm_host_call_limits(const WasmHostCallLimits& limits) {
    if (limits.max_host_calls_per_invocation == 0 ||
        limits.max_host_calls_per_invocation > WasmHostCallLimits::kMaxHostCallsHardCap) {
        throw std::invalid_argument(
            "WASM max_host_calls_per_invocation must be in [1, 100000]");
    }
    if (limits.max_host_arg_bytes == 0 ||
        limits.max_host_arg_bytes > WasmHostCallLimits::kMaxHostArgBytesHardCap) {
        throw std::invalid_argument(
            "WASM max_host_arg_bytes must be in [1, 16777216]");
    }
    if (limits.max_host_result_bytes == 0 ||
        limits.max_host_result_bytes > WasmHostCallLimits::kMaxHostResultBytesHardCap) {
        throw std::invalid_argument(
            "WASM max_host_result_bytes must be in [1, 16777216]");
    }
    if (limits.max_slice_read_bytes == 0 ||
        limits.max_slice_read_bytes > WasmHostCallLimits::kMaxSliceReadBytesHardCap) {
        throw std::invalid_argument(
            "WASM max_slice_read_bytes must be in [1, 16777216]");
    }
    if (limits.fuel_cost_per_host_call == 0 ||
        limits.fuel_cost_per_host_call > WasmHostCallLimits::kMaxFuelCostPerCallHardCap) {
        throw std::invalid_argument(
            "WASM fuel_cost_per_host_call must be in [1, 1000000000]");
    }
}

namespace {

std::atomic<std::uint64_t> g_next_arena_seq{1};

void validate_artifact_media_type(std::string_view media_type) {
    if (media_type.empty() || media_type.size() > 256u) {
        throw std::invalid_argument("WASM artifact media_type must be 1..256 bytes");
    }
    if (media_type.find('\0') != std::string_view::npos) {
        throw std::invalid_argument("WASM artifact media_type must not contain NUL bytes");
    }
    neograph::detail::validate_utf8(media_type);
}

json validate_artifact_metadata(json metadata) {
    if (metadata.is_null()) metadata = json::object();
    if (!metadata.is_object()) {
        throw std::invalid_argument("WASM artifact metadata must be a JSON object");
    }
    auto owned = neograph::detail::owned_json_copy(metadata);
    if (owned.dump().size() > 65536u) {
        throw std::invalid_argument("WASM artifact metadata exceeds 64 KiB cap");
    }
    return owned;
}

struct ArenaEntry {
    WasmArtifactDescriptor      descriptor;
    std::vector<std::uint8_t>   owned_bytes;
    const void*                 data          = nullptr;
    const void*                 opaque_handle = nullptr;
    std::shared_ptr<const void> owner_lease;
    std::function<void()>       releaser;

    ~ArenaEntry() {
        if (releaser) {
            try {
                releaser();
            } catch (...) {
            }
            releaser = nullptr;
        }
        owner_lease.reset();
    }
};

}  // namespace

struct WasmArtifactArena::Impl {
    explicit Impl(WasmArtifactArenaLimits lim) : limits(lim) {
        validate_wasm_artifact_arena_limits(limits);
        std::uint64_t seq =
            g_next_arena_seq.fetch_add(1u, std::memory_order_relaxed) & 0xFFFFFull;
        while (seq == 0) {
            seq = g_next_arena_seq.fetch_add(1u, std::memory_order_relaxed) & 0xFFFFFull;
        }
        arena_seq = seq;
    }

    ~Impl() {
        std::unordered_map<std::uint64_t, std::shared_ptr<ArenaEntry>> dropped;
        {
            std::lock_guard lock(mu);
            dropped.swap(entries);
            live_bytes = 0;
        }
    }

    WasmArtifactArenaLimits                                        limits;
    std::uint64_t                                                  arena_seq = 1;
    mutable std::mutex                                             mu;
    std::uint64_t                                                  next_local_seq = 1;
    std::size_t                                                    live_bytes     = 0;
    std::unordered_map<std::uint64_t, std::shared_ptr<ArenaEntry>> entries;
};

WasmArtifactArena::WasmArtifactArena(WasmArtifactArenaLimits limits)
    : impl_(std::make_shared<Impl>(limits)) {}

WasmArtifactArena::~WasmArtifactArena() = default;

WasmArtifactHandle WasmArtifactArena::put_bytes(std::vector<std::uint8_t> bytes,
                                                WasmArtifactKind          kind,
                                                std::string               media_type,
                                                json                      metadata,
                                                bool                      host_readable) {
    if (to_string(kind) == "unknown") {
        throw std::invalid_argument("WASM artifact kind is unsupported");
    }
    validate_artifact_media_type(media_type);
    auto owned_meta = validate_artifact_metadata(std::move(metadata));
    const std::size_t byte_len = bytes.size();

    auto entry = std::make_shared<ArenaEntry>();
    entry->owned_bytes              = std::move(bytes);
    entry->data                     = entry->owned_bytes.empty() ? nullptr : entry->owned_bytes.data();
    entry->descriptor.kind          = kind;
    entry->descriptor.media_type    = std::move(media_type);
    entry->descriptor.byte_length   = byte_len;
    entry->descriptor.host_readable = host_readable;
    entry->descriptor.device_only   = false;
    entry->descriptor.metadata      = std::move(owned_meta);

    std::lock_guard lock(impl_->mu);
    if (impl_->entries.size() >= impl_->limits.max_artifacts) {
        throw std::length_error("WASM artifact arena max_artifacts exceeded");
    }
    if (byte_len > impl_->limits.max_total_bytes ||
        byte_len > impl_->limits.max_total_bytes - impl_->live_bytes) {
        throw std::length_error("WASM artifact arena max_total_bytes exceeded");
    }
    if (impl_->next_local_seq > 0xFFFFFFFFull) {
        throw std::length_error("WASM artifact arena handle sequence exhausted");
    }
    const std::uint64_t handle_id = (impl_->arena_seq << 32u) | (impl_->next_local_seq++);
    entry->descriptor.handle      = WasmArtifactHandle{handle_id};
    impl_->entries.emplace(handle_id, std::move(entry));
    impl_->live_bytes += byte_len;
    return WasmArtifactHandle{handle_id};
}

WasmArtifactHandle WasmArtifactArena::adopt_external(const void*                 data,
                                                     std::size_t                 byte_length,
                                                     const void*                 opaque_handle,
                                                     WasmArtifactKind            kind,
                                                     std::string                 media_type,
                                                     json                        metadata,
                                                     bool                        host_readable,
                                                     bool                        device_only,
                                                     std::shared_ptr<const void> owner_lease,
                                                     std::function<void()>       releaser) {
    if (to_string(kind) == "unknown") {
        throw std::invalid_argument("WASM artifact kind is unsupported");
    }
    if (host_readable && device_only) {
        throw std::invalid_argument(
            "WASM artifact cannot be both host_readable and device_only");
    }
    if (device_only) {
        if (data != nullptr || opaque_handle == nullptr) {
            throw std::invalid_argument(
                "device_only WASM artifact requires non-null opaque_handle and null data");
        }
    } else {
        if (opaque_handle != nullptr || (byte_length > 0 && data == nullptr)) {
            throw std::invalid_argument(
                "Host WASM artifact requires null opaque_handle and valid data pointer");
        }
    }
    if ((data != nullptr || opaque_handle != nullptr) && !releaser) {
        throw std::invalid_argument(
            "Adopted external WASM artifact requires a release callback");
    }
    validate_artifact_media_type(media_type);
    auto owned_meta = validate_artifact_metadata(std::move(metadata));

    std::lock_guard lock(impl_->mu);
    if (impl_->entries.size() >= impl_->limits.max_artifacts) {
        throw std::length_error("WASM artifact arena max_artifacts exceeded");
    }
    if (byte_length > impl_->limits.max_total_bytes ||
        byte_length > impl_->limits.max_total_bytes - impl_->live_bytes) {
        throw std::length_error("WASM artifact arena max_total_bytes exceeded");
    }
    if (impl_->next_local_seq > 0xFFFFFFFFull) {
        throw std::length_error("WASM artifact arena handle sequence exhausted");
    }
    const std::uint64_t handle_id = (impl_->arena_seq << 32u) | (impl_->next_local_seq++);

    auto entry                      = std::make_shared<ArenaEntry>();
    entry->data                     = data;
    entry->opaque_handle            = opaque_handle;
    entry->owner_lease              = std::move(owner_lease);
    entry->descriptor.handle        = WasmArtifactHandle{handle_id};
    entry->descriptor.kind          = kind;
    entry->descriptor.media_type    = std::move(media_type);
    entry->descriptor.byte_length   = byte_length;
    entry->descriptor.host_readable = host_readable;
    entry->descriptor.device_only   = device_only;
    entry->descriptor.metadata      = std::move(owned_meta);

    impl_->entries.emplace(handle_id, entry);
    // Attach releaser and charge live_bytes only after emplace succeeds so OOM unwind
    // never drops live_bytes integrity or invokes releaser while impl_->mu is locked.
    entry->releaser = std::move(releaser);
    impl_->live_bytes += byte_length;
    return WasmArtifactHandle{handle_id};
}

std::optional<WasmArtifactDescriptor> WasmArtifactArena::describe(
    WasmArtifactHandle handle) const {
    if (!handle) return std::nullopt;
    std::lock_guard lock(impl_->mu);
    const auto      it = impl_->entries.find(handle.id);
    if (it == impl_->entries.end()) return std::nullopt;
    auto desc     = it->second->descriptor;
    desc.metadata = neograph::detail::owned_json_copy(desc.metadata);
    return desc;
}

std::optional<std::vector<std::uint8_t>> WasmArtifactArena::read_slice(
    WasmArtifactHandle handle, std::uint64_t offset, std::size_t length) const {
    if (!handle) return std::nullopt;
    std::shared_ptr<ArenaEntry> entry;
    {
        std::lock_guard lock(impl_->mu);
        const auto      it = impl_->entries.find(handle.id);
        if (it == impl_->entries.end()) return std::nullopt;
        entry = it->second;
    }
    if (entry->descriptor.device_only || !entry->descriptor.host_readable) {
        return std::nullopt;
    }
    if (offset > entry->descriptor.byte_length) {
        return std::nullopt;
    }
    const std::size_t avail   = entry->descriptor.byte_length - static_cast<std::size_t>(offset);
    const std::size_t to_copy = std::min(length, avail);
    std::vector<std::uint8_t> out(to_copy);
    if (to_copy > 0 && entry->data != nullptr) {
        std::memcpy(out.data(), static_cast<const std::uint8_t*>(entry->data) + offset, to_copy);
    }
    return out;
}

std::optional<WasmArtifactArena::PinnedArtifact> WasmArtifactArena::pin(
    WasmArtifactHandle handle) const {
    if (!handle) return std::nullopt;
    std::shared_ptr<ArenaEntry> entry;
    {
        std::lock_guard lock(impl_->mu);
        const auto      it = impl_->entries.find(handle.id);
        if (it == impl_->entries.end()) return std::nullopt;
        entry = it->second;
    }
    PinnedArtifact out;
    out.descriptor          = entry->descriptor;
    out.descriptor.metadata = neograph::detail::owned_json_copy(entry->descriptor.metadata);
    out.data                = entry->data;
    out.opaque_handle       = entry->opaque_handle;
    out.lifetime_pin        = std::move(entry);
    return out;
}

bool WasmArtifactArena::release(WasmArtifactHandle handle) {
    if (!handle) return false;
    std::shared_ptr<ArenaEntry> dropped;
    {
        std::lock_guard lock(impl_->mu);
        const auto      it = impl_->entries.find(handle.id);
        if (it == impl_->entries.end()) return false;
        dropped = std::move(it->second);
        impl_->live_bytes -= dropped->descriptor.byte_length;
        impl_->entries.erase(it);
    }
    dropped.reset();
    return true;
}

void WasmArtifactArena::clear() {
    std::unordered_map<std::uint64_t, std::shared_ptr<ArenaEntry>> dropped;
    {
        std::lock_guard lock(impl_->mu);
        dropped.swap(impl_->entries);
        impl_->live_bytes = 0;
    }
    dropped.clear();
}

std::size_t WasmArtifactArena::live_count() const {
    std::lock_guard lock(impl_->mu);
    return impl_->entries.size();
}

std::size_t WasmArtifactArena::live_bytes() const {
    std::lock_guard lock(impl_->mu);
    return impl_->live_bytes;
}

const WasmArtifactArenaLimits& WasmArtifactArena::limits() const noexcept {
    return impl_->limits;
}

struct WasmHostCapabilityPack::Impl {
    std::string                 pack_name;
    std::string                 capability_name;
    std::string                 implementation_digest;
    // Declared BEFORE invoke_fn so invoke_fn is destroyed before owner_lease is dropped.
    std::shared_ptr<const void> owner_lease;
    WasmHostOpInvokeFn          invoke_fn;
};

WasmHostCapabilityPack WasmHostCapabilityPack::create(std::string                 pack_name,
                                                      std::string                 capability_name,
                                                      std::string                 implementation_digest,
                                                      WasmHostOpInvokeFn          invoke_fn,
                                                      std::shared_ptr<const void> owner_lease) {
    if (pack_name.empty() || pack_name.find('\0') != std::string::npos) {
        throw std::invalid_argument("WASM host pack_name must be non-empty UTF-8");
    }
    neograph::detail::validate_utf8(pack_name);
    if (capability_name.empty() || capability_name.find('\0') != std::string::npos) {
        throw std::invalid_argument("WASM host capability_name must be non-empty UTF-8");
    }
    neograph::detail::validate_utf8(capability_name);
    if (!neograph::detail::is_sha256_identity(implementation_digest)) {
        throw std::invalid_argument(
            "WASM host pack implementation_digest must be a valid sha256 identity");
    }
    if (!invoke_fn) {
        throw std::invalid_argument("WASM host pack invoke_fn must not be empty");
    }
    auto impl                   = std::make_shared<Impl>();
    impl->pack_name             = std::move(pack_name);
    impl->capability_name       = std::move(capability_name);
    impl->implementation_digest = std::move(implementation_digest);
    impl->owner_lease           = std::move(owner_lease);
    impl->invoke_fn             = std::move(invoke_fn);
    WasmHostCapabilityPack pack;
    pack.impl_ = std::move(impl);
    return pack;
}

bool WasmHostCapabilityPack::valid() const noexcept {
    return impl_ && impl_->invoke_fn;
}

const std::string& WasmHostCapabilityPack::pack_name() const {
    if (!impl_) throw std::logic_error("WasmHostCapabilityPack is empty");
    return impl_->pack_name;
}

const std::string& WasmHostCapabilityPack::capability_name() const {
    if (!impl_) throw std::logic_error("WasmHostCapabilityPack is empty");
    return impl_->capability_name;
}

const std::string& WasmHostCapabilityPack::implementation_digest() const {
    if (!impl_) throw std::logic_error("WasmHostCapabilityPack is empty");
    return impl_->implementation_digest;
}

WasmHostOpResult WasmHostCapabilityPack::invoke(std::string_view          op_name,
                                                const json&               args_json,
                                                WasmArtifactArena&        arena,
                                                const graph::CancelToken* cancel_token,
                                                std::size_t               max_result_bytes) const {
    if (!valid()) {
        throw std::logic_error("WasmHostCapabilityPack is empty");
    }
    return impl_->invoke_fn(op_name, args_json, arena, cancel_token, max_result_bytes);
}

namespace detail {
namespace {

std::string pointer_escape(std::string_view token) {
    std::string out;
    out.reserve(token.size());
    for (const char ch : token) {
        if (ch == '~') out.append("~0");
        else if (ch == '/') out.append("~1");
        else out.push_back(ch);
    }
    return out;
}

WasmResourceLimits intersect_limits(const WasmResourceLimits& lhs,
                                    const WasmResourceLimits& rhs) {
    WasmResourceLimits out;
    out.max_module_bytes = std::min(lhs.max_module_bytes, rhs.max_module_bytes);
    out.max_linear_memory_bytes =
        std::min(lhs.max_linear_memory_bytes, rhs.max_linear_memory_bytes);
    out.max_stack_bytes      = std::min(lhs.max_stack_bytes, rhs.max_stack_bytes);
    out.max_instruction_fuel = std::min(lhs.max_instruction_fuel, rhs.max_instruction_fuel);
    out.max_input_bytes      = std::min(lhs.max_input_bytes, rhs.max_input_bytes);
    out.max_output_bytes     = std::min(lhs.max_output_bytes, rhs.max_output_bytes);
    return out;
}

WasmHostCallLimits intersect_host_limits(const WasmHostCallLimits& lhs,
                                         const WasmHostCallLimits& rhs) {
    WasmHostCallLimits out;
    out.max_host_calls_per_invocation =
        std::min(lhs.max_host_calls_per_invocation, rhs.max_host_calls_per_invocation);
    out.max_host_arg_bytes = std::min(lhs.max_host_arg_bytes, rhs.max_host_arg_bytes);
    out.max_host_result_bytes =
        std::min(lhs.max_host_result_bytes, rhs.max_host_result_bytes);
    out.max_slice_read_bytes = std::min(lhs.max_slice_read_bytes, rhs.max_slice_read_bytes);
    out.fuel_cost_per_host_call =
        std::max(lhs.fuel_cost_per_host_call, rhs.fuel_cost_per_host_call);
    return out;
}

struct ParsedWasmConfig {
    std::vector<std::uint8_t>               wasm_bytes;
    std::string                             wasm_sha256;
    std::string                             entry_export;
    std::uint32_t                           abi_version = WasmResourceLimits::ABI_VERSION_V1;
    WasmResourceLimits                      limits;
    std::optional<std::vector<std::string>> reads;
    std::optional<std::vector<std::string>> writes;
    std::optional<json>                     params;
    std::vector<std::string>                host_capabilities;
    bool                                    allow_artifact_handles = false;
    std::optional<WasmHostCallLimits>       host_call_limits;
};

struct ConfigDiagnosticException final : public std::runtime_error {
    ConfigDiagnosticException(std::string code_in,
                              std::string subpath_in,
                              std::string msg_in,
                              json        witness_in = json::object())
        : std::runtime_error(msg_in),
          code(std::move(code_in)),
          subpath(std::move(subpath_in)),
          witness(std::move(witness_in)) {}

    std::string code;
    std::string subpath;
    json        witness;
};

std::uint64_t read_positive_u64(const json& obj, const char* key, const std::string& subpath) {
    if (!obj.contains(key)) return 0;
    const auto& v = obj[key];
    if (v.is_number_unsigned()) {
        const auto val = v.get<unsigned long long>();
        if (val == 0) {
            throw ConfigDiagnosticException("P_WASM_LIMIT_EXCEEDED", subpath + "/" + key,
                                            std::string("WASM ") + key + " must be positive");
        }
        return static_cast<std::uint64_t>(val);
    }
    if (v.is_number_integer()) {
        const auto val = v.get<long long>();
        if (val <= 0) {
            throw ConfigDiagnosticException("P_WASM_LIMIT_EXCEEDED", subpath + "/" + key,
                                            std::string("WASM ") + key + " must be positive");
        }
        return static_cast<std::uint64_t>(val);
    }
    throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", subpath + "/" + key,
                                    std::string("WASM ") + key + " must be an integer");
}

std::vector<std::string> parse_channel_list(const json&        arr,
                                            const std::string& subpath,
                                            const char*        field_name) {
    if (!arr.is_array()) {
        throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", subpath,
                                        std::string("WASM '") + field_name + "' must be an array");
    }
    std::vector<std::string> result;
    std::set<std::string>    seen;
    result.reserve(arr.size());
    for (std::size_t i = 0; i < arr.size(); ++i) {
        if (!arr[i].is_string()) {
            throw ConfigDiagnosticException(
                "P_WASM_INVALID_CONFIG", subpath + "/" + std::to_string(i),
                std::string("WASM '") + field_name + "' entries must be strings");
        }
        auto val = arr[i].get<std::string>();
        if (val.empty()) {
            throw ConfigDiagnosticException(
                "P_WASM_INVALID_CONFIG", subpath + "/" + std::to_string(i),
                std::string("WASM '") + field_name + "' entries must not be empty");
        }
        neograph::detail::validate_utf8(val);
        if (seen.insert(val).second) result.push_back(std::move(val));
    }
    return result;
}

ParsedWasmConfig parse_wasm_config(const json&               config,
                                   WasmArtifactRole          role,
                                   const WasmResourceLimits& ceiling_limits,
                                   const WasmHostCallLimits& host_ceiling_limits) {
    validate_wasm_resource_limits(ceiling_limits);
    validate_wasm_host_call_limits(host_ceiling_limits);
    if (!config.is_object()) {
        throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "",
                                        "WASM configuration must be an object");
    }
    if (role == WasmArtifactRole::Node) {
        static const std::set<std::string> kAllowedNodeKeys{
            "type", "barrier", "wasm_base64", "wasm_sha256", "entry_export", "abi_version",
            "reads", "writes", "params", "resource_limits", "host_capabilities",
            "allow_artifact_handles", "host_call_limits"};
        for (const auto& [k, v] : config.items()) {
            (void)v;
            if ((!k.empty() && k[0] == '_') || k.rfind("x-", 0) == 0) continue;
            if (!kAllowedNodeKeys.count(k)) {
                throw ConfigDiagnosticException(
                    "P_WASM_INVALID_CONFIG", "/" + pointer_escape(k),
                    "Unknown field '" + k + "' in core.wasm_node config");
            }
        }
    } else {
        neograph::detail::reject_unknown_fields(
            config, "core.wasm_condition config",
            {"wasm_base64", "wasm_sha256", "entry_export", "abi_version", "reads", "params",
             "resource_limits", "host_capabilities", "allow_artifact_handles",
             "host_call_limits"});
    }

    if (!config.contains("wasm_base64") || !config["wasm_base64"].is_string() ||
        config["wasm_base64"].get<std::string>().empty()) {
        throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/wasm_base64",
                                        "WASM configuration requires a non-empty 'wasm_base64' string");
    }

    ParsedWasmConfig parsed;
    parsed.limits = ceiling_limits;

    if (config.contains("abi_version")) {
        const auto& ver = config["abi_version"];
        std::uint64_t abi_val = 0;
        if (ver.is_number_unsigned()) {
            abi_val = ver.get<unsigned long long>();
        } else if (ver.is_number_integer() && ver.get<long long>() >= 0) {
            abi_val = static_cast<std::uint64_t>(ver.get<long long>());
        } else {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/abi_version",
                                            "WASM 'abi_version' must be a positive integer");
        }
        if (abi_val != WasmResourceLimits::ABI_VERSION_V1) {
            throw ConfigDiagnosticException(
                "P_WASM_INVALID_CONFIG", "/abi_version",
                "Unsupported WASM abi_version (expected 1)",
                json{{"expected", WasmResourceLimits::ABI_VERSION_V1}, {"actual", abi_val}});
        }
        parsed.abi_version = static_cast<std::uint32_t>(abi_val);
    }

    parsed.entry_export = role == WasmArtifactRole::Node ? "run" : "condition";
    if (config.contains("entry_export")) {
        if (!config["entry_export"].is_string() || config["entry_export"].get<std::string>().empty()) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/entry_export",
                                            "WASM 'entry_export' must be a non-empty string");
        }
        parsed.entry_export = config["entry_export"].get<std::string>();
        neograph::detail::validate_utf8(parsed.entry_export);
    }

    if (config.contains("resource_limits")) {
        const auto& rl = config["resource_limits"];
        if (!rl.is_object()) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/resource_limits",
                                            "WASM 'resource_limits' must be an object");
        }
        neograph::detail::reject_unknown_fields(
            rl, "WASM resource_limits",
            {"max_module_bytes", "max_linear_memory_bytes", "max_stack_bytes",
             "max_instruction_fuel", "max_input_bytes", "max_output_bytes"});

        const auto check_cap = [&](const char* key, std::uint64_t host_cap, std::size_t& target) {
            if (!rl.contains(key)) return;
            const auto req = read_positive_u64(rl, key, "/resource_limits");
            if (req > host_cap) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", std::string("/resource_limits/") + key,
                    std::string("Requested WASM ") + key + " exceeds host limit",
                    json{{"requested", req}, {"limit", host_cap}});
            }
            target = static_cast<std::size_t>(req);
        };
        check_cap("max_module_bytes", ceiling_limits.max_module_bytes,
                  parsed.limits.max_module_bytes);
        check_cap("max_linear_memory_bytes", ceiling_limits.max_linear_memory_bytes,
                  parsed.limits.max_linear_memory_bytes);
        check_cap("max_stack_bytes", ceiling_limits.max_stack_bytes, parsed.limits.max_stack_bytes);
        if (rl.contains("max_instruction_fuel")) {
            const auto req = read_positive_u64(rl, "max_instruction_fuel", "/resource_limits");
            if (req > ceiling_limits.max_instruction_fuel) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/resource_limits/max_instruction_fuel",
                    "Requested WASM max_instruction_fuel exceeds host limit",
                    json{{"requested", req}, {"limit", ceiling_limits.max_instruction_fuel}});
            }
            parsed.limits.max_instruction_fuel = req;
        }
        check_cap("max_input_bytes", ceiling_limits.max_input_bytes, parsed.limits.max_input_bytes);
        check_cap("max_output_bytes", ceiling_limits.max_output_bytes,
                  parsed.limits.max_output_bytes);
        try {
            validate_wasm_resource_limits(parsed.limits);
        } catch (const std::exception& error) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/resource_limits",
                                            error.what());
        }
    }

    const std::string b64 = config["wasm_base64"].get<std::string>();
    // Guard against huge base64 strings before allocating decoded bytes.
    const std::size_t max_b64_chars = ((parsed.limits.max_module_bytes + 2u) / 3u) * 4u + 4u;
    if (b64.size() > max_b64_chars) {
        throw ConfigDiagnosticException(
            "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
            "Encoded WASM binary exceeds max_module_bytes",
            json{{"limit", parsed.limits.max_module_bytes}});
    }
    try {
        parsed.wasm_bytes = wasm_decode_base64(b64);
    } catch (const std::exception& error) {
        throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64", error.what());
    }
    if (parsed.wasm_bytes.empty()) {
        throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                        "WASM binary must not be empty");
    }
    if (parsed.wasm_bytes.size() > parsed.limits.max_module_bytes) {
        throw ConfigDiagnosticException(
            "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
            "Decoded WASM binary exceeds max_module_bytes",
            json{{"actual", parsed.wasm_bytes.size()}, {"limit", parsed.limits.max_module_bytes}});
    }

    parsed.wasm_sha256 = wasm_binary_sha256(
        std::string_view(reinterpret_cast<const char*>(parsed.wasm_bytes.data()),
                         parsed.wasm_bytes.size()));

    if (config.contains("wasm_sha256")) {
        if (!config["wasm_sha256"].is_string()) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/wasm_sha256",
                                            "WASM 'wasm_sha256' must be a string");
        }
        const auto declared_sha = config["wasm_sha256"].get<std::string>();
        if (!neograph::detail::is_sha256_identity(declared_sha)) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/wasm_sha256",
                                            "WASM 'wasm_sha256' must be a valid sha256 identity");
        }
        if (declared_sha != parsed.wasm_sha256) {
            throw ConfigDiagnosticException(
                "P_WASM_DIGEST_MISMATCH", "/wasm_sha256",
                "Declared wasm_sha256 does not match decoded WASM binary",
                json{{"declared", declared_sha}, {"actual", parsed.wasm_sha256}});
        }
    }

    if (config.contains("reads")) {
        parsed.reads = parse_channel_list(config["reads"], "/reads", "reads");
    }
    if (role == WasmArtifactRole::Node && config.contains("writes")) {
        parsed.writes = parse_channel_list(config["writes"], "/writes", "writes");
    }
    if (config.contains("params")) {
        parsed.params = neograph::detail::owned_json_copy(config["params"]);
    }
    if (config.contains("host_capabilities")) {
        parsed.host_capabilities =
            parse_channel_list(config["host_capabilities"], "/host_capabilities",
                               "host_capabilities");
        for (const auto& cap : parsed.host_capabilities) {
            if (cap.find('\0') != std::string::npos) {
                throw ConfigDiagnosticException(
                    "P_WASM_INVALID_CONFIG", "/host_capabilities",
                    "WASM 'host_capabilities' entries must not contain NUL bytes");
            }
        }
        std::sort(parsed.host_capabilities.begin(), parsed.host_capabilities.end());
    }
    if (config.contains("allow_artifact_handles")) {
        if (!config["allow_artifact_handles"].is_boolean()) {
            throw ConfigDiagnosticException(
                "P_WASM_INVALID_CONFIG", "/allow_artifact_handles",
                "WASM 'allow_artifact_handles' must be a boolean");
        }
        parsed.allow_artifact_handles = config["allow_artifact_handles"].get<bool>();
    }
    const bool uses_host_bridge =
        !parsed.host_capabilities.empty() || parsed.allow_artifact_handles;
    if (config.contains("host_call_limits")) {
        if (!uses_host_bridge) {
            throw ConfigDiagnosticException(
                "P_WASM_INVALID_CONFIG", "/host_call_limits",
                "WASM 'host_call_limits' requires 'host_capabilities' or "
                "'allow_artifact_handles'");
        }
        const auto& hl = config["host_call_limits"];
        if (!hl.is_object()) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/host_call_limits",
                                            "WASM 'host_call_limits' must be an object");
        }
        neograph::detail::reject_unknown_fields(
            hl, "WASM host_call_limits",
            {"max_host_calls_per_invocation", "max_host_arg_bytes", "max_host_result_bytes",
             "max_slice_read_bytes", "fuel_cost_per_host_call"});

        WasmHostCallLimits eff = host_ceiling_limits;
        if (hl.contains("max_host_calls_per_invocation")) {
            const auto req =
                read_positive_u64(hl, "max_host_calls_per_invocation", "/host_call_limits");
            if (req > host_ceiling_limits.max_host_calls_per_invocation) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/host_call_limits/max_host_calls_per_invocation",
                    "Requested WASM max_host_calls_per_invocation exceeds host limit",
                    json{{"requested", req},
                         {"limit", host_ceiling_limits.max_host_calls_per_invocation}});
            }
            eff.max_host_calls_per_invocation = static_cast<std::uint32_t>(req);
        }
        const auto check_size_cap = [&](const char* key, std::size_t host_cap,
                                        std::size_t& target) {
            if (!hl.contains(key)) return;
            const auto req = read_positive_u64(hl, key, "/host_call_limits");
            if (req > host_cap) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", std::string("/host_call_limits/") + key,
                    std::string("Requested WASM ") + key + " exceeds host limit",
                    json{{"requested", req}, {"limit", host_cap}});
            }
            target = static_cast<std::size_t>(req);
        };
        check_size_cap("max_host_arg_bytes", host_ceiling_limits.max_host_arg_bytes,
                       eff.max_host_arg_bytes);
        check_size_cap("max_host_result_bytes", host_ceiling_limits.max_host_result_bytes,
                       eff.max_host_result_bytes);
        check_size_cap("max_slice_read_bytes", host_ceiling_limits.max_slice_read_bytes,
                       eff.max_slice_read_bytes);
        if (hl.contains("fuel_cost_per_host_call")) {
            const auto req =
                read_positive_u64(hl, "fuel_cost_per_host_call", "/host_call_limits");
            if (req < host_ceiling_limits.fuel_cost_per_host_call) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/host_call_limits/fuel_cost_per_host_call",
                    "Requested WASM fuel_cost_per_host_call is below host limit",
                    json{{"requested", req},
                         {"limit", host_ceiling_limits.fuel_cost_per_host_call}});
            }
            if (req > WasmHostCallLimits::kMaxFuelCostPerCallHardCap) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/host_call_limits/fuel_cost_per_host_call",
                    "Requested WASM fuel_cost_per_host_call exceeds hard cap",
                    json{{"requested", req},
                         {"limit", WasmHostCallLimits::kMaxFuelCostPerCallHardCap}});
            }
            eff.fuel_cost_per_host_call = req;
        }
        try {
            validate_wasm_host_call_limits(eff);
        } catch (const std::exception& error) {
            throw ConfigDiagnosticException("P_WASM_INVALID_CONFIG", "/host_call_limits",
                                            error.what());
        }
        parsed.host_call_limits = eff;
    } else if (uses_host_bridge) {
        parsed.host_call_limits = host_ceiling_limits;
    }
    return parsed;
}

#if defined(NEOGRAPH_PROGRAM_HAS_WASM_NODES)

bool read_leb128_u32(const std::vector<std::uint8_t>& bytes,
                     std::size_t&                     pos,
                     std::size_t                      end,
                     std::uint32_t&                   out) {
    std::uint64_t value = 0;
    std::uint32_t shift = 0;
    for (int count = 0; count < 5; ++count) {
        if (pos >= end) return false;
        const std::uint8_t byte = bytes[pos++];
        value |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0) {
            if (value > std::numeric_limits<std::uint32_t>::max()) return false;
            out = static_cast<std::uint32_t>(value);
            return true;
        }
        shift += 7;
    }
    return false;
}

// Reject malformed headers, Start sections (section id 8), and oversized/invalid linear
// memories (section id 5) before WAMR loads/folds pages when `memory.grow` is absent.
void validate_wasm_binary_sections(const std::vector<std::uint8_t>& bytes,
                                   const WasmResourceLimits&        limits) {
    static constexpr std::array<std::uint8_t, 8> kMagicAndVersion{
        0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    if (bytes.size() < kMagicAndVersion.size() ||
        !std::equal(kMagicAndVersion.begin(), kMagicAndVersion.end(), bytes.begin())) {
        throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                        "Invalid WASM binary header (expected magic + version 1)");
    }
    std::size_t pos = kMagicAndVersion.size();
    while (pos < bytes.size()) {
        const std::uint8_t section_id = bytes[pos++];
        if (section_id > 12u) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "Invalid WASM section id");
        }
        std::uint32_t section_size = 0;
        if (!read_leb128_u32(bytes, pos, bytes.size(), section_size)) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "Truncated or invalid WASM section size");
        }
        if (static_cast<std::size_t>(section_size) > bytes.size() - pos) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "Truncated WASM section payload");
        }
        const std::size_t section_end = pos + static_cast<std::size_t>(section_size);
        if (section_id == 4u) {
            static constexpr std::uint32_t kMaxTables        = 4u;
            static constexpr std::uint32_t kMaxTableElements = 1024u;
            std::size_t                    tpos              = pos;
            std::uint32_t                  table_count       = 0;
            if (!read_leb128_u32(bytes, tpos, section_end, table_count)) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Truncated WASM table section count");
            }
            if (table_count > kMaxTables) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                    "WASM table count exceeds bounded table limit",
                    json{{"table_count", table_count}, {"limit", kMaxTables}});
            }
            for (std::uint32_t ti = 0; ti < table_count; ++ti) {
                if (tpos >= section_end) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM table entry");
                }
                const std::uint8_t elem_type = bytes[tpos++];
                if (elem_type != 0x70u) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Unsupported WASM table element type (only funcref allowed)");
                }
                if (tpos >= section_end) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM table limits flags");
                }
                const std::uint8_t flags = bytes[tpos++];
                if (flags == 0x00u) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM table must declare a bounded maximum element count");
                }
                if (flags != 0x01u) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Unsupported WASM table limits flags");
                }
                std::uint32_t init_elems = 0;
                if (!read_leb128_u32(bytes, tpos, section_end, init_elems)) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM table initial size");
                }
                if (init_elems > kMaxTableElements) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM table initial elements exceed bounded limit",
                        json{{"initial_elements", init_elems}, {"limit", kMaxTableElements}});
                }
                std::uint32_t max_elems = 0;
                if (!read_leb128_u32(bytes, tpos, section_end, max_elems) ||
                    max_elems < init_elems) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Invalid WASM table maximum size");
                }
                if (max_elems > kMaxTableElements) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM table maximum elements exceed bounded limit",
                        json{{"maximum_elements", max_elems}, {"limit", kMaxTableElements}});
                }
            }
            if (tpos != section_end) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Trailing bytes in WASM table section");
            }
        } else if (section_id == 9u) {
            static constexpr std::uint32_t kMaxElemSegments = 16u;
            static constexpr std::uint32_t kMaxTotalElems   = 1024u;
            std::size_t                    epos             = pos;
            std::uint32_t                  seg_count        = 0;
            if (!read_leb128_u32(bytes, epos, section_end, seg_count)) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Truncated WASM elem section count");
            }
            if (seg_count > kMaxElemSegments) {
                throw ConfigDiagnosticException(
                    "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                    "WASM elem segment count exceeds limit",
                    json{{"segment_count", seg_count}, {"limit", kMaxElemSegments}});
            }
            std::uint64_t total_elems = 0;
            for (std::uint32_t si = 0; si < seg_count; ++si) {
                std::uint32_t seg_flags = 0;
                if (!read_leb128_u32(bytes, epos, section_end, seg_flags)) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM elem segment flags");
                }
                if (seg_flags != 0x00u) {
                    throw ConfigDiagnosticException(
                        "P_WASM_INVALID_MODULE", "/wasm_base64",
                        "Only MVP active table-0 element segments are permitted");
                }
                // Parse constant i32 init expr: i32.const <sleb> end | global.get <uleb> end.
                if (epos >= section_end) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM elem offset expression");
                }
                const std::uint8_t op = bytes[epos++];
                std::uint32_t      imm_skip = 0;
                if (op != 0x41u && op != 0x23u) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Unsupported WASM elem offset expression");
                }
                // Skip signed/unsigned LEB128 immediate up to 5 bytes, then require 0x0B end.
                std::size_t leb_start = epos;
                bool        leb_ok    = false;
                while (epos < section_end && (epos - leb_start) < 5u) {
                    const std::uint8_t b = bytes[epos++];
                    if ((b & 0x80u) == 0u) {
                        leb_ok = true;
                        break;
                    }
                }
                (void)imm_skip;
                if (!leb_ok || epos >= section_end || bytes[epos++] != 0x0Bu) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Malformed WASM elem offset expression terminator");
                }
                std::uint32_t fn_count = 0;
                if (!read_leb128_u32(bytes, epos, section_end, fn_count)) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM elem function vector count");
                }
                if (fn_count > kMaxTotalElems || total_elems + fn_count > kMaxTotalElems) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM elem element count exceeds bounded limit",
                        json{{"total_elements", total_elems + fn_count}, {"limit", kMaxTotalElems}});
                }
                total_elems += fn_count;
                for (std::uint32_t fi = 0; fi < fn_count; ++fi) {
                    std::uint32_t fn_idx = 0;
                    if (!read_leb128_u32(bytes, epos, section_end, fn_idx)) {
                        throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                        "Truncated WASM elem function index");
                    }
                }
            }
            if (epos != section_end) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Trailing bytes in WASM elem section");
            }
        } else if (section_id == 5u) {
            std::size_t   mpos      = pos;
            std::uint32_t mem_count = 0;
            if (!read_leb128_u32(bytes, mpos, section_end, mem_count)) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Truncated WASM memory section count");
            }
            if (mem_count > 1u) {
                throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                "Multiple WASM linear memories are forbidden");
            }
            if (mem_count == 1u) {
                if (mpos >= section_end) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM memory limits flags");
                }
                const std::uint8_t flags = bytes[mpos++];
                if (flags != 0x00u && flags != 0x01u) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Unsupported WASM linear memory flags");
                }
                std::uint32_t init_pages = 0;
                if (!read_leb128_u32(bytes, mpos, section_end, init_pages)) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Truncated WASM memory initial page count");
                }
                const std::uint64_t init_bytes =
                    static_cast<std::uint64_t>(init_pages) * WasmResourceLimits::kPageBytes;
                if (init_bytes > limits.max_linear_memory_bytes) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM initial linear memory exceeds max_linear_memory_bytes",
                        json{{"initial_bytes", init_bytes},
                             {"limit", limits.max_linear_memory_bytes}});
                }
                if (flags == 0x01u) {
                    std::uint32_t max_pages = 0;
                    if (!read_leb128_u32(bytes, mpos, section_end, max_pages) ||
                        max_pages < init_pages) {
                        throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                        "Invalid WASM memory maximum page count");
                    }
                }
                if (mpos != section_end) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Trailing bytes in WASM memory section");
                }
            }
        } else if (section_id == 8u) {
            throw ConfigDiagnosticException(
                "P_WASM_START_SECTION_FORBIDDEN", "/wasm_base64",
                "WASM Start section (section id 8) is forbidden in pure sandboxed nodes");
        }
        pos = section_end;
    }
}

struct WasmHostInvocationContext {
    wasm_module_inst_t                                         inst                  = nullptr;
    wasm_memory_inst_t                                         mem_inst              = nullptr;
    WasmResourceLimits                                         limits;
    WasmHostCallLimits                                         host_limits;
    bool                                                       allow_artifact_handles = false;
    const std::unordered_map<std::string, WasmHostCapabilityPack>* authorized_packs = nullptr;
    WasmArtifactArena*                                         arena                 = nullptr;
    const graph::CancelToken*                                  cancel_token          = nullptr;
    std::uint32_t                                              host_calls_used       = 0;
    std::uint64_t                                              host_fuel_spent       = 0;
    bool                                                       cancelled             = false;
    std::optional<WasmTrapKind>                                pending_trap;
    std::string                                                pending_trap_detail;
};

constexpr std::int32_t kHostErrInvalidArg    = -1;
constexpr std::int32_t kHostErrNotFound      = -2;
constexpr std::int32_t kHostErrAccessDenied  = -3;
constexpr std::int32_t kHostErrBufTooSmall   = -4;
constexpr std::int32_t kHostErrLimitExceeded = -5;
constexpr std::int32_t kHostErrOpFailed      = -6;

void trap_host_invocation(wasm_exec_env_t        exec_env,
                          WasmHostInvocationContext* ctx,
                          WasmTrapKind           trap,
                          std::string            detail) noexcept {
    wasm_module_inst_t inst = ctx ? ctx->inst : wasm_runtime_get_module_inst(exec_env);
    if (ctx && !ctx->pending_trap) {
        ctx->pending_trap        = trap;
        ctx->pending_trap_detail = std::move(detail);
    }
    if (inst) {
        if (trap == WasmTrapKind::FuelExhausted) {
            wasm_runtime_set_exception(inst, "instruction limit exceeded");
        } else if (trap == WasmTrapKind::HostCapabilityDenied) {
            wasm_runtime_set_exception(inst, "host capability denied");
        } else {
            wasm_runtime_set_exception(inst, "neograph_host trap");
        }
    }
}

WasmHostInvocationContext* begin_host_call(wasm_exec_env_t exec_env,
                                           bool            require_handles,
                                           bool            require_invoke_op) noexcept {
    auto* ctx = static_cast<WasmHostInvocationContext*>(wasm_runtime_get_user_data(exec_env));
    if (!ctx || !ctx->inst || !ctx->mem_inst) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::HostCapabilityDenied,
                             "Host import calls are disallowed outside entry invocation");
        return nullptr;
    }
    if (ctx->cancel_token && ctx->cancel_token->is_cancelled()) {
        ctx->cancelled = true;
        wasm_runtime_set_exception(ctx->inst, "cancelled");
        return nullptr;
    }
    if (require_handles && !ctx->allow_artifact_handles) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::HostCapabilityDenied,
                             "Artifact handle host imports require allow_artifact_handles=true");
        return nullptr;
    }
    if (require_invoke_op && (!ctx->authorized_packs || ctx->authorized_packs->empty())) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::HostCapabilityDenied,
                             "invoke_op requires declared host_capabilities");
        return nullptr;
    }
    if (!ctx->arena) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::ArtifactAccessDenied,
                             "Run has no active WasmArtifactArena");
        return nullptr;
    }
    if (ctx->host_calls_used >= ctx->host_limits.max_host_calls_per_invocation) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::HostCallLimitExceeded,
                             "WASM invocation exceeded max_host_calls_per_invocation");
        return nullptr;
    }
    ++ctx->host_calls_used;
    const std::uint64_t cost = ctx->host_limits.fuel_cost_per_host_call;
    if (cost > ctx->limits.max_instruction_fuel ||
        ctx->host_fuel_spent > ctx->limits.max_instruction_fuel - cost) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::FuelExhausted,
                             "Host import calls exhausted WASM instruction fuel");
        return nullptr;
    }
    ctx->host_fuel_spent += cost;
    return ctx;
}

bool resolve_guest_memory(wasm_exec_env_t            exec_env,
                          WasmHostInvocationContext* ctx,
                          std::uint8_t**             out_base,
                          std::uint64_t*             out_bytes) noexcept {
    auto* base = static_cast<std::uint8_t*>(wasm_memory_get_base_address(ctx->mem_inst));
    const std::uint64_t mem_bytes =
        static_cast<std::uint64_t>(wasm_memory_get_cur_page_count(ctx->mem_inst)) *
        static_cast<std::uint64_t>(wasm_memory_get_bytes_per_page(ctx->mem_inst));
    if (mem_bytes > ctx->limits.max_linear_memory_bytes) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::MemoryLimitExceeded,
                             "Guest linear memory exceeded configured cap");
        return false;
    }
    if (!base) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::MemoryOutOfBounds,
                             "Guest linear memory base address is null");
        return false;
    }
    *out_base  = base;
    *out_bytes = mem_bytes;
    return true;
}

bool check_guest_range(wasm_exec_env_t            exec_env,
                       WasmHostInvocationContext* ctx,
                       std::int32_t               ptr,
                       std::int32_t               len,
                       std::uint8_t**             out_slice) noexcept {
    if (len < 0) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::MemoryOutOfBounds,
                             "Guest slice length is negative");
        return false;
    }
    std::uint8_t* base      = nullptr;
    std::uint64_t mem_bytes = 0;
    if (!resolve_guest_memory(exec_env, ctx, &base, &mem_bytes)) return false;
    const std::uint64_t uptr = static_cast<std::uint32_t>(ptr);
    const std::uint64_t ulen = static_cast<std::uint32_t>(len);
    if ((ulen > 0 && uptr == 0) || uptr > mem_bytes || ulen > mem_bytes - uptr) {
        trap_host_invocation(exec_env, ctx, WasmTrapKind::MemoryOutOfBounds,
                             "Guest memory slice out of bounds");
        return false;
    }
    if (out_slice) *out_slice = (ulen == 0) ? nullptr : (base + uptr);
    return true;
}

std::int32_t neograph_host_artifact_info(wasm_exec_env_t exec_env,
                                         std::int64_t    handle_id,
                                         std::int32_t    out_ptr,
                                         std::int32_t    out_cap) noexcept {
    auto* ctx = begin_host_call(exec_env, /*require_handles=*/true, /*require_invoke_op=*/false);
    if (!ctx) return kHostErrInvalidArg;
    try {
        if (out_cap < 0) return kHostErrInvalidArg;
        if (!check_guest_range(exec_env, ctx, out_ptr, out_cap, nullptr)) {
            return kHostErrInvalidArg;
        }
        if (handle_id <= 0) return kHostErrNotFound;
        auto pinned = ctx->arena->pin(WasmArtifactHandle{static_cast<std::uint64_t>(handle_id)});
        if (!pinned) return kHostErrNotFound;

        json info{
            {"handle", pinned->descriptor.handle.id},
            {"kind", std::string(to_string(pinned->descriptor.kind))},
            {"media_type", pinned->descriptor.media_type},
            {"byte_length", pinned->descriptor.byte_length},
            {"host_readable", pinned->descriptor.host_readable},
            {"device_only", pinned->descriptor.device_only},
            {"metadata", pinned->descriptor.metadata},
        };
        const std::string encoded = info.dump();
        if (encoded.size() > ctx->host_limits.max_host_result_bytes) {
            return kHostErrLimitExceeded;
        }
        if (encoded.size() > static_cast<std::size_t>(out_cap)) {
            return kHostErrBufTooSmall;
        }
        std::uint8_t* dst = nullptr;
        if (!check_guest_range(exec_env, ctx, out_ptr, static_cast<std::int32_t>(encoded.size()),
                               &dst)) {
            return kHostErrInvalidArg;
        }
        if (!encoded.empty()) {
            std::memcpy(dst, encoded.data(), encoded.size());
        }
        return static_cast<std::int32_t>(encoded.size());
    } catch (...) {
        return kHostErrOpFailed;
    }
}

std::int32_t neograph_host_artifact_read_slice(wasm_exec_env_t exec_env,
                                               std::int64_t    handle_id,
                                               std::int64_t    offset,
                                               std::int32_t    out_ptr,
                                               std::int32_t    out_cap) noexcept {
    auto* ctx = begin_host_call(exec_env, /*require_handles=*/true, /*require_invoke_op=*/false);
    if (!ctx) return kHostErrInvalidArg;
    try {
        if (offset < 0 || out_cap < 0) return kHostErrInvalidArg;
        if (!check_guest_range(exec_env, ctx, out_ptr, out_cap, nullptr)) {
            return kHostErrInvalidArg;
        }
        if (static_cast<std::size_t>(out_cap) > ctx->host_limits.max_slice_read_bytes) {
            return kHostErrLimitExceeded;
        }
        if (handle_id <= 0) return kHostErrNotFound;
        auto pinned = ctx->arena->pin(WasmArtifactHandle{static_cast<std::uint64_t>(handle_id)});
        if (!pinned) return kHostErrNotFound;
        if (pinned->descriptor.device_only || !pinned->descriptor.host_readable) {
            return kHostErrAccessDenied;
        }
        const std::uint64_t uoff = static_cast<std::uint64_t>(offset);
        if (uoff > pinned->descriptor.byte_length) return kHostErrInvalidArg;

        const std::size_t avail   = pinned->descriptor.byte_length - static_cast<std::size_t>(uoff);
        const std::size_t to_copy = std::min(avail, static_cast<std::size_t>(out_cap));
        if (to_copy > 0 && pinned->data != nullptr) {
            std::uint8_t* dst = nullptr;
            if (!check_guest_range(exec_env, ctx, out_ptr, static_cast<std::int32_t>(to_copy),
                                   &dst)) {
                return kHostErrInvalidArg;
            }
            std::memcpy(dst, static_cast<const std::uint8_t*>(pinned->data) + uoff, to_copy);
        }
        return static_cast<std::int32_t>(to_copy);
    } catch (...) {
        return kHostErrOpFailed;
    }
}

std::int32_t neograph_host_artifact_release(wasm_exec_env_t exec_env,
                                            std::int64_t    handle_id) noexcept {
    auto* ctx = begin_host_call(exec_env, /*require_handles=*/true, /*require_invoke_op=*/false);
    if (!ctx) return kHostErrInvalidArg;
    try {
        if (handle_id <= 0) return kHostErrNotFound;
        return ctx->arena->release(WasmArtifactHandle{static_cast<std::uint64_t>(handle_id)})
                   ? 0
                   : kHostErrNotFound;
    } catch (...) {
        return kHostErrOpFailed;
    }
}

std::int32_t neograph_host_invoke_op(wasm_exec_env_t exec_env,
                                     std::int32_t    cap_ptr,
                                     std::int32_t    cap_len,
                                     std::int32_t    op_ptr,
                                     std::int32_t    op_len,
                                     std::int32_t    args_ptr,
                                     std::int32_t    args_len,
                                     std::int32_t    out_ptr,
                                     std::int32_t    out_cap) noexcept {
    auto* ctx = begin_host_call(exec_env, /*require_handles=*/false, /*require_invoke_op=*/true);
    if (!ctx) return kHostErrInvalidArg;
    try {
        if (cap_len < 0 || op_len < 0 || args_len < 0 || out_cap < 0) {
            return kHostErrInvalidArg;
        }
        std::uint8_t* cap_raw  = nullptr;
        std::uint8_t* op_raw   = nullptr;
        std::uint8_t* args_raw = nullptr;
        if (!check_guest_range(exec_env, ctx, cap_ptr, cap_len, &cap_raw) ||
            !check_guest_range(exec_env, ctx, op_ptr, op_len, &op_raw) ||
            !check_guest_range(exec_env, ctx, args_ptr, args_len, &args_raw) ||
            !check_guest_range(exec_env, ctx, out_ptr, out_cap, nullptr)) {
            return kHostErrInvalidArg;
        }
        if (cap_len == 0 || cap_len > 256 || op_len == 0 || op_len > 256) {
            return kHostErrInvalidArg;
        }
        if (static_cast<std::size_t>(args_len) > ctx->host_limits.max_host_arg_bytes) {
            return kHostErrLimitExceeded;
        }
        const std::string cap_name(reinterpret_cast<const char*>(cap_raw),
                                   static_cast<std::size_t>(cap_len));
        const std::string op_name(reinterpret_cast<const char*>(op_raw),
                                  static_cast<std::size_t>(op_len));
        const std::string args_str =
            args_len > 0 ? std::string(reinterpret_cast<const char*>(args_raw),
                                       static_cast<std::size_t>(args_len))
                         : std::string("{}");
        if (cap_name.find('\0') != std::string::npos || op_name.find('\0') != std::string::npos ||
            args_str.find('\0') != std::string::npos) {
            return kHostErrInvalidArg;
        }
        try {
            neograph::detail::validate_utf8(cap_name);
            neograph::detail::validate_utf8(op_name);
            neograph::detail::validate_utf8(args_str);
        } catch (...) {
            return kHostErrInvalidArg;
        }

        const auto it = ctx->authorized_packs->find(cap_name);
        if (it == ctx->authorized_packs->end()) {
            trap_host_invocation(exec_env, ctx, WasmTrapKind::HostCapabilityDenied,
                                 "WASM invocation is not authorized for host capability '" +
                                     cap_name + "'");
            return kHostErrInvalidArg;
        }

        json args_json;
        try {
            args_json = neograph::detail::parse_json_strict(args_str);
        } catch (...) {
            return kHostErrInvalidArg;
        }

        const auto op_res =
            it->second.invoke(op_name, args_json, *ctx->arena, ctx->cancel_token,
                              ctx->host_limits.max_host_result_bytes);
        if (op_res.cancelled || (ctx->cancel_token && ctx->cancel_token->is_cancelled())) {
            ctx->cancelled = true;
            wasm_runtime_set_exception(ctx->inst, "cancelled");
            return kHostErrInvalidArg;
        }
        if (!op_res.ok) {
            if (op_res.error_message.find("max_host_result_bytes") != std::string::npos) {
                return kHostErrLimitExceeded;
            }
            return kHostErrOpFailed;
        }
        const std::string encoded =
            op_res.result_json.is_null() ? std::string("{}") : op_res.result_json.dump();
        if (encoded.size() > ctx->host_limits.max_host_result_bytes) {
            return kHostErrLimitExceeded;
        }
        if (encoded.size() > static_cast<std::size_t>(out_cap)) {
            return kHostErrBufTooSmall;
        }
        std::uint8_t* dst = nullptr;
        if (!check_guest_range(exec_env, ctx, out_ptr, static_cast<std::int32_t>(encoded.size()),
                               &dst)) {
            return kHostErrInvalidArg;
        }
        if (!encoded.empty()) {
            std::memcpy(dst, encoded.data(), encoded.size());
        }
        return static_cast<std::int32_t>(encoded.size());
    } catch (...) {
        return kHostErrOpFailed;
    }
}

NativeSymbol kNeographHostSymbols[] = {
    {"artifact_info", reinterpret_cast<void*>(&neograph_host_artifact_info), "(Iii)i", nullptr},
    {"artifact_read_slice", reinterpret_cast<void*>(&neograph_host_artifact_read_slice),
     "(IIii)i", nullptr},
    {"artifact_release", reinterpret_cast<void*>(&neograph_host_artifact_release), "(I)i",
     nullptr},
    {"invoke_op", reinterpret_cast<void*>(&neograph_host_invoke_op), "(iiiiiiii)i", nullptr},
};

void ensure_wamr_initialized() {
    static std::once_flag init_once;
    static bool           init_ok = false;
    std::call_once(init_once, []() {
        RuntimeInitArgs init_args{};
        init_args.mem_alloc_type = Alloc_With_System_Allocator;
        init_args.running_mode   = Mode_Interp;
        if (!wasm_runtime_full_init(&init_args)) {
            init_ok = false;
            return;
        }
        init_ok = wasm_runtime_register_natives(
            "neograph_host", kNeographHostSymbols,
            static_cast<std::uint32_t>(std::size(kNeographHostSymbols)));
    });
    if (!init_ok) {
        throw WasmExecutionError(WasmTrapKind::RuntimeUnavailable,
                                 "Failed to initialize WAMR runtime");
    }
}

struct WamrThreadEnvGuard {
    bool owns_env = false;

    WamrThreadEnvGuard() {
        if (!wasm_runtime_thread_env_inited()) {
            owns_env = wasm_runtime_init_thread_env();
        }
    }
    ~WamrThreadEnvGuard() {
        if (owns_env && wasm_runtime_thread_env_inited()) {
            wasm_runtime_destroy_thread_env();
        }
    }
    WamrThreadEnvGuard(const WamrThreadEnvGuard&)            = delete;
    WamrThreadEnvGuard& operator=(const WamrThreadEnvGuard&) = delete;
};

void ensure_wamr_thread_env() {
    ensure_wamr_initialized();
    thread_local WamrThreadEnvGuard thread_env;
    if (!wasm_runtime_thread_env_inited()) {
        throw WasmExecutionError(WasmTrapKind::RuntimeUnavailable,
                                 "Failed to initialize WAMR thread environment");
    }
}

WasmTrapKind classify_wamr_exception(std::string_view exc) noexcept {
    if (exc.find("instruction limit exceeded") != std::string_view::npos) {
        return WasmTrapKind::FuelExhausted;
    }
    if (exc.find("host capability denied") != std::string_view::npos) {
        return WasmTrapKind::HostCapabilityDenied;
    }
    if (exc.find("out of bounds memory access") != std::string_view::npos) {
        return WasmTrapKind::MemoryOutOfBounds;
    }
    if (exc.find("stack overflow") != std::string_view::npos) {
        return WasmTrapKind::StackOverflow;
    }
    return WasmTrapKind::GuestTrap;
}

class CompiledWasmModule final {
public:
    CompiledWasmModule(std::vector<std::uint8_t>                              wasm_bytes,
                       std::string                                            entry_export,
                       WasmResourceLimits                                     limits,
                       bool                                                   allow_artifact_handles,
                       std::unordered_map<std::string, WasmHostCapabilityPack> authorized_packs,
                       WasmHostCallLimits                                     host_limits)
        : bytes_(std::move(wasm_bytes)),
          entry_export_(std::move(entry_export)),
          limits_(limits),
          allow_artifact_handles_(allow_artifact_handles),
          authorized_packs_(std::move(authorized_packs)),
          host_limits_(host_limits) {
        validate_wasm_resource_limits(limits_);
        validate_wasm_host_call_limits(host_limits_);
        validate_wasm_binary_sections(bytes_, limits_);
        ensure_wamr_thread_env();

        std::array<char, 256> error_buf{};
        // WAMR keeps interior pointers into `bytes_.data()` for the lifetime of `module_`.
        // `bytes_` must remain immutable until AFTER `wasm_runtime_unload(module_)`.
        module_ = wasm_runtime_load(bytes_.data(), static_cast<std::uint32_t>(bytes_.size()),
                                    error_buf.data(), static_cast<std::uint32_t>(error_buf.size()));
        if (!module_) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            std::string("WASM module failed validation: ") +
                                                error_buf.data());
        }

        try {
            validate_module_abi();
        } catch (...) {
            wasm_runtime_unload(module_);
            module_ = nullptr;
            throw;
        }
    }

    ~CompiledWasmModule() {
        if (module_) {
            wasm_runtime_unload(module_);
            module_ = nullptr;
        }
    }

    CompiledWasmModule(const CompiledWasmModule&)            = delete;
    CompiledWasmModule& operator=(const CompiledWasmModule&) = delete;

    std::string invoke(std::string_view          input_json,
                       const graph::CancelToken* cancel_token,
                       WasmArtifactArena*        arena = nullptr) const {
        if (cancel_token && cancel_token->is_cancelled()) {
            throw graph::CancelledException("WASM node execution cancelled");
        }
        if (input_json.size() > limits_.max_input_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::InputTooLarge,
                "Serialized input (" + std::to_string(input_json.size()) +
                    " bytes) exceeds max_input_bytes (" +
                    std::to_string(limits_.max_input_bytes) + ")");
        }

        ensure_wamr_thread_env();

        InstantiationArgs args{};
        args.default_stack_size     = static_cast<std::uint32_t>(limits_.max_stack_bytes);
        args.host_managed_heap_size = 0;
        const std::uint32_t limit_pages = static_cast<std::uint32_t>(
            limits_.max_linear_memory_bytes / WasmResourceLimits::kPageBytes);
        if (module_max_pages_ > 0 && limit_pages < module_max_pages_) {
            args.max_memory_pages = std::max(limit_pages, module_init_pages_);
        } else {
            args.max_memory_pages = 0;
        }

        std::array<char, 256> error_buf{};
        wasm_module_inst_t inst = wasm_runtime_instantiate_ex(
            module_, &args, error_buf.data(), static_cast<std::uint32_t>(error_buf.size()));
        if (!inst) {
            const std::string err_str(error_buf.data());
            const auto        kind =
                err_str.find("memory") != std::string::npos
                    ? WasmTrapKind::MemoryLimitExceeded
                    : WasmTrapKind::GuestTrap;
            throw WasmExecutionError(kind, "WASM instantiation failed: " + err_str);
        }

        struct InstGuard {
            wasm_module_inst_t ptr = nullptr;
            ~InstGuard() {
                if (ptr) wasm_runtime_deinstantiate(ptr);
            }
        } inst_guard{inst};

        wasm_exec_env_t exec_env = wasm_runtime_create_exec_env(
            inst, static_cast<std::uint32_t>(limits_.max_stack_bytes));
        if (!exec_env) {
            throw WasmExecutionError(WasmTrapKind::GuestTrap,
                                     "Failed to create WAMR execution environment");
        }

        struct ExecEnvGuard {
            wasm_exec_env_t ptr = nullptr;
            ~ExecEnvGuard() {
                if (ptr) wasm_runtime_destroy_exec_env(ptr);
            }
        } exec_guard{exec_env};

#if defined(__SANITIZE_ADDRESS__)
        // ASan FakeStack (detect_stack_use_after_return) places local stack frames outside
        // the pthread stack range, triggering false WAMR native_stack_boundary checks.
        wasm_runtime_set_native_stack_boundary(
            exec_env, reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(1)));
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
        wasm_runtime_set_native_stack_boundary(
            exec_env, reinterpret_cast<std::uint8_t*>(static_cast<std::uintptr_t>(1)));
#endif
#endif

        wasm_function_inst_t alloc_fn = wasm_runtime_lookup_function(inst, "alloc");
        wasm_function_inst_t entry_fn =
            wasm_runtime_lookup_function(inst, entry_export_.c_str());
        wasm_memory_inst_t mem_inst = wasm_runtime_lookup_memory(inst, "memory");
        if (!alloc_fn || !entry_fn || !mem_inst) {
            throw WasmExecutionError(WasmTrapKind::GuestTrap,
                                     "Required WASM ABI export missing at instantiation");
        }

        const int fuel_limit = static_cast<int>(limits_.max_instruction_fuel);
        // WAMR 2.4.6 copies `exec_env->instructions_to_execute` into a function-local counter
        // without writing remaining instructions back on return; arm both `alloc` and
        // `entry_export` explicitly so neither call can loop unboundedly.
        wasm_runtime_set_instruction_count_limit(exec_env, fuel_limit);

        // Ensure alloc() runs with no host import context attached.
        wasm_runtime_set_user_data(exec_env, nullptr);
        wasm_val_t alloc_arg{};
        alloc_arg.kind   = WASM_I32;
        alloc_arg.of.i32 = static_cast<std::int32_t>(static_cast<std::uint32_t>(input_json.size()));
        wasm_val_t alloc_res{};
        if (!wasm_runtime_call_wasm_a(exec_env, alloc_fn, 1, &alloc_res, 1, &alloc_arg)) {
            const char* exc = wasm_runtime_get_exception(inst);
            const std::string msg = exc ? exc : "alloc trapped";
            wasm_runtime_clear_exception(inst);
            throw WasmExecutionError(classify_wamr_exception(msg), msg);
        }

        const std::uint32_t in_ptr = static_cast<std::uint32_t>(alloc_res.of.i32);
        auto*               mem_base = static_cast<std::uint8_t*>(wasm_memory_get_base_address(mem_inst));
        const std::uint64_t mem_bytes =
            static_cast<std::uint64_t>(wasm_memory_get_cur_page_count(mem_inst)) *
            static_cast<std::uint64_t>(wasm_memory_get_bytes_per_page(mem_inst));
        if (mem_bytes > limits_.max_linear_memory_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::MemoryLimitExceeded,
                "Guest linear memory exceeded configured cap");
        }
        if (!mem_base || (input_json.size() > 0 && in_ptr == 0) ||
            static_cast<std::uint64_t>(in_ptr) + static_cast<std::uint64_t>(input_json.size()) >
                mem_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::MemoryOutOfBounds,
                "Guest alloc() returned out-of-bounds pointer for input payload");
        }
        if (!input_json.empty()) {
            std::memcpy(mem_base + in_ptr, input_json.data(), input_json.size());
        }

        if (cancel_token && cancel_token->is_cancelled()) {
            throw graph::CancelledException("WASM node execution cancelled");
        }

        WasmHostInvocationContext host_ctx;
        host_ctx.inst                   = inst;
        host_ctx.mem_inst               = mem_inst;
        host_ctx.limits                 = limits_;
        host_ctx.host_limits            = host_limits_;
        host_ctx.allow_artifact_handles = allow_artifact_handles_;
        host_ctx.authorized_packs       = &authorized_packs_;
        host_ctx.arena                  = arena;
        host_ctx.cancel_token           = cancel_token;

        struct UserDataGuard {
            wasm_exec_env_t env = nullptr;
            explicit UserDataGuard(wasm_exec_env_t e, void* ptr) noexcept : env(e) {
                wasm_runtime_set_user_data(env, ptr);
            }
            ~UserDataGuard() {
                if (env) wasm_runtime_set_user_data(env, nullptr);
            }
        } user_data_guard(exec_env, &host_ctx);

        wasm_runtime_set_instruction_count_limit(exec_env, fuel_limit);
        std::array<wasm_val_t, 2> entry_args{};
        entry_args[0].kind   = WASM_I32;
        entry_args[0].of.i32 = static_cast<std::int32_t>(in_ptr);
        entry_args[1].kind   = WASM_I32;
        entry_args[1].of.i32 =
            static_cast<std::int32_t>(static_cast<std::uint32_t>(input_json.size()));
        wasm_val_t entry_res{};
        if (!wasm_runtime_call_wasm_a(exec_env, entry_fn, 1, &entry_res, 2, entry_args.data())) {
            const char* exc = wasm_runtime_get_exception(inst);
            const std::string msg = exc ? exc : "entry function trapped";
            wasm_runtime_clear_exception(inst);
            if (host_ctx.cancelled || (cancel_token && cancel_token->is_cancelled())) {
                throw graph::CancelledException("WASM node execution cancelled");
            }
            if (host_ctx.pending_trap) {
                throw WasmExecutionError(*host_ctx.pending_trap, host_ctx.pending_trap_detail);
            }
            throw WasmExecutionError(classify_wamr_exception(msg), msg);
        }
        if (host_ctx.cancelled || (cancel_token && cancel_token->is_cancelled())) {
            throw graph::CancelledException("WASM node execution cancelled");
        }

        const std::uint64_t packed = static_cast<std::uint64_t>(entry_res.of.i64);
        const std::uint32_t out_ptr = static_cast<std::uint32_t>(packed >> 32u);
        const std::uint32_t out_len = static_cast<std::uint32_t>(packed & 0xFFFFFFFFu);

        if (out_len > limits_.max_output_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::OutputTooLarge,
                "Guest output (" + std::to_string(out_len) +
                    " bytes) exceeds max_output_bytes (" +
                    std::to_string(limits_.max_output_bytes) + ")");
        }

        // Re-read linear memory base & page count in case guest executed memory.grow.
        mem_base = static_cast<std::uint8_t*>(wasm_memory_get_base_address(mem_inst));
        const std::uint64_t post_mem_bytes =
            static_cast<std::uint64_t>(wasm_memory_get_cur_page_count(mem_inst)) *
            static_cast<std::uint64_t>(wasm_memory_get_bytes_per_page(mem_inst));
        if (post_mem_bytes > limits_.max_linear_memory_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::MemoryLimitExceeded,
                "Guest linear memory exceeded configured cap");
        }
        if (!mem_base || (out_len > 0 && out_ptr == 0) ||
            static_cast<std::uint64_t>(out_ptr) + static_cast<std::uint64_t>(out_len) >
                post_mem_bytes) {
            throw WasmExecutionError(
                WasmTrapKind::MemoryOutOfBounds,
                "Guest returned out-of-bounds output buffer slice");
        }

        return std::string(reinterpret_cast<const char*>(mem_base + out_ptr), out_len);
    }

private:
    static bool matches_signature(wasm_func_type_t                      ft,
                                  std::initializer_list<wasm_valkind_t> params,
                                  wasm_valkind_t                        result) noexcept {
        if (!ft) return false;
        if (wasm_func_type_get_param_count(ft) != params.size()) return false;
        if (wasm_func_type_get_result_count(ft) != 1) return false;
        if (wasm_func_type_get_result_valkind(ft, 0) != result) return false;
        std::uint32_t idx = 0;
        for (const auto expected : params) {
            if (wasm_func_type_get_param_valkind(ft, idx++) != expected) return false;
        }
        return true;
    }

    void validate_module_abi() {
        const bool allow_host_imports = allow_artifact_handles_ || !authorized_packs_.empty();
        const std::int32_t import_count = wasm_runtime_get_import_count(module_);
        if (import_count != 0) {
            if (!allow_host_imports) {
                std::string detail =
                    "WASM module must have zero imports (WASI/ambient imports are forbidden)";
                if (import_count > 0) {
                    wasm_import_t first{};
                    wasm_runtime_get_import_type(module_, 0, &first);
                    if (first.module_name && first.name) {
                        detail += std::string(": found '") + first.module_name + "." +
                                  first.name + "'";
                    }
                }
                throw ConfigDiagnosticException("P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                                                detail);
            }
            for (std::int32_t i = 0; i < import_count; ++i) {
                wasm_import_t imp{};
                wasm_runtime_get_import_type(module_, i, &imp);
                const std::string_view mod_name = imp.module_name ? imp.module_name : "";
                const std::string_view sym_name = imp.name ? imp.name : "";
                if (imp.kind != WASM_IMPORT_EXPORT_KIND_FUNC || mod_name != "neograph_host" ||
                    !imp.linked) {
                    throw ConfigDiagnosticException(
                        "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                        "Unsupported or unlinked WASM import '" + std::string(mod_name) + "." +
                            std::string(sym_name) +
                            "' (only authorized 'neograph_host' function imports are allowed)");
                }
                if (sym_name == "artifact_info") {
                    if (!allow_artifact_handles_ ||
                        !matches_signature(imp.u.func_type, {WASM_I64, WASM_I32, WASM_I32},
                                           WASM_I32)) {
                        throw ConfigDiagnosticException(
                            "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                            "WASM import 'neograph_host.artifact_info' requires "
                            "allow_artifact_handles=true and signature (i64, i32, i32) -> i32");
                    }
                } else if (sym_name == "artifact_read_slice") {
                    if (!allow_artifact_handles_ ||
                        !matches_signature(imp.u.func_type,
                                           {WASM_I64, WASM_I64, WASM_I32, WASM_I32}, WASM_I32)) {
                        throw ConfigDiagnosticException(
                            "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                            "WASM import 'neograph_host.artifact_read_slice' requires "
                            "allow_artifact_handles=true and signature (i64, i64, i32, i32) -> i32");
                    }
                } else if (sym_name == "artifact_release") {
                    if (!allow_artifact_handles_ ||
                        !matches_signature(imp.u.func_type, {WASM_I64}, WASM_I32)) {
                        throw ConfigDiagnosticException(
                            "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                            "WASM import 'neograph_host.artifact_release' requires "
                            "allow_artifact_handles=true and signature (i64) -> i32");
                    }
                } else if (sym_name == "invoke_op") {
                    if (authorized_packs_.empty() ||
                        !matches_signature(imp.u.func_type,
                                           {WASM_I32, WASM_I32, WASM_I32, WASM_I32, WASM_I32,
                                            WASM_I32, WASM_I32, WASM_I32},
                                           WASM_I32)) {
                        throw ConfigDiagnosticException(
                            "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                            "WASM import 'neograph_host.invoke_op' requires declared "
                            "host_capabilities and signature (i32 x 8) -> i32");
                    }
                } else {
                    throw ConfigDiagnosticException(
                        "P_WASM_UNSUPPORTED_IMPORT", "/wasm_base64",
                        "Unknown 'neograph_host' import symbol '" + std::string(sym_name) + "'");
                }
            }
        }

        const std::int32_t export_count = wasm_runtime_get_export_count(module_);
        if (export_count <= 0) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "WASM module exports neither memory nor ABI functions");
        }

        bool found_memory = false;
        bool found_alloc  = false;
        bool found_entry  = false;

        for (std::int32_t i = 0; i < export_count; ++i) {
            wasm_export_t exp{};
            wasm_runtime_get_export_type(module_, i, &exp);
            if (!exp.name) continue;
            const std::string_view name(exp.name);
            if (name == "memory") {
                if (exp.kind != WASM_IMPORT_EXPORT_KIND_MEMORY) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Export 'memory' must be a WASM memory");
                }
                if (wasm_memory_type_get_shared(exp.u.memory_type)) {
                    throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                                    "Shared WASM memory is forbidden");
                }
                const std::uint64_t init_bytes =
                    static_cast<std::uint64_t>(
                        wasm_memory_type_get_init_page_count(exp.u.memory_type)) *
                    WasmResourceLimits::kPageBytes;
                if (init_bytes > limits_.max_linear_memory_bytes) {
                    throw ConfigDiagnosticException(
                        "P_WASM_LIMIT_EXCEEDED", "/wasm_base64",
                        "WASM initial linear memory exceeds max_linear_memory_bytes",
                        json{{"initial_bytes", init_bytes},
                             {"limit", limits_.max_linear_memory_bytes}});
                }
                module_init_pages_ = wasm_memory_type_get_init_page_count(exp.u.memory_type);
                module_max_pages_  = wasm_memory_type_get_max_page_count(exp.u.memory_type);
                found_memory       = true;
            } else if (name == "alloc") {
                if (exp.kind != WASM_IMPORT_EXPORT_KIND_FUNC ||
                    wasm_func_type_get_param_count(exp.u.func_type) != 1 ||
                    wasm_func_type_get_param_valkind(exp.u.func_type, 0) != WASM_I32 ||
                    wasm_func_type_get_result_count(exp.u.func_type) != 1 ||
                    wasm_func_type_get_result_valkind(exp.u.func_type, 0) != WASM_I32) {
                    throw ConfigDiagnosticException(
                        "P_WASM_INVALID_MODULE", "/wasm_base64",
                        "Export 'alloc' must have signature (i32) -> i32");
                }
                found_alloc = true;
            } else if (name == entry_export_) {
                if (exp.kind != WASM_IMPORT_EXPORT_KIND_FUNC ||
                    wasm_func_type_get_param_count(exp.u.func_type) != 2 ||
                    wasm_func_type_get_param_valkind(exp.u.func_type, 0) != WASM_I32 ||
                    wasm_func_type_get_param_valkind(exp.u.func_type, 1) != WASM_I32 ||
                    wasm_func_type_get_result_count(exp.u.func_type) != 1 ||
                    wasm_func_type_get_result_valkind(exp.u.func_type, 0) != WASM_I64) {
                    throw ConfigDiagnosticException(
                        "P_WASM_INVALID_MODULE", "/entry_export",
                        "Entry export '" + entry_export_ + "' must have signature (i32, i32) -> i64");
                }
                found_entry = true;
            }
        }

        if (!found_memory) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "WASM module must export linear memory named 'memory'");
        }
        if (!found_alloc) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/wasm_base64",
                                            "WASM module must export 'alloc: (i32) -> i32'");
        }
        if (!found_entry) {
            throw ConfigDiagnosticException("P_WASM_INVALID_MODULE", "/entry_export",
                                            "WASM module does not export entry function '" +
                                                entry_export_ + "'");
        }
    }

    std::vector<std::uint8_t>                              bytes_;
    std::string                                            entry_export_;
    WasmResourceLimits                                     limits_;
    bool                                                   allow_artifact_handles_ = false;
    std::unordered_map<std::string, WasmHostCapabilityPack> authorized_packs_;
    WasmHostCallLimits                                     host_limits_;
    std::uint32_t                                          module_init_pages_ = 0;
    std::uint32_t                                          module_max_pages_  = 0;
    wasm_module_t                                          module_            = nullptr;
};

#else

class CompiledWasmModule final {
public:
    CompiledWasmModule(std::vector<std::uint8_t>,
                       std::string,
                       WasmResourceLimits,
                       bool,
                       std::unordered_map<std::string, WasmHostCapabilityPack>,
                       WasmHostCallLimits) {
        throw ConfigDiagnosticException(
            "P_WASM_RUNTIME_UNAVAILABLE", "/wasm_base64",
            "NeoGraph was built without WAMR WASM custom node support (NEOGRAPH_BUILD_WASM_NODES=OFF)");
    }

    std::string invoke(std::string_view,
                       const graph::CancelToken*,
                       WasmArtifactArena* = nullptr) const {
        throw WasmExecutionError(
            WasmTrapKind::RuntimeUnavailable,
            "NeoGraph was built without WAMR WASM custom node support");
    }
};

#endif

std::string build_wasm_input_json(const graph::GraphState&                       state,
                                  const std::optional<std::vector<std::string>>& reads,
                                  const std::optional<json>&                     params,
                                  std::optional<std::string_view>                node_name) {
    json channels = json::object();
    if (reads) {
        for (const auto& ch : *reads) {
            if (state.has_channel(ch)) {
                channels[ch] = state.get(ch);
            }
        }
    } else {
        for (const auto& ch : state.channel_names()) {
            channels[ch] = state.get(ch);
        }
    }
    json payload{{"channels", std::move(channels)}};
    if (params) payload["params"] = *params;
    if (node_name) payload["node"] = std::string(*node_name);
    return neograph::detail::canonical_json_bytes(payload);
}

std::vector<graph::ChannelWrite> parse_wasm_node_output(
    std::string_view                        raw_bytes,
    const std::optional<std::set<std::string>>& allowed_writes) {
    json parsed;
    try {
        parsed = neograph::detail::parse_json_strict(raw_bytes);
    } catch (const std::exception& error) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 std::string("Guest output is not valid strict JSON: ") +
                                     error.what());
    }
    if (!parsed.is_object()) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 "Guest output must be a JSON object");
    }
    try {
        neograph::detail::reject_unknown_fields(parsed, "core.wasm_node output", {"writes"});
    } catch (const std::exception& error) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput, error.what());
    }
    if (!parsed.contains("writes")) {
        return {};
    }

    std::vector<graph::ChannelWrite> writes;
    const auto check_allowed = [&](const std::string& channel) {
        if (channel.empty()) {
            throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                     "WASM write channel name must not be empty");
        }
        try {
            neograph::detail::validate_utf8(channel);
        } catch (const std::exception& error) {
            throw WasmExecutionError(WasmTrapKind::InvalidOutput, error.what());
        }
        if (allowed_writes && !allowed_writes->count(channel)) {
            throw WasmExecutionError(
                WasmTrapKind::DisallowedChannelWrite,
                "WASM node attempted write to undeclared channel '" + channel + "'");
        }
    };

    const auto& encoded_writes = parsed["writes"];
    if (encoded_writes.is_object()) {
        std::vector<std::string> keys;
        keys.reserve(encoded_writes.size());
        for (const auto& [k, v] : encoded_writes.items()) {
            (void)v;
            keys.push_back(k);
        }
        std::sort(keys.begin(), keys.end());
        for (const auto& ch : keys) {
            check_allowed(ch);
            writes.push_back(graph::ChannelWrite{
                ch, neograph::detail::owned_json_copy(encoded_writes[ch]),
                graph::ChannelWrite::Mode::Reduce, {}});
        }
        return writes;
    }

    if (encoded_writes.is_array()) {
        for (const auto& item : encoded_writes) {
            if (!item.is_object()) {
                throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                         "WASM writes array entries must be objects");
            }
            try {
                neograph::detail::reject_unknown_fields(item, "WASM write entry",
                                                        {"channel", "value", "mode"});
            } catch (const std::exception& error) {
                throw WasmExecutionError(WasmTrapKind::InvalidOutput, error.what());
            }
            if (!item.contains("channel") || !item["channel"].is_string() ||
                !item.contains("value")) {
                throw WasmExecutionError(
                    WasmTrapKind::InvalidOutput,
                    "WASM write entry requires string 'channel' and 'value'");
            }
            const auto ch = item["channel"].get<std::string>();
            check_allowed(ch);
            auto mode = graph::ChannelWrite::Mode::Reduce;
            if (item.contains("mode")) {
                if (!item["mode"].is_string()) {
                    throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                             "WASM write entry 'mode' must be a string");
                }
                const auto mode_str = item["mode"].get<std::string>();
                if (mode_str == "reduce") mode = graph::ChannelWrite::Mode::Reduce;
                else if (mode_str == "overwrite") mode = graph::ChannelWrite::Mode::Overwrite;
                else {
                    throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                             "Unknown WASM write mode: " + mode_str);
                }
            }
            writes.push_back(graph::ChannelWrite{
                ch, neograph::detail::owned_json_copy(item["value"]), mode, {}});
        }
        return writes;
    }

    throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                             "WASM output 'writes' must be an object or array");
}

std::string parse_wasm_condition_output(std::string_view raw_bytes) {
    json parsed;
    try {
        parsed = neograph::detail::parse_json_strict(raw_bytes);
    } catch (const std::exception& error) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 std::string("Guest condition output is not valid strict JSON: ") +
                                     error.what());
    }
    if (!parsed.is_object()) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 "Guest condition output must be a JSON object");
    }
    try {
        neograph::detail::reject_unknown_fields(parsed, "core.wasm_condition output", {"route"});
    } catch (const std::exception& error) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput, error.what());
    }
    if (!parsed.contains("route") || !parsed["route"].is_string()) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 "Guest condition output requires string 'route'");
    }
    const auto route = parsed["route"].get<std::string>();
    if (route.empty()) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput,
                                 "Guest condition output 'route' must not be empty");
    }
    try {
        neograph::detail::validate_utf8(route);
    } catch (const std::exception& error) {
        throw WasmExecutionError(WasmTrapKind::InvalidOutput, error.what());
    }
    return route;
}

class WasmGraphNode final : public graph::GraphNode {
public:
    WasmGraphNode(std::string                             name,
                  std::shared_ptr<const CompiledWasmModule> module,
                  std::optional<std::vector<std::string>> reads,
                  std::optional<std::set<std::string>>    allowed_writes,
                  std::optional<json>                     params)
        : name_(std::move(name)),
          module_(std::move(module)),
          reads_(std::move(reads)),
          allowed_writes_(std::move(allowed_writes)),
          params_(std::move(params)) {}

    asio::awaitable<graph::NodeOutput> run(graph::NodeInput in) override {
        const std::string input_bytes =
            build_wasm_input_json(in.state, reads_, params_, name_);
        auto              arena = std::static_pointer_cast<WasmArtifactArena>(in.ctx.artifact_arena);
        const std::string raw_output =
            module_->invoke(input_bytes, in.ctx.cancel_token.get(), arena.get());
        auto writes = parse_wasm_node_output(raw_output, allowed_writes_);
        co_return graph::NodeOutput(std::move(writes));
    }

    std::string get_name() const override { return name_; }

private:
    std::string                               name_;
    std::shared_ptr<const CompiledWasmModule> module_;
    std::optional<std::vector<std::string>>   reads_;
    std::optional<std::set<std::string>>      allowed_writes_;
    std::optional<json>                       params_;
};

std::string unescape_pointer_token(std::string_view token) {
    std::string out;
    out.reserve(token.size());
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (token[i] == '~' && i + 1u < token.size()) {
            if (token[i + 1u] == '1') {
                out.push_back('/');
                ++i;
                continue;
            }
            if (token[i + 1u] == '0') {
                out.push_back('~');
                ++i;
                continue;
            }
        }
        out.push_back(token[i]);
    }
    return out;
}

thread_local const ScopedWasmLimitsOverride* g_wasm_limits_override = nullptr;

}  // namespace

ScopedWasmLimitsOverride::ScopedWasmLimitsOverride(const std::vector<SealedWasmArtifact>& artifacts,
                                                   const graph::TopologySpec&             topology)
    : previous_(g_wasm_limits_override) {
    for (const auto& artifact : artifacts) {
        if (artifact.role == WasmArtifactRole::Node) {
            constexpr std::string_view kPrefix = "/nodes/";
            if (artifact.target_path.rfind(kPrefix, 0) != 0) continue;
            auto node_name = unescape_pointer_token(
                std::string_view(artifact.target_path).substr(kPrefix.size()));
            auto [it, inserted] = node_limits_.emplace(std::move(node_name), artifact.resource_limits);
            if (!inserted) {
                it->second = intersect_limits(it->second, artifact.resource_limits);
            }
            if (artifact.host_call_limits) {
                auto key = unescape_pointer_token(
                    std::string_view(artifact.target_path).substr(kPrefix.size()));
                auto [hit, hinserted] =
                    node_host_limits_.emplace(std::move(key), *artifact.host_call_limits);
                if (!hinserted) {
                    hit->second = intersect_host_limits(hit->second, *artifact.host_call_limits);
                }
            }
        } else if (artifact.role == WasmArtifactRole::Condition) {
            constexpr std::string_view kPrefix = "/conditional_edges/";
            if (artifact.target_path.rfind(kPrefix, 0) != 0) continue;
            const std::string_view idx_sv =
                std::string_view(artifact.target_path).substr(kPrefix.size());
            std::size_t idx = 0;
            bool        ok  = !idx_sv.empty();
            for (const char ch : idx_sv) {
                if (ch < '0' || ch > '9') {
                    ok = false;
                    break;
                }
                idx = idx * 10u + static_cast<std::size_t>(ch - '0');
            }
            if (!ok || idx >= topology.conditional_edges.size() ||
                !topology.conditional_edges[idx].config.has_value()) {
                continue;
            }
            auto key = neograph::detail::canonical_json_bytes(*topology.conditional_edges[idx].config);
            auto [it, inserted] =
                condition_limits_.emplace(key, artifact.resource_limits);
            if (!inserted) {
                it->second = intersect_limits(it->second, artifact.resource_limits);
            }
            if (artifact.host_call_limits) {
                auto [hit, hinserted] =
                    condition_host_limits_.emplace(std::move(key), *artifact.host_call_limits);
                if (!hinserted) {
                    hit->second = intersect_host_limits(hit->second, *artifact.host_call_limits);
                }
            }
        }
    }
    g_wasm_limits_override = this;
}

ScopedWasmLimitsOverride::~ScopedWasmLimitsOverride() {
    g_wasm_limits_override = previous_;
}

std::optional<WasmResourceLimits> ScopedWasmLimitsOverride::find_node_limits(
    std::string_view node_name) const {
    const auto it = node_limits_.find(std::string(node_name));
    if (it == node_limits_.end()) return std::nullopt;
    return it->second;
}

std::optional<WasmResourceLimits> ScopedWasmLimitsOverride::find_condition_limits(
    const json& config) const {
    if (condition_limits_.empty()) return std::nullopt;
    const auto it = condition_limits_.find(neograph::detail::canonical_json_bytes(config));
    if (it == condition_limits_.end()) return std::nullopt;
    return it->second;
}

std::optional<WasmHostCallLimits> ScopedWasmLimitsOverride::find_node_host_limits(
    std::string_view node_name) const {
    const auto it = node_host_limits_.find(std::string(node_name));
    if (it == node_host_limits_.end()) return std::nullopt;
    return it->second;
}

std::optional<WasmHostCallLimits> ScopedWasmLimitsOverride::find_condition_host_limits(
    const json& config) const {
    if (condition_host_limits_.empty()) return std::nullopt;
    const auto it = condition_host_limits_.find(neograph::detail::canonical_json_bytes(config));
    if (it == condition_host_limits_.end()) return std::nullopt;
    return it->second;
}

const ScopedWasmLimitsOverride* ScopedWasmLimitsOverride::current() noexcept {
    return g_wasm_limits_override;
}

json wasm_resource_limits_json(const WasmResourceLimits& limits) {
    return json{{"max_module_bytes", limits.max_module_bytes},
                {"max_linear_memory_bytes", limits.max_linear_memory_bytes},
                {"max_stack_bytes", limits.max_stack_bytes},
                {"max_instruction_fuel", limits.max_instruction_fuel},
                {"max_input_bytes", limits.max_input_bytes},
                {"max_output_bytes", limits.max_output_bytes}};
}

json wasm_host_call_limits_json(const WasmHostCallLimits& limits) {
    return json{{"max_host_calls_per_invocation", limits.max_host_calls_per_invocation},
                {"max_host_arg_bytes", limits.max_host_arg_bytes},
                {"max_host_result_bytes", limits.max_host_result_bytes},
                {"max_slice_read_bytes", limits.max_slice_read_bytes},
                {"fuel_cost_per_host_call", limits.fuel_cost_per_host_call}};
}

json wasm_node_config_schema() {
    return json{
        {"type", "object"},
        {"additionalProperties", false},
        {"required", json::array({"wasm_base64"})},
        {"properties",
         {{"wasm_base64", json{{"type", "string"}}},
          {"wasm_sha256", json{{"type", "string"}}},
          {"entry_export", json{{"type", "string"}}},
          {"abi_version", json{{"type", "integer"}}},
          {"reads", json{{"type", "array"}, {"items", json{{"type", "string"}}}}},
          {"writes", json{{"type", "array"}, {"items", json{{"type", "string"}}}}},
          {"params", json::object()},
          {"host_capabilities", json{{"type", "array"}, {"items", json{{"type", "string"}}}}},
          {"allow_artifact_handles", json{{"type", "boolean"}}},
          {"host_call_limits",
           json{{"type", "object"},
                {"additionalProperties", false},
                {"properties",
                 {{"max_host_calls_per_invocation", json{{"type", "integer"}}},
                  {"max_host_arg_bytes", json{{"type", "integer"}}},
                  {"max_host_result_bytes", json{{"type", "integer"}}},
                  {"max_slice_read_bytes", json{{"type", "integer"}}},
                  {"fuel_cost_per_host_call", json{{"type", "integer"}}}}}}},
          {"resource_limits",
           json{{"type", "object"},
                {"additionalProperties", false},
                {"properties",
                 {{"max_module_bytes", json{{"type", "integer"}}},
                  {"max_linear_memory_bytes", json{{"type", "integer"}}},
                  {"max_stack_bytes", json{{"type", "integer"}}},
                  {"max_instruction_fuel", json{{"type", "integer"}}},
                  {"max_input_bytes", json{{"type", "integer"}}},
                  {"max_output_bytes", json{{"type", "integer"}}}}}}}}}};
}

namespace {

std::unordered_map<std::string, WasmHostCapabilityPack> resolve_authorized_host_packs(
    const std::vector<std::string>& caps,
    const WasmHostPackTable*        pack_table) {
    std::unordered_map<std::string, WasmHostCapabilityPack> out;
    for (const auto& cap : caps) {
        if (!pack_table) {
            throw ConfigDiagnosticException(
                "P_WASM_HOST_CAPABILITY_MISSING", "/host_capabilities",
                "Declared WASM host capability '" + cap + "' is absent from RegistrySnapshot",
                json{{"capability", cap}});
        }
        const auto it = pack_table->by_capability.find(cap);
        if (it == pack_table->by_capability.end() || !it->second.pack.valid()) {
            throw ConfigDiagnosticException(
                "P_WASM_HOST_CAPABILITY_MISSING", "/host_capabilities",
                "Declared WASM host capability '" + cap + "' is absent from RegistrySnapshot",
                json{{"capability", cap}});
        }
        out.emplace(cap, it->second.pack);
    }
    return out;
}

}  // namespace

std::vector<SealedWasmArtifact> extract_and_validate_wasm_artifacts(
    const json&                              core_definition,
    const std::optional<WasmResourceLimits>& compiler_limits,
    const std::optional<WasmResourceLimits>& host_node_limits,
    const std::optional<WasmResourceLimits>& host_condition_limits,
    std::vector<WasmArtifactDiagnostic>&     diagnostics,
    const std::optional<WasmHostCallLimits>& compiler_host_limits,
    const std::optional<WasmHostCallLimits>& host_node_host_limits,
    const std::optional<WasmHostCallLimits>& host_condition_host_limits,
    const WasmHostPackTable*                 pack_table) {
    std::vector<SealedWasmArtifact> artifacts;
    if (!core_definition.is_object()) return artifacts;

    const auto validate_entry = [&](const json&               cfg,
                                    const std::string&        target_path,
                                    const std::string&        diag_base_pointer,
                                    WasmArtifactRole          role,
                                    const WasmResourceLimits& host_limits,
                                    const WasmHostCallLimits& host_call_ceiling) {
        try {
            const auto effective_ceiling = compiler_limits
                                               ? intersect_limits(*compiler_limits, host_limits)
                                               : host_limits;
            const auto effective_host_ceiling =
                compiler_host_limits
                    ? intersect_host_limits(*compiler_host_limits, host_call_ceiling)
                    : host_call_ceiling;
            auto parsed = parse_wasm_config(cfg, role, effective_ceiling, effective_host_ceiling);
            auto authorized_packs =
                resolve_authorized_host_packs(parsed.host_capabilities, pack_table);
            const auto byte_len = static_cast<std::uint64_t>(parsed.wasm_bytes.size());
            CompiledWasmModule compiled(
                std::move(parsed.wasm_bytes), parsed.entry_export, parsed.limits,
                parsed.allow_artifact_handles, std::move(authorized_packs),
                parsed.host_call_limits.value_or(effective_host_ceiling));
            (void)compiled;
            artifacts.push_back(SealedWasmArtifact{target_path,
                                                   role,
                                                   std::move(parsed.wasm_sha256),
                                                   std::move(parsed.entry_export),
                                                   parsed.abi_version,
                                                   parsed.limits,
                                                   byte_len,
                                                   std::move(parsed.host_capabilities),
                                                   parsed.allow_artifact_handles,
                                                   parsed.host_call_limits});
        } catch (const ConfigDiagnosticException& error) {
            diagnostics.push_back(
                {error.code, diag_base_pointer + error.subpath, error.what(), error.witness});
        } catch (const std::exception& error) {
            diagnostics.push_back(
                {"P_WASM_INVALID_CONFIG", diag_base_pointer, error.what(), json::object()});
        }
    };

    if (core_definition.contains("nodes") && core_definition["nodes"].is_object()) {
        for (const auto& [name, node_def] : core_definition["nodes"].items()) {
            if (!node_def.is_object() || !node_def.contains("type") ||
                !node_def["type"].is_string()) {
                continue;
            }
            if (node_def["type"].get<std::string>() != CORE_WASM_NODE_NAME) continue;
            const std::string target_path = "/nodes/" + pointer_escape(name);
            const std::string ptr         = "/root/definition" + target_path;
            if (!host_node_limits) {
                diagnostics.push_back(
                    {"P_REGISTRY_MISSING", ptr + "/type",
                     "RegistrySnapshot does not register core.wasm_node",
                     json{{"kind", "node"}, {"name", std::string(CORE_WASM_NODE_NAME)}}});
                continue;
            }
            validate_entry(node_def, target_path, ptr, WasmArtifactRole::Node, *host_node_limits,
                           host_node_host_limits.value_or(WasmHostCallLimits{}));
        }
    }

    if (core_definition.contains("conditional_edges") &&
        core_definition["conditional_edges"].is_array()) {
        std::size_t idx = 0;
        for (const auto& edge : core_definition["conditional_edges"]) {
            const std::size_t current_idx = idx++;
            if (!edge.is_object() || !edge.contains("condition") ||
                !edge["condition"].is_string()) {
                continue;
            }
            if (edge["condition"].get<std::string>() != CORE_WASM_CONDITION_NAME) continue;
            const std::string target_path =
                "/conditional_edges/" + std::to_string(current_idx);
            const std::string ptr = "/root/definition" + target_path + "/config";
            if (!host_condition_limits) {
                diagnostics.push_back(
                    {"P_REGISTRY_MISSING", "/root/definition" + target_path + "/condition",
                     "RegistrySnapshot does not register core.wasm_condition",
                     json{{"kind", "condition"},
                          {"name", std::string(CORE_WASM_CONDITION_NAME)}}});
                continue;
            }
            if (!edge.contains("config")) {
                diagnostics.push_back(
                    {"P_WASM_INVALID_CONFIG", ptr,
                     "core.wasm_condition edge requires a 'config' object", json::object()});
                continue;
            }
            validate_entry(edge["config"], target_path, ptr, WasmArtifactRole::Condition,
                           *host_condition_limits,
                           host_condition_host_limits.value_or(WasmHostCallLimits{}));
        }
    }

    std::sort(artifacts.begin(), artifacts.end(),
              [](const SealedWasmArtifact& lhs, const SealedWasmArtifact& rhs) {
                  return std::tie(lhs.target_path, lhs.role) <
                         std::tie(rhs.target_path, rhs.role);
              });
    return artifacts;
}

std::unique_ptr<graph::GraphNode> create_wasm_graph_node(
    const std::string&                       name,
    const json&                              config,
    const WasmResourceLimits&                host_limits,
    const WasmHostCallLimits&                host_call_limits,
    std::shared_ptr<const WasmHostPackTable> pack_table) {
    WasmResourceLimits effective_limits = host_limits;
    WasmHostCallLimits effective_host   = host_call_limits;
    if (const auto* scope = ScopedWasmLimitsOverride::current()) {
        if (const auto scoped = scope->find_node_limits(name)) {
            effective_limits = intersect_limits(host_limits, *scoped);
        }
        if (const auto scoped_host = scope->find_node_host_limits(name)) {
            effective_host = intersect_host_limits(host_call_limits, *scoped_host);
        }
    }
    auto parsed =
        parse_wasm_config(config, WasmArtifactRole::Node, effective_limits, effective_host);
    auto authorized_packs =
        resolve_authorized_host_packs(parsed.host_capabilities, pack_table.get());
    auto module = std::make_shared<CompiledWasmModule>(
        std::move(parsed.wasm_bytes), parsed.entry_export, parsed.limits,
        parsed.allow_artifact_handles, std::move(authorized_packs),
        parsed.host_call_limits.value_or(effective_host));
    std::optional<std::set<std::string>> allowed_writes;
    if (parsed.writes) {
        allowed_writes.emplace(parsed.writes->begin(), parsed.writes->end());
    }
    return std::make_unique<WasmGraphNode>(name, std::move(module), std::move(parsed.reads),
                                           std::move(allowed_writes), std::move(parsed.params));
}

graph::ConditionFn make_wasm_condition_fn(
    const json&                              config,
    const WasmResourceLimits&                host_limits,
    const WasmHostCallLimits&                host_call_limits,
    std::shared_ptr<const WasmHostPackTable> pack_table) {
    WasmResourceLimits effective_limits = host_limits;
    WasmHostCallLimits effective_host   = host_call_limits;
    if (const auto* scope = ScopedWasmLimitsOverride::current()) {
        if (const auto scoped = scope->find_condition_limits(config)) {
            effective_limits = intersect_limits(host_limits, *scoped);
        }
        if (const auto scoped_host = scope->find_condition_host_limits(config)) {
            effective_host = intersect_host_limits(host_call_limits, *scoped_host);
        }
    }
    auto parsed =
        parse_wasm_config(config, WasmArtifactRole::Condition, effective_limits, effective_host);
    auto authorized_packs =
        resolve_authorized_host_packs(parsed.host_capabilities, pack_table.get());
    auto module = std::make_shared<CompiledWasmModule>(
        std::move(parsed.wasm_bytes), parsed.entry_export, parsed.limits,
        parsed.allow_artifact_handles, std::move(authorized_packs),
        parsed.host_call_limits.value_or(effective_host));
    auto reads  = std::move(parsed.reads);
    auto params = std::move(parsed.params);
    return [module = std::move(module), reads = std::move(reads),
            params = std::move(params)](const graph::GraphState& state) -> std::string {
        const std::string input_bytes =
            build_wasm_input_json(state, reads, params, std::nullopt);
        auto              arena = std::static_pointer_cast<WasmArtifactArena>(
            graph::active_condition_artifact_arena());
        const std::string raw_output = module->invoke(input_bytes, nullptr, arena.get());
        return parse_wasm_condition_output(raw_output);
    };
}

}  // namespace detail
}  // namespace neograph::program

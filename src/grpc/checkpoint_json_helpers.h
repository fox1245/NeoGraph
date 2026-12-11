// Shared internal JSON/archive helpers for gRPC CheckpointService client & server.
// Never installed publicly.
#pragma once

#if defined(NEOGRAPH_HAVE_GRPC_CLIENT) || defined(NEOGRAPH_HAVE_GRPC)

#include "../core/canonical_json.h"
#include "../core/managed_budget_journal.h"

#include <neograph/graph/checkpoint.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace neograph::grpc::detail {

inline neograph::json parse_journal_payload(const std::string& bytes) {
    auto value = neograph::detail::parse_json_strict(bytes);
    if (!value.is_object()) {
        throw std::invalid_argument("Managed-budget RPC requires an object payload");
    }
    return value;
}

inline neograph::json encode_authority(
    const neograph::UsageAccumulator::AuthoritySnapshot& authority) {
    return {{"charged", authority.charged},
            {"reserved", authority.reserved},
            {"provider_effects", authority.provider_effects},
            {"reports", neograph::provider_codec::encode_usage(authority.reports)},
            {"has_report", authority.has_report}};
}

inline neograph::UsageAccumulator::AuthoritySnapshot decode_authority(const neograph::json& value) {
    neograph::UsageAccumulator::AuthoritySnapshot authority;
    authority.charged = neograph::provider_codec::detail::counter(value.at("charged"));
    authority.reserved = neograph::provider_codec::detail::counter(value.at("reserved"));
    authority.provider_effects = value.at("provider_effects").get<std::vector<std::string>>();
    authority.reports = neograph::provider_codec::decode_usage(value.at("reports"));
    authority.has_report = value.at("has_report").get<bool>();
    if (encode_authority(authority) != value) {
        throw std::invalid_argument("Noncanonical managed-budget authority snapshot");
    }
    return authority;
}

inline std::string settlement_binding(const neograph::json& lease,
                                      const neograph::json& effect,
                                      const neograph::json& authority) {
    return "neograph.grpc-managed-settlement/v1:" +
           neograph::detail::canonical_json_bytes(
               neograph::json{{"lease", lease}, {"effect", effect}, {"authority", authority}});
}

inline sp::runtime::Result authenticated_outcome(
    const neograph::json& value,
    const std::shared_ptr<sp::NativeArchive>& archive,
    const std::string& binding) {
    if (!archive || !value.contains("native_archive_reference") ||
        !value.at("native_archive_reference").is_string() ||
        value.at("native_archive_reference").get<std::string_view>().empty()) {
        throw std::invalid_argument(
            "Managed-budget settlement requires genuine trusted archive custody");
    }
    // The codec verifies archived metadata and exact projections and restores
    // native messages from SDK custody, never from the editable JSON projection.
    return neograph::provider_codec::decode_outcome(value, archive, binding);
}

inline void require_transportable_checkpoint(const neograph::graph::Checkpoint& checkpoint) {
    // Do not silently discard in-memory-only native pointers. Durable archive
    // envelopes in channel_values already travel intact in CheckpointBlob.
    (void)neograph::graph::checkpoint_storage_metadata(checkpoint);
}

}  // namespace neograph::grpc::detail

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT || NEOGRAPH_HAVE_GRPC

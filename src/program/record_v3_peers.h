#pragma once
#include "record_v3_error.h"
#include "record_v3_schema.h"

#include <neograph/api.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace neograph::program::detail::record_v3 {

/// One segment of a transaction that a segment's tagged references point into (design §4.2, "transaction peers"):
/// the kind of its stream, the store's ordinal of its stream's subject, and its sequence in that stream.
struct TransactionPeer {
    StreamKind    kind = StreamKind::Run;
    std::uint64_t subject = 0;
    std::uint64_t sequence = 0;  // at least 1
    bool operator==(const TransactionPeer&) const = default;
};

/// The uncompressed column of a segment that holds a tagged reference: a deterministic CBOR array of
/// [stream kind code, subject ordinal, sequence] arrays, sorted by (code, subject, sequence), without repeats. The
/// kind codes are the ones `data` declares (schema_data() for the first overload). The peers are sorted before they
/// are written. BadPeers when there is no peer (a segment without a tagged reference has no column), when a stream kind
/// has no declared code, when a sequence is 0, or when a peer repeats.
/// The peers in the order the stored column holds them: ascending by the declared stream kind code, then subject, then
/// sequence. The column's encoder orders its peers with this function, and a writer that lists the peers of a segment
/// uses it too, so that the listed order and the stored order are one. BadPeers when a kind has no declared code.
NEOGRAPH_PROGRAM_API std::vector<TransactionPeer> sorted_transaction_peers(std::span<const TransactionPeer> peers);
NEOGRAPH_PROGRAM_API std::vector<TransactionPeer> sorted_transaction_peers(const SchemaData& data,
                                                                          std::span<const TransactionPeer> peers);

NEOGRAPH_PROGRAM_API std::string encode_transaction_peers(std::span<const TransactionPeer> peers);
NEOGRAPH_PROGRAM_API std::string encode_transaction_peers(const SchemaData& data, std::span<const TransactionPeer> peers);

/// The peers a column holds, in column order. BadPeers when the column is not an array of one or more arrays of three
/// unsigned integers, when a kind code is not declared, when a sequence is 0, or when the peers are not strictly
/// ascending by (code, subject, sequence); TrailingBytes after the array; the container's errors for bytes that are not
/// deterministic CBOR (Truncated, NonMinimalHead, ...).
NEOGRAPH_PROGRAM_API std::vector<TransactionPeer> decode_transaction_peers(std::string_view column);
NEOGRAPH_PROGRAM_API std::vector<TransactionPeer> decode_transaction_peers(const SchemaData& data, std::string_view column);

}  // namespace neograph::program::detail::record_v3

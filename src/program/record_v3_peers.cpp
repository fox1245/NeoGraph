#include "record_v3_peers.h"

#include "record_v3_cbor.h"

#include <algorithm>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>

namespace neograph::program::detail::record_v3 {
namespace {

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

struct CodedPeer {
    std::uint64_t code = 0;
    std::uint64_t subject = 0;
    std::uint64_t sequence = 0;
    auto key() const noexcept { return std::tie(code, subject, sequence); }
};

std::uint64_t read_peer_uint(CborReader& reader, std::string_view what) {
    if (reader.peek_head().major != 0) {
        fail(RecordV3ErrorCode::BadPeers, what);
    }
    return reader.read_uint();
}

}  // namespace

std::string encode_transaction_peers(std::span<const TransactionPeer> peers) {
    return encode_transaction_peers(schema_data(), peers);
}

std::vector<TransactionPeer> sorted_transaction_peers(std::span<const TransactionPeer> peers) {
    return sorted_transaction_peers(schema_data(), peers);
}

std::vector<TransactionPeer> sorted_transaction_peers(const SchemaData& data, std::span<const TransactionPeer> peers) {
    std::vector<TransactionPeer> ordered(peers.begin(), peers.end());
    for (const TransactionPeer& peer : ordered) {
        if (find_stream_kind(data, peer.kind) == nullptr) {
            fail(RecordV3ErrorCode::BadPeers, "peer stream kind has no declared code");
        }
    }
    std::sort(ordered.begin(), ordered.end(), [&data](const TransactionPeer& lhs, const TransactionPeer& rhs) {
        return std::make_tuple(find_stream_kind(data, lhs.kind)->code, lhs.subject, lhs.sequence) <
               std::make_tuple(find_stream_kind(data, rhs.kind)->code, rhs.subject, rhs.sequence);
    });
    return ordered;
}

std::string encode_transaction_peers(const SchemaData& data, std::span<const TransactionPeer> peers) {
    if (peers.empty()) {
        fail(RecordV3ErrorCode::BadPeers, "a segment without a tagged reference has no peers column");
    }
    std::vector<CodedPeer> coded;
    coded.reserve(peers.size());
    for (const TransactionPeer& peer : sorted_transaction_peers(data, peers)) {
        if (peer.sequence == 0) {
            fail(RecordV3ErrorCode::BadPeers, "peer sequence must be at least 1");
        }
        coded.push_back(CodedPeer{find_stream_kind(data, peer.kind)->code, peer.subject, peer.sequence});
    }
    if (std::adjacent_find(coded.begin(), coded.end(),
                           [](const CodedPeer& lhs, const CodedPeer& rhs) { return lhs.key() == rhs.key(); }) !=
        coded.end()) {
        fail(RecordV3ErrorCode::BadPeers, "peer repeats");
    }
    std::string out;
    cbor_append_array_head(out, coded.size());
    for (const CodedPeer& peer : coded) {
        cbor_append_array_head(out, 3);
        cbor_append_uint(out, peer.code);
        cbor_append_uint(out, peer.subject);
        cbor_append_uint(out, peer.sequence);
    }
    return out;
}

std::vector<TransactionPeer> decode_transaction_peers(std::string_view column) {
    return decode_transaction_peers(schema_data(), column);
}

std::vector<TransactionPeer> decode_transaction_peers(const SchemaData& data, std::string_view column) {
    CborReader reader(column);
    if (reader.peek_head().major != 4) {
        fail(RecordV3ErrorCode::BadPeers, "peers column is not an array");
    }
    const std::uint64_t count = reader.read_array();
    if (count == 0) {
        fail(RecordV3ErrorCode::BadPeers, "peers column is empty");
    }
    std::vector<TransactionPeer> peers;
    std::optional<CodedPeer>     previous;
    for (std::uint64_t i = 0; i < count; ++i) {
        if (reader.peek_head().major != 4) {
            fail(RecordV3ErrorCode::BadPeers, "peer is not an array");
        }
        if (reader.read_array() != 3) {
            fail(RecordV3ErrorCode::BadPeers, "peer must have 3 elements");
        }
        CodedPeer current;
        current.code     = read_peer_uint(reader, "peer stream kind code must be an unsigned integer");
        current.subject  = read_peer_uint(reader, "peer subject must be an unsigned integer");
        current.sequence = read_peer_uint(reader, "peer sequence must be an unsigned integer");
        if (current.sequence == 0) {
            fail(RecordV3ErrorCode::BadPeers, "peer sequence must be at least 1");
        }
        if (current.code > std::numeric_limits<std::uint32_t>::max()) {
            fail(RecordV3ErrorCode::BadPeers, "peer stream kind code is not declared");
        }
        const StreamKindEntry* const stream = find_stream_kind_code(data, static_cast<std::uint32_t>(current.code));
        if (stream == nullptr) {
            fail(RecordV3ErrorCode::BadPeers, "peer stream kind code is not declared");
        }
        if (previous.has_value() && !(previous->key() < current.key())) {
            fail(RecordV3ErrorCode::BadPeers, "peers are not strictly ascending");
        }
        previous = current;
        peers.push_back(TransactionPeer{stream->kind, current.subject, current.sequence});
    }
    if (!reader.at_end()) {
        fail(RecordV3ErrorCode::TrailingBytes, "bytes after the peers column");
    }
    return peers;
}

}  // namespace neograph::program::detail::record_v3

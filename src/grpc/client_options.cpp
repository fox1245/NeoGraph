#ifdef NEOGRAPH_HAVE_GRPC_CLIENT

#include <neograph/grpc/client_options.h>

#include <descriptor/descriptor.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>

namespace neograph::grpc {
namespace {

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

bool is_loopback_ipv4(std::string_view host) noexcept {
    int parts = 0;
    std::size_t pos = 0;
    while (pos <= host.size()) {
        const auto dot = host.find('.', pos);
        const auto part =
            dot == std::string_view::npos ? host.substr(pos) : host.substr(pos, dot - pos);
        if (part.empty() || part.size() > 3) return false;
        if (part.size() > 1 && part.front() == '0') return false;
        unsigned val = 0;
        const auto res = std::from_chars(part.data(), part.data() + part.size(), val);
        if (res.ec != std::errc{} || res.ptr != part.data() + part.size() || val > 255u) {
            return false;
        }
        if (parts == 0 && val != 127u) return false;
        ++parts;
        if (dot == std::string_view::npos) break;
        pos = dot + 1;
    }
    return parts == 4;
}

bool parse_ipv6_segment_list(std::string_view part,
                             std::array<std::uint16_t, 8>& out,
                             std::size_t& count) noexcept {
    count = 0;
    if (part.empty()) return true;
    std::size_t pos = 0;
    while (pos <= part.size()) {
        const auto colon = part.find(':', pos);
        const auto token =
            colon == std::string_view::npos ? part.substr(pos) : part.substr(pos, colon - pos);
        if (token.empty() || token.size() > 4 || count >= 8) return false;
        std::uint16_t value = 0;
        for (const char ch : token) {
            int digit = -1;
            if (ch >= '0' && ch <= '9') digit = ch - '0';
            else if (ch >= 'a' && ch <= 'f') digit = 10 + (ch - 'a');
            else if (ch >= 'A' && ch <= 'F') digit = 10 + (ch - 'A');
            else return false;
            value = static_cast<std::uint16_t>((value << 4) | static_cast<std::uint16_t>(digit));
        }
        out[count++] = value;
        if (colon == std::string_view::npos) break;
        pos = colon + 1;
    }
    return true;
}

bool parse_ipv6_bytes(std::string_view inner, std::array<std::uint8_t, 16>& out) noexcept {
    out.fill(0);
    if (inner.empty()) return false;
    const auto dcolon = inner.find("::");
    std::array<std::uint16_t, 8> words{};
    if (dcolon == std::string_view::npos) {
        std::size_t n = 0;
        if (!parse_ipv6_segment_list(inner, words, n) || n != 8) return false;
    } else {
        if (inner.find("::", dcolon + 2) != std::string_view::npos) return false;
        const auto head_sv = inner.substr(0, dcolon);
        const auto tail_sv = inner.substr(dcolon + 2);
        std::array<std::uint16_t, 8> head{};
        std::array<std::uint16_t, 8> tail{};
        std::size_t nh = 0;
        std::size_t nt = 0;
        if (!parse_ipv6_segment_list(head_sv, head, nh) ||
            !parse_ipv6_segment_list(tail_sv, tail, nt) ||
            nh + nt >= 8) {
            return false;
        }
        for (std::size_t i = 0; i < nh; ++i) words[i] = head[i];
        for (std::size_t i = 0; i < nt; ++i) words[8 - nt + i] = tail[i];
    }
    for (std::size_t i = 0; i < 8; ++i) {
        out[2 * i] = static_cast<std::uint8_t>((words[i] >> 8) & 0xffu);
        out[2 * i + 1] = static_cast<std::uint8_t>(words[i] & 0xffu);
    }
    return true;
}

bool is_loopback_ipv6_host(std::string_view inner) noexcept {
    std::array<std::uint8_t, 16> bytes{};
    if (!parse_ipv6_bytes(inner, bytes)) return false;
    for (std::size_t i = 0; i < 15; ++i) {
        if (bytes[i] != 0) return false;
    }
    return bytes[15] == 1u;
}

bool is_loopback_authority(std::string_view authority) noexcept {
    if (authority.empty()) return false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string_view::npos) return false;
        return is_loopback_ipv6_host(authority.substr(1, close - 1));
    }
    const auto colon = authority.find(':');
    const auto host = authority.substr(0, colon);
    if (ascii_lower(host) == "localhost") return true;
    return is_loopback_ipv4(host);
}

}  // namespace

std::string normalize_grpc_target(std::string_view target) {
    if (target.empty()) {
        throw std::invalid_argument("gRPC target must not be empty");
    }
    for (const char ch : target) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc <= 0x20u || uc == 0x7fu) {
            throw std::invalid_argument("gRPC target contains whitespace or control characters");
        }
    }

    std::string normalized;
    if (target.starts_with("http://") || target.starts_with("https://")) {
        normalized.assign(target);
        if (normalized.ends_with('/')) {
            normalized.pop_back();
        }
    } else {
        std::string_view authority = target;
        constexpr std::string_view kDnsPrefix = "dns:///";
        if (authority.starts_with(kDnsPrefix)) {
            authority.remove_prefix(kDnsPrefix.size());
        } else if (authority.find("://") != std::string_view::npos) {
            throw std::invalid_argument(
                "gRPC target uses an unsupported scheme (expected http://, https://, or dns:///)");
        }
        if (authority.ends_with('/')) {
            authority.remove_suffix(1);
        }
        if (authority.empty()) {
            throw std::invalid_argument("gRPC target authority is empty");
        }
        std::string adjusted;
        if (is_loopback_ipv6_host(authority)) {
            adjusted = "[" + std::string(authority) + "]";
            authority = adjusted;
        }
        const bool loopback = is_loopback_authority(authority);
        normalized.reserve((loopback ? 7u : 8u) + authority.size());
        normalized.append(loopback ? "http://" : "https://");
        normalized.append(authority);
    }

    if (!sp::descriptor::valid_origin(normalized)) {
        throw std::invalid_argument(
            "Invalid or insecure non-loopback gRPC target URL");
    }
    return normalized;
}

}  // namespace neograph::grpc

#endif  // NEOGRAPH_HAVE_GRPC_CLIENT

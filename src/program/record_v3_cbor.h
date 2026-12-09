#pragma once

#include "record_v3_error.h"

#include <neograph/api.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace neograph::program::detail::record_v3 {

NEOGRAPH_PROGRAM_API void cbor_append_head(std::string& out, std::uint8_t major, std::uint64_t argument);
NEOGRAPH_PROGRAM_API void cbor_append_uint(std::string& out, std::uint64_t value);          // major 0
NEOGRAPH_PROGRAM_API void cbor_append_int(std::string& out, std::int64_t value);            // major 0 if >= 0, else major 1 with argument -1 - value
NEOGRAPH_PROGRAM_API void cbor_append_bytes(std::string& out, std::string_view bytes);      // major 2
NEOGRAPH_PROGRAM_API void cbor_append_text(std::string& out, std::string_view utf8);        // major 3; the caller has validated UTF-8
NEOGRAPH_PROGRAM_API void cbor_append_array_head(std::string& out, std::uint64_t count);    // major 4
NEOGRAPH_PROGRAM_API void cbor_append_map_head(std::string& out, std::uint64_t count);      // major 5
NEOGRAPH_PROGRAM_API void cbor_append_bool(std::string& out, bool value);                   // 0xf4 / 0xf5
NEOGRAPH_PROGRAM_API void cbor_append_null(std::string& out);                               // 0xf6
NEOGRAPH_PROGRAM_API void cbor_append_float64(std::string& out, double value);              // 0xfb + 8 bytes, IEEE 754 binary64, big-endian

struct CborHead {
    std::uint8_t  major = 0;       // 0-7
    std::uint8_t  info = 0;        // the low five bits of the initial byte
    std::uint64_t argument = 0;    // majors 0-5: the argument; major 7: 20, 21 or 22, or the float64 bits when info is 27
};

class NEOGRAPH_PROGRAM_API CborReader {
public:
    explicit CborReader(std::string_view input) noexcept;
    [[nodiscard]] std::size_t offset() const noexcept;    // bytes consumed so far
    [[nodiscard]] bool at_end() const noexcept;
    [[nodiscard]] CborHead peek_head() const;              // as read_head, without consuming
    CborHead read_head();                                  // consumes the head only, never a string payload
    std::uint64_t read_uint();                             // major 0
    std::int64_t read_int();                               // major 0 or 1, within int64
    std::string_view read_bytes();                         // major 2: head and payload
    std::string_view read_text();                          // major 3: head and payload; no UTF-8 check here
    std::uint64_t read_array();                            // major 4: the element count
    std::uint64_t read_map();                              // major 5: the pair count
    bool read_bool();
    void read_null();
    [[nodiscard]] bool next_is_null() const noexcept;      // true when the next byte is 0xf6
    double read_float64();
    /// The bytes of the next complete item, with every nested item, checked well-formed. An array or a map at
    /// nesting level L (a top-level array is level 1) is refused with DepthExceeded when L > max_depth.
    std::string_view read_item(std::size_t max_depth);

private:
    std::string_view input_;
    std::size_t offset_ = 0;
};

}  // namespace neograph::program::detail::record_v3

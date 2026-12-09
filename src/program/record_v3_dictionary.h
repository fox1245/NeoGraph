#pragma once
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include <neograph/api.h>
#include <zstd.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace neograph::program::detail::record_v3 {

/// What a manifest states about one dictionary: the zstd dictionary id stored in its bytes, the SHA-256 of those
/// bytes as lower-case hexadecimal, and their byte length.
struct DictionaryEntry {
    std::uint32_t id = 0;
    std::string   sha256;
    std::uint64_t byte_length = 0;
    bool operator==(const DictionaryEntry&) const = default;
};

/// The kinds of digested dictionary a set creates: a compression dictionary for a level, a decompression
/// dictionary for a dictionary id alone.
enum class DigestedDictionaryKind : std::uint8_t { Compression, Decompression };

/// Test seam: when set, called with the kind, the dictionary id and the compression level of every digested
/// dictionary the set creates. The level is the one a compression dictionary was created for; a decompression
/// dictionary has no level. Null outside tests.
using DictionaryCreationObserver = void (*)(DigestedDictionaryKind kind, std::uint32_t id,
                                            std::optional<int> level) noexcept;
NEOGRAPH_PROGRAM_API void set_dictionary_creation_observer_for_testing(DictionaryCreationObserver observer) noexcept;
NEOGRAPH_PROGRAM_API void notify_dictionary_creation(DigestedDictionaryKind kind, std::uint32_t id,
                                                     std::optional<int> level) noexcept;

/// Test seam: while set for a kind, the library's creation of that kind of digested dictionary is replaced by a
/// creation that returns no dictionary. Passing false clears it. Off outside tests.
NEOGRAPH_PROGRAM_API void force_digested_dictionary_creation_failure_for_testing(DigestedDictionaryKind kind,
                                                                                 bool fail) noexcept;

/// The dictionaries one process has loaded. A dictionary stays in the set once added: data that names it may be
/// read for as long as it exists. Safe for concurrent callers.
class NEOGRAPH_PROGRAM_API DictionarySet {
public:
    DictionarySet();
    ~DictionarySet();
    DictionarySet(const DictionarySet&) = delete;
    DictionarySet& operator=(const DictionarySet&) = delete;

    /// Adds a dictionary and its entry. BodyLengthMismatch when the entry's length differs from the bytes; BadDigest
    /// when their SHA-256 differs; IdMismatch when the id read from the bytes differs from the entry's id or when the
    /// library reads no dictionary id from the bytes (zero); DuplicateEntry when the id is already present with other
    /// bytes. The same entry and bytes again are accepted and change nothing.
    void add(const DictionaryEntry& entry, std::string_view bytes);

    /// The digested compression dictionary for the dictionary id and level. UnknownProfile when no dictionary has
    /// the id; BadProfile when the level is outside the library's reported range; AllocationFailed when the library
    /// returns no dictionary. The library gives no reason for that, so dictionary bytes with malformed entropy tables
    /// (which a matching digest does not rule out) are reported the same way. The same id and level returns the same
    /// object, created once and shared.
    [[nodiscard]] const ZSTD_CDict* compression_dictionary(std::uint32_t id, int level) const;

    /// The digested decompression dictionary for the dictionary id. UnknownProfile when no dictionary has the id;
    /// AllocationFailed when the library returns no dictionary, as for the compression dictionary. The same id
    /// returns the same object, created once and shared.
    [[nodiscard]] const ZSTD_DDict* decompression_dictionary(std::uint32_t id) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Adds the dictionary the manifest lists with the id, taking the SHA-256 and byte length from the manifest entry.
/// UnknownProfile when the manifest lists no dictionary with the id, before the bytes are looked at; otherwise the
/// failures of DictionarySet::add apply.
NEOGRAPH_PROGRAM_API void add_manifest_dictionary(DictionarySet& set, std::uint32_t id, std::string_view bytes);

/// The same over a given table set; the function above uses schema_data().
NEOGRAPH_PROGRAM_API void add_manifest_dictionary(DictionarySet& set, const SchemaData& data, std::uint32_t id,
                                                  std::string_view bytes);

}  // namespace neograph::program::detail::record_v3

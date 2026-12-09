#include "record_v3_dictionary.h"

#include "record_v3_schema.h"

#include "../core/sha256.h"

#include <zstd.h>

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace neograph::program::detail::record_v3 {
namespace {

[[noreturn]] void fail(RecordV3ErrorCode code, std::string_view detail) {
    std::string message(to_string(code));
    message.append(": ");
    message.append(detail);
    throw RecordV3Error(code, message);
}

std::string sha256_lower_hex(std::string_view bytes) {
    const auto digest = neograph::detail::sha256_digest(bytes);
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(digest.size() * 2);
    for (const std::uint8_t byte : digest) {
        out.push_back(kHex[byte >> 4u]);
        out.push_back(kHex[byte & 0x0fu]);
    }
    return out;
}

struct DictionaryRecord {
    DictionaryEntry entry;
    std::string     bytes;
};

struct CDictDeleter {
    void operator()(ZSTD_CDict* dictionary) const noexcept { ZSTD_freeCDict(dictionary); }
};

struct DDictDeleter {
    void operator()(ZSTD_DDict* dictionary) const noexcept { ZSTD_freeDDict(dictionary); }
};

using CDictPtr = std::unique_ptr<ZSTD_CDict, CDictDeleter>;
using DDictPtr = std::unique_ptr<ZSTD_DDict, DDictDeleter>;

// The creation observer set for testing; null outside tests. An observer runs outside the set's lock.
std::atomic<DictionaryCreationObserver> dictionary_creation_observer{nullptr};

// Whether a kind's creation is forced to return no dictionary, for testing; false outside tests.
std::atomic<bool> forced_compression_creation_failure{false};
std::atomic<bool> forced_decompression_creation_failure{false};

bool creation_forced_to_fail(DigestedDictionaryKind kind) noexcept {
    switch (kind) {
        case DigestedDictionaryKind::Compression:
            return forced_compression_creation_failure.load(std::memory_order_acquire);
        case DigestedDictionaryKind::Decompression:
            return forced_decompression_creation_failure.load(std::memory_order_acquire);
    }
    return false;
}

}  // namespace

struct DictionarySet::Impl {
    std::mutex                                mutex;
    std::map<std::uint32_t, DictionaryRecord> dictionaries;
    std::map<std::pair<std::uint32_t, int>, CDictPtr> compression_dictionaries;
    std::map<std::uint32_t, DDictPtr>                 decompression_dictionaries;
};

void set_dictionary_creation_observer_for_testing(DictionaryCreationObserver observer) noexcept {
    dictionary_creation_observer.store(observer, std::memory_order_release);
}

void force_digested_dictionary_creation_failure_for_testing(DigestedDictionaryKind kind, bool fail) noexcept {
    switch (kind) {
        case DigestedDictionaryKind::Compression:
            forced_compression_creation_failure.store(fail, std::memory_order_release);
            return;
        case DigestedDictionaryKind::Decompression:
            forced_decompression_creation_failure.store(fail, std::memory_order_release);
            return;
    }
}

void notify_dictionary_creation(DigestedDictionaryKind kind, std::uint32_t id,
                                std::optional<int> level) noexcept {
    if (const auto observer = dictionary_creation_observer.load(std::memory_order_acquire)) {
        observer(kind, id, level);
    }
}

DictionarySet::DictionarySet() : impl_(std::make_unique<Impl>()) {}
DictionarySet::~DictionarySet() = default;

void DictionarySet::add(const DictionaryEntry& entry, std::string_view bytes) {
    if (entry.byte_length != bytes.size()) {
        fail(RecordV3ErrorCode::BodyLengthMismatch, "dictionary byte length differs from the entry");
    }
    if (entry.sha256 != sha256_lower_hex(bytes)) {
        fail(RecordV3ErrorCode::BadDigest, "dictionary SHA-256 differs from the entry");
    }
    const std::uint32_t bytes_id = ZSTD_getDictID_fromDict(bytes.data(), bytes.size());
    if (bytes_id == 0) {
        fail(RecordV3ErrorCode::IdMismatch, "dictionary bytes carry no dictionary id");
    }
    if (bytes_id != entry.id) {
        fail(RecordV3ErrorCode::IdMismatch, "dictionary id in the bytes differs from the entry");
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto                  found = impl_->dictionaries.find(entry.id);
    if (found == impl_->dictionaries.end()) {
        impl_->dictionaries.emplace(entry.id, DictionaryRecord{entry, std::string(bytes)});
        return;
    }
    if (found->second.entry == entry && found->second.bytes == bytes) {
        return;
    }
    fail(RecordV3ErrorCode::DuplicateEntry, "a dictionary with this id is already present with other bytes");
}

const ZSTD_CDict* DictionarySet::compression_dictionary(std::uint32_t id, int level) const {
    const ZSTD_CDict* dictionary = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto                  found = impl_->dictionaries.find(id);
        if (found == impl_->dictionaries.end()) {
            fail(RecordV3ErrorCode::UnknownProfile, "no dictionary has the id");
        }
        if (level < ZSTD_minCLevel() || level > ZSTD_maxCLevel()) {
            fail(RecordV3ErrorCode::BadProfile, "the compression level is outside the library's range");
        }
        const auto key      = std::make_pair(id, level);
        const auto digested = impl_->compression_dictionaries.find(key);
        if (digested != impl_->compression_dictionaries.end()) {
            return digested->second.get();
        }
        auto created = CDictPtr(creation_forced_to_fail(DigestedDictionaryKind::Compression)
                                    ? nullptr
                                    : ZSTD_createCDict(found->second.bytes.data(), found->second.bytes.size(), level));
        if (!created) {
            fail(RecordV3ErrorCode::AllocationFailed,
                 "the library could not create the digested compression dictionary");
        }
        dictionary = created.get();
        impl_->compression_dictionaries.emplace(key, std::move(created));
    }
    notify_dictionary_creation(DigestedDictionaryKind::Compression, id, level);
    return dictionary;
}

void add_manifest_dictionary(DictionarySet& set, const SchemaData& data, std::uint32_t id, std::string_view bytes) {
    const DictionaryManifestEntry* const manifest = find_dictionary(data, id);
    if (manifest == nullptr) {
        fail(RecordV3ErrorCode::UnknownProfile, "the dictionary manifest lists no dictionary with the id");
    }
    DictionaryEntry entry;
    entry.id = manifest->id;
    entry.sha256 = std::string(manifest->sha256);
    entry.byte_length = manifest->byte_length;
    set.add(entry, bytes);
}

void add_manifest_dictionary(DictionarySet& set, std::uint32_t id, std::string_view bytes) {
    add_manifest_dictionary(set, schema_data(), id, bytes);
}

const ZSTD_DDict* DictionarySet::decompression_dictionary(std::uint32_t id) const {
    const ZSTD_DDict* dictionary = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto                  found = impl_->dictionaries.find(id);
        if (found == impl_->dictionaries.end()) {
            fail(RecordV3ErrorCode::UnknownProfile, "no dictionary has the id");
        }
        const auto digested = impl_->decompression_dictionaries.find(id);
        if (digested != impl_->decompression_dictionaries.end()) {
            return digested->second.get();
        }
        auto created = DDictPtr(creation_forced_to_fail(DigestedDictionaryKind::Decompression)
                                    ? nullptr
                                    : ZSTD_createDDict(found->second.bytes.data(), found->second.bytes.size()));
        if (!created) {
            fail(RecordV3ErrorCode::AllocationFailed,
                 "the library could not create the digested decompression dictionary");
        }
        dictionary = created.get();
        impl_->decompression_dictionaries.emplace(id, std::move(created));
    }
    notify_dictionary_creation(DigestedDictionaryKind::Decompression, id, std::nullopt);
    return dictionary;
}

}  // namespace neograph::program::detail::record_v3

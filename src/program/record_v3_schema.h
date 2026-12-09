#pragma once
#include <neograph/api.h>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace neograph::program::detail::record_v3 {

inline constexpr std::uint16_t kNoIndex = std::numeric_limits<std::uint16_t>::max();

enum class FieldKind : std::uint8_t {
    Format, Version, SelfId, Bool, Text, Token, Digest, Json, UInt, Int, Link, Embedded, EmbeddedText, Struct, List
};
enum class Presence : std::uint8_t { Required, Nullable, AbsentUnlessSet, EmptyMeansNone };
enum class StreamKind : std::uint8_t { Run, Relation, Lineage, CoreThread };
enum class RecordScope : std::uint8_t { Run, Program };
enum class SelfIdInHash : std::uint8_t { Absent, EmptyString, NoOwnId };
enum class HashRule : std::uint8_t { Text, Shallow };
enum class DeclaredCodec : std::uint8_t { None, StreamedZstd };

struct StreamKindEntry {
    std::uint32_t    code;   // the declared code a reference's stream tag carries
    std::string_view name;
    StreamKind       kind;
};

struct FormatEntry {
    std::uint32_t    code;
    std::string_view format;
    std::string_view preamble;  // empty when own_id is false
    std::string_view domain;    // empty when own_id is false, or when each table of the format declares its own
                                // (FieldTable::domain holds the domain of every table)
    std::string_view content_domain = {};  // separate content-digest domain when declared, else empty
    RecordScope      scope;
    StreamKind       owning_stream;
    bool             reference_only;
    bool             own_id;
    std::string_view version_member;  // the name of the version field in every table of the format
    std::string_view self_member;     // the name of the self field in every table; empty when own_id is false
    bool             transaction_root;  // the tables of a transaction root may embed a record that is not
                                        // reference_only; every other format's tables may not (R31)
};
struct CodecEntry {
    std::uint32_t    id;
    std::string_view name;
    DeclaredCodec    construction;
};
struct DictionaryManifestEntry {
    std::uint32_t    id;           // the zstd dictionary id inside the bytes
    std::string_view sha256;       // the SHA-256 of the bytes, lower-case hexadecimal
    std::uint64_t    byte_length;
};
struct TypeNode {
    FieldKind     kind;
    std::uint8_t  int_bits;       // 32 or 64 for UInt and Int, else 0
    std::uint16_t struct_index;   // Struct: index into SchemaData::structs, else kNoIndex
    std::uint16_t element_type;   // List: index into SchemaData::types, else kNoIndex
    std::uint16_t targets_begin;  // Link, Embedded, EmbeddedText: first index into SchemaData::target_codes, else 0
    std::uint16_t targets_count;  // 0 for the other kinds
};
struct FieldDecl {
    std::string_view name;
    std::uint16_t    type;            // index into SchemaData::types
    Presence         presence;
    std::uint16_t    requires_field;  // position of the sibling within the same field list, else kNoIndex
};
struct StructDecl {
    std::string_view name;
    std::uint16_t    fields_begin;    // into SchemaData::fields
    std::uint16_t    fields_count;
};
struct FieldTable {
    std::uint32_t    format_code;
    std::uint32_t    storage_schema_version;
    std::uint16_t    fields_begin;    // into SchemaData::fields
    std::uint16_t    fields_count;
    std::uint16_t    omitted_begin;   // into SchemaData::omitted_members
    std::uint16_t    omitted_count;
    SelfIdInHash     self_id;
    std::string_view json_schema;     // empty when the table names none
    HashRule         rule = HashRule::Text;
    std::string_view domain = {};     // the domain the table's own ids are hashed under: the table's own when
                                      // declared, else the format's; empty when the format has no own id
};
/// The declared configuration defaults a store reads: one member per setting, in the generator's setting order.
struct Configuration {
    std::int64_t                compression_level;
    std::int64_t                restart_frame_k;
    std::int64_t                window_log;
    std::optional<std::int64_t> context_cache_budget_bytes;  // empty when the feature is off
    std::int64_t                group_commit_batch_cap;
    std::int64_t                postgres_writer_connections;
    std::int64_t                write_format;
    std::int64_t                write_codec;
    std::int64_t                decoder_max_body_bytes;
    std::int64_t                decoder_max_depth;
    std::int64_t                decoder_max_restart_frame_k;
    std::int64_t                history_chunk_entries;
    std::int64_t                kept_scopes_budget_bytes;
    std::int64_t                shared_blob_threshold_bytes;
    std::int64_t                shared_blob_cache_budget_bytes;
};
/// The declared bounds of one configuration setting.
struct SettingBounds {
    std::optional<std::int64_t>   min;      // empty when the setting declares no lower bound
    std::span<const std::int64_t> allowed;  // empty when the setting declares no allowed values
};
/// The declared bounds of the configuration settings, one named member per Configuration member.
struct ConfigurationBounds {
    SettingBounds compression_level;
    SettingBounds restart_frame_k;
    SettingBounds window_log;
    SettingBounds context_cache_budget_bytes;
    SettingBounds group_commit_batch_cap;
    SettingBounds postgres_writer_connections;
    SettingBounds write_format;
    SettingBounds write_codec;
    SettingBounds decoder_max_body_bytes;
    SettingBounds decoder_max_depth;
    SettingBounds decoder_max_restart_frame_k;
    SettingBounds history_chunk_entries;
    SettingBounds kept_scopes_budget_bytes;
    SettingBounds shared_blob_threshold_bytes;
    SettingBounds shared_blob_cache_budget_bytes;
};
struct SchemaData {
    std::uint32_t                     field_table_version;
    std::span<const std::uint32_t>    container_versions;
    std::span<const CodecEntry>       codecs;
    std::span<const StreamKindEntry>  stream_kinds;
    std::span<const FormatEntry>      formats;
    std::span<const TypeNode>         types;
    std::span<const FieldDecl>        fields;
    std::span<const StructDecl>       structs;
    std::span<const FieldTable>       tables;
    std::span<const std::uint32_t>    target_codes;
    std::span<const std::string_view> omitted_members;
    std::span<const DictionaryManifestEntry> dictionaries;
    Configuration                     configuration;
    ConfigurationBounds               configuration_bounds;
    std::uint32_t                     write_container_version = 0;
    std::string_view                  format_member;  // the name of the format field in every table
};

/// The generated tables (record_v3_schema_data.cpp).
NEOGRAPH_PROGRAM_API const SchemaData& schema_data() noexcept;

NEOGRAPH_PROGRAM_API const FormatEntry* find_format(std::string_view format) noexcept;
NEOGRAPH_PROGRAM_API const FormatEntry* find_format_code(std::uint32_t code) noexcept;
NEOGRAPH_PROGRAM_API const FieldTable*  find_table(std::uint32_t format_code, std::uint32_t storage_schema_version) noexcept;
NEOGRAPH_PROGRAM_API const StructDecl*  find_struct(std::string_view name) noexcept;
NEOGRAPH_PROGRAM_API const CodecEntry*  find_codec(std::uint32_t id) noexcept;
NEOGRAPH_PROGRAM_API const DictionaryManifestEntry* find_dictionary(std::uint32_t id) noexcept;
NEOGRAPH_PROGRAM_API const StreamKindEntry* find_stream_kind(StreamKind kind) noexcept;
NEOGRAPH_PROGRAM_API const StreamKindEntry* find_stream_kind_code(std::uint32_t code) noexcept;
NEOGRAPH_PROGRAM_API std::span<const FieldDecl>        fields_of(const FieldTable& table) noexcept;
NEOGRAPH_PROGRAM_API std::span<const FieldDecl>        fields_of(const StructDecl& decl) noexcept;
NEOGRAPH_PROGRAM_API const TypeNode&                   type_of(const FieldDecl& field) noexcept;
NEOGRAPH_PROGRAM_API const TypeNode&                   element_of(const TypeNode& list) noexcept;   // precondition: List
NEOGRAPH_PROGRAM_API const StructDecl&                 struct_of(const TypeNode& type) noexcept;    // precondition: Struct
NEOGRAPH_PROGRAM_API std::span<const std::uint32_t>    targets_of(const TypeNode& type) noexcept;
NEOGRAPH_PROGRAM_API std::span<const std::string_view> omitted_of(const FieldTable& table) noexcept;
NEOGRAPH_PROGRAM_API bool                              is_allowed_write_format(std::int64_t format) noexcept;

/// The same lookups over a given table set; the functions above use schema_data(). Each find_* compares the stored
/// key of every entry with its argument, and each span or index lookup checks that its entry lies inside data's
/// matching array and that the stored index or range lies inside data's target span, aborting otherwise.
NEOGRAPH_PROGRAM_API const FormatEntry* find_format(const SchemaData& data, std::string_view format) noexcept;
NEOGRAPH_PROGRAM_API const FormatEntry* find_format_code(const SchemaData& data, std::uint32_t code) noexcept;
NEOGRAPH_PROGRAM_API const FieldTable*  find_table(const SchemaData& data, std::uint32_t format_code,
                                                   std::uint32_t storage_schema_version) noexcept;
NEOGRAPH_PROGRAM_API const StructDecl*  find_struct(const SchemaData& data, std::string_view name) noexcept;
NEOGRAPH_PROGRAM_API const CodecEntry*  find_codec(const SchemaData& data, std::uint32_t id) noexcept;
NEOGRAPH_PROGRAM_API const DictionaryManifestEntry* find_dictionary(const SchemaData& data, std::uint32_t id) noexcept;
NEOGRAPH_PROGRAM_API const StreamKindEntry* find_stream_kind(const SchemaData& data, StreamKind kind) noexcept;
NEOGRAPH_PROGRAM_API const StreamKindEntry* find_stream_kind_code(const SchemaData& data, std::uint32_t code) noexcept;
NEOGRAPH_PROGRAM_API std::span<const FieldDecl>        fields_of(const SchemaData& data, const FieldTable& table) noexcept;
NEOGRAPH_PROGRAM_API std::span<const FieldDecl>        fields_of(const SchemaData& data, const StructDecl& decl) noexcept;
NEOGRAPH_PROGRAM_API const TypeNode&                   type_of(const SchemaData& data, const FieldDecl& field) noexcept;
NEOGRAPH_PROGRAM_API const TypeNode&                   element_of(const SchemaData& data, const TypeNode& list) noexcept;   // precondition: List
NEOGRAPH_PROGRAM_API const StructDecl&                 struct_of(const SchemaData& data, const TypeNode& type) noexcept;    // precondition: Struct
NEOGRAPH_PROGRAM_API std::span<const std::uint32_t>    targets_of(const SchemaData& data, const TypeNode& type) noexcept;
NEOGRAPH_PROGRAM_API std::span<const std::string_view> omitted_of(const SchemaData& data, const FieldTable& table) noexcept;
NEOGRAPH_PROGRAM_API bool                              is_allowed_write_format(const SchemaData& data,
                                                                               std::int64_t      format) noexcept;

}  // namespace neograph::program::detail::record_v3

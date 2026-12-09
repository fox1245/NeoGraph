#include "record_v3_schema.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>

namespace neograph::program::detail::record_v3 {

namespace {

[[noreturn]] void refuse_lookup() noexcept {
    std::fputs("record schema lookup outside its table set\n", stderr);
    std::abort();
}

template <typename T>
void require_in_span(std::span<const T> span, const T& entry) noexcept {
    const T* const ptr = &entry;
    const T* const begin = span.data();
    const T* const end = begin + span.size();
    if (!std::less_equal<const T*>{}(begin, ptr) || !std::less<const T*>{}(ptr, end)) {
        refuse_lookup();
    }
}

template <typename T>
std::span<const T> slice_span(std::span<const T> span, std::uint16_t begin, std::uint16_t count) noexcept {
    const std::size_t size = span.size();
    if (begin > size || count > size - begin) {
        refuse_lookup();
    }
    if (count == 0) {
        return {};
    }
    return span.subspan(begin, count);
}

}  // namespace

const FormatEntry* find_format(const SchemaData& data, std::string_view format) noexcept {
    for (const auto& entry : data.formats) {
        if (entry.format == format) {
            return &entry;
        }
    }
    return nullptr;
}

const FormatEntry* find_format_code(const SchemaData& data, std::uint32_t code) noexcept {
    for (const auto& entry : data.formats) {
        if (entry.code == code) {
            return &entry;
        }
    }
    return nullptr;
}

const FieldTable* find_table(const SchemaData& data, std::uint32_t format_code,
                             std::uint32_t storage_schema_version) noexcept {
    for (const auto& table : data.tables) {
        if (table.format_code == format_code && table.storage_schema_version == storage_schema_version) {
            return &table;
        }
    }
    return nullptr;
}

const StructDecl* find_struct(const SchemaData& data, std::string_view name) noexcept {
    for (const auto& decl : data.structs) {
        if (decl.name == name) {
            return &decl;
        }
    }
    return nullptr;
}

const CodecEntry* find_codec(const SchemaData& data, std::uint32_t id) noexcept {
    for (const auto& entry : data.codecs) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

const DictionaryManifestEntry* find_dictionary(const SchemaData& data, std::uint32_t id) noexcept {
    for (const auto& entry : data.dictionaries) {
        if (entry.id == id) {
            return &entry;
        }
    }
    return nullptr;
}

const StreamKindEntry* find_stream_kind(const SchemaData& data, StreamKind kind) noexcept {
    for (const auto& entry : data.stream_kinds) {
        if (entry.kind == kind) {
            return &entry;
        }
    }
    return nullptr;
}

const StreamKindEntry* find_stream_kind_code(const SchemaData& data, std::uint32_t code) noexcept {
    for (const auto& entry : data.stream_kinds) {
        if (entry.code == code) {
            return &entry;
        }
    }
    return nullptr;
}

std::span<const FieldDecl> fields_of(const SchemaData& data, const FieldTable& table) noexcept {
    require_in_span(data.tables, table);
    return slice_span(data.fields, table.fields_begin, table.fields_count);
}

std::span<const FieldDecl> fields_of(const SchemaData& data, const StructDecl& decl) noexcept {
    require_in_span(data.structs, decl);
    return slice_span(data.fields, decl.fields_begin, decl.fields_count);
}

const TypeNode& type_of(const SchemaData& data, const FieldDecl& field) noexcept {
    require_in_span(data.fields, field);
    if (field.type >= data.types.size()) {
        refuse_lookup();
    }
    return data.types[field.type];
}

const TypeNode& element_of(const SchemaData& data, const TypeNode& list) noexcept {
    require_in_span(data.types, list);
    if (list.kind != FieldKind::List || list.element_type >= data.types.size()) {
        refuse_lookup();
    }
    return data.types[list.element_type];
}

const StructDecl& struct_of(const SchemaData& data, const TypeNode& type) noexcept {
    require_in_span(data.types, type);
    if (type.kind != FieldKind::Struct || type.struct_index >= data.structs.size()) {
        refuse_lookup();
    }
    return data.structs[type.struct_index];
}

std::span<const std::uint32_t> targets_of(const SchemaData& data, const TypeNode& type) noexcept {
    require_in_span(data.types, type);
    return slice_span(data.target_codes, type.targets_begin, type.targets_count);
}

std::span<const std::string_view> omitted_of(const SchemaData& data, const FieldTable& table) noexcept {
    require_in_span(data.tables, table);
    return slice_span(data.omitted_members, table.omitted_begin, table.omitted_count);
}

const FormatEntry* find_format(std::string_view format) noexcept {
    return find_format(schema_data(), format);
}

const FormatEntry* find_format_code(std::uint32_t code) noexcept {
    return find_format_code(schema_data(), code);
}

const FieldTable* find_table(std::uint32_t format_code, std::uint32_t storage_schema_version) noexcept {
    return find_table(schema_data(), format_code, storage_schema_version);
}

const StructDecl* find_struct(std::string_view name) noexcept {
    return find_struct(schema_data(), name);
}

const CodecEntry* find_codec(std::uint32_t id) noexcept {
    return find_codec(schema_data(), id);
}

const DictionaryManifestEntry* find_dictionary(std::uint32_t id) noexcept {
    return find_dictionary(schema_data(), id);
}

const StreamKindEntry* find_stream_kind(StreamKind kind) noexcept {
    return find_stream_kind(schema_data(), kind);
}

const StreamKindEntry* find_stream_kind_code(std::uint32_t code) noexcept {
    return find_stream_kind_code(schema_data(), code);
}

std::span<const FieldDecl> fields_of(const FieldTable& table) noexcept {
    return fields_of(schema_data(), table);
}

std::span<const FieldDecl> fields_of(const StructDecl& decl) noexcept {
    return fields_of(schema_data(), decl);
}

const TypeNode& type_of(const FieldDecl& field) noexcept {
    return type_of(schema_data(), field);
}

const TypeNode& element_of(const TypeNode& list) noexcept {
    return element_of(schema_data(), list);
}

const StructDecl& struct_of(const TypeNode& type) noexcept {
    return struct_of(schema_data(), type);
}

std::span<const std::uint32_t> targets_of(const TypeNode& type) noexcept {
    return targets_of(schema_data(), type);
}

std::span<const std::string_view> omitted_of(const FieldTable& table) noexcept {
    return omitted_of(schema_data(), table);
}

bool is_allowed_write_format(const SchemaData& data, std::int64_t format) noexcept {
    const auto& bounds = data.configuration_bounds.write_format;
    if (bounds.min && format < *bounds.min) {
        return false;
    }
    return bounds.allowed.empty() ||
           std::find(bounds.allowed.begin(), bounds.allowed.end(), format) != bounds.allowed.end();
}

bool is_allowed_write_format(std::int64_t format) noexcept {
    return is_allowed_write_format(schema_data(), format);
}

}  // namespace neograph::program::detail::record_v3

#include <neograph/program/command_journal.h>

#include "canonical_json.h"
#include "record_v3_typed.h"
#include "../core/json_builder.h"

#include <charconv>
#include <limits>
#include <stdexcept>
#include <utility>

namespace neograph::program {
namespace {

bool is_plain_canonical_string(std::string_view value) noexcept {
    for (const unsigned char ch : value) {
        if (ch < 0x20u || ch == '"' || ch == '\\' || ch >= 0x80u) return false;
    }
    return true;
}

std::string encode_canonical_string(std::string_view value) {
    if (is_plain_canonical_string(value)) {
        std::string out;
        out.reserve(value.size() + 2);
        out.push_back('"');
        out.append(value);
        out.push_back('"');
        return out;
    }
    return detail::canonical_json_bytes(json(std::string(value)));
}

std::string format_u64(std::uint64_t value) {
    char buf[32];
    const auto [ptr, ec] = std::to_chars(buf, buf + sizeof(buf), value);
    (void)ec;
    return std::string(buf, static_cast<std::size_t>(ptr - buf));
}

std::string require_string(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value.at(key).is_string()) {
        throw std::invalid_argument("JavaScript command journal field '" + key +
                                    "' must be a string");
    }
    return value.at(key).get<std::string>();
}

std::uint64_t require_uint64(const json& value, std::string_view field) {
    const auto key = std::string(field);
    if (!value.contains(key) || !value.at(key).is_number_unsigned()) {
        throw std::invalid_argument("JavaScript command journal field '" + key +
                                    "' must be unsigned");
    }
    return value.at(key).get<std::uint64_t>();
}

std::uint32_t require_uint32(const json& value, std::string_view field) {
    const auto number = require_uint64(value, field);
    if (number > std::numeric_limits<std::uint32_t>::max()) {
        throw std::invalid_argument("JavaScript command journal integer exceeds uint32 range");
    }
    return static_cast<std::uint32_t>(number);
}

// Assemble canonical JSON for the coordinate body using the command's memoized canonical strings.
// Keys are in exact bytewise lexicographical order:
//   arguments, bundle_id, command_ordinal, effect_identity, import_slot, kind, protocol_version, source_site.
std::string coordinate_id_for(const ProgramJavaScriptCommandJournalEntryData& data) {
    const std::string_view args_canon = detail::JavaScriptCommandAccess::arguments_canonical_bytes(data.command);
    const std::string      bundle_q   = encode_canonical_string(data.bundle_id);
    const std::string      ord_s      = format_u64(data.command_ordinal);
    const std::string      eff_q =
        data.effect_identity ? encode_canonical_string(*data.effect_identity) : std::string("null");
    const std::string      slot_s = format_u64(data.command.import_slot());
    const std::string_view kind_s = to_string(data.command.kind());
    const std::string      pv_s   = format_u64(data.command.protocol_version());
    const std::string      site_q = encode_canonical_string(data.command.source_site());

    std::string payload;
    payload.reserve(128 + args_canon.size() + bundle_q.size() + ord_s.size() + eff_q.size() +
                    slot_s.size() + kind_s.size() + pv_s.size() + site_q.size());
    payload.append("{\"arguments\":");
    payload.append(args_canon);
    payload.append(",\"bundle_id\":");
    payload.append(bundle_q);
    payload.append(",\"command_ordinal\":");
    payload.append(ord_s);
    payload.append(",\"effect_identity\":");
    payload.append(eff_q);
    payload.append(",\"import_slot\":");
    payload.append(slot_s);
    payload.append(",\"kind\":\"");
    payload.append(kind_s);
    payload.append("\",\"protocol_version\":");
    payload.append(pv_s);
    payload.append(",\"source_site\":");
    payload.append(site_q);
    payload.push_back('}');
    return detail::sha256_identity("program-javascript-command-coordinate/v1", payload);
}

constexpr std::uint32_t SETTLED_MEMBERS_SCHEMA_VERSION = 2;
constexpr std::uint32_t AWAIT_STARTS_SCHEMA_VERSION    = 3;

// An entry uses the lowest version that holds its fields: one that carries
// await starts uses version 3 (#391), one that carries only settled members
// version 2 (#380), and every other entry keeps version 1, its bytes and id.
std::uint32_t storage_schema_version(const ProgramJavaScriptCommandJournalEntryData& data) {
    if (data.await_started_at) return AWAIT_STARTS_SCHEMA_VERSION;
    return data.settled_members ? SETTLED_MEMBERS_SCHEMA_VERSION
                                : ProgramJavaScriptCommandJournalEntry::MIN_STORAGE_SCHEMA_VERSION;
}

// Build `id` and full `canonical_bytes` in a single pass using precomputed JSON sub-serializations.
// Keys are in exact bytewise lexicographical order:
//   [await_started_at], bundle_id, command, command_ordinal, effect_identity, format, [id],
//   sequence, [settled_members], storage_schema_version, terminal_result.
void assemble_entry_id_and_canonical(const ProgramJavaScriptCommandJournalEntryData& data,
                                     std::string_view                                terminal_canon,
                                     std::string_view                                settled_canon,
                                     std::string_view                                await_canon,
                                     std::string&                                    out_id,
                                     std::string&                                    out_canonical) {
    const std::string      bundle_q = encode_canonical_string(data.bundle_id);
    const std::string_view cmd_c    = detail::JavaScriptCommandAccess::canonical_bytes(data.command);
    const std::string      ord_s    = format_u64(data.command_ordinal);
    const std::string      eff_q =
        data.effect_identity ? encode_canonical_string(*data.effect_identity) : std::string("null");
    const std::string      seq_s = format_u64(data.sequence);
    const std::string      ver_s = format_u64(storage_schema_version(data));

    std::string id_payload;
    id_payload.reserve(192 + await_canon.size() + bundle_q.size() + cmd_c.size() + ord_s.size() +
                       eff_q.size() + detail::kCommandJournalEntryFormat.size() + seq_s.size() +
                       settled_canon.size() + ver_s.size() + terminal_canon.size());
    id_payload.push_back('{');
    if (data.await_started_at) {
        id_payload.append("\"await_started_at\":");
        id_payload.append(await_canon);
        id_payload.push_back(',');
    }
    id_payload.append("\"bundle_id\":");
    id_payload.append(bundle_q);
    id_payload.append(",\"command\":");
    id_payload.append(cmd_c);
    id_payload.append(",\"command_ordinal\":");
    id_payload.append(ord_s);
    id_payload.append(",\"effect_identity\":");
    id_payload.append(eff_q);
    id_payload.append(",\"format\":\"");
    id_payload.append(detail::kCommandJournalEntryFormat);
    id_payload.push_back('"');
    const std::size_t id_insert_pos = id_payload.size();
    id_payload.append(",\"sequence\":");
    id_payload.append(seq_s);
    if (data.settled_members) {
        id_payload.append(",\"settled_members\":");
        id_payload.append(settled_canon);
    }
    id_payload.append(",\"storage_schema_version\":");
    id_payload.append(ver_s);
    id_payload.append(",\"terminal_result\":");
    id_payload.append(terminal_canon);
    id_payload.push_back('}');

    out_id = detail::sha256_identity("program-javascript-command-journal-entry/v1", id_payload);
    out_canonical.clear();
    out_canonical.reserve(id_payload.size() + 8 + out_id.size());
    out_canonical.append(id_payload, 0, id_insert_pos);
    out_canonical.append(",\"id\":\"");
    out_canonical.append(out_id);
    out_canonical.push_back('"');
    out_canonical.append(id_payload, id_insert_pos, id_payload.size() - id_insert_pos);
    neograph::detail::validate_canonical_json_text_limits(out_canonical);
}

}  // namespace

struct ProgramJavaScriptCommandJournalEntry::Impl {
    Impl(ProgramJavaScriptCommandJournalEntryData value,
         std::string_view                         terminal_canon,
         std::string_view                         settled_canon,
         std::string_view                         await_canon)
        : data(std::move(value)), coordinate_id(coordinate_id_for(data)) {
        assemble_entry_id_and_canonical(data, terminal_canon, settled_canon, await_canon, id,
                                        canonical_bytes);
    }

    Impl(ProgramJavaScriptCommandJournalEntryData value,
         std::string                              verified_id,
         std::string                              verified_canonical)
        : data(std::move(value)),
          coordinate_id(coordinate_id_for(data)),
          id(std::move(verified_id)),
          canonical_bytes(std::move(verified_canonical)) {}

    ProgramJavaScriptCommandJournalEntryData data;
    std::string                            coordinate_id;
    std::string                            id;
    std::string                            canonical_bytes;
};

namespace detail {

ProgramJavaScriptCommandJournalEntry CommandJournalEntryAccess::seal_parsed_owned(
    std::uint32_t                            schema_version,
    ProgramJavaScriptCommandJournalEntryData data,
    bool                                     check_stored_id,
    std::optional<std::string_view>          stored_id,
    std::string                              canonical_bytes,
    bool                                     already_owned) {
    if (schema_version < ProgramJavaScriptCommandJournalEntry::MIN_STORAGE_SCHEMA_VERSION ||
        schema_version > ProgramJavaScriptCommandJournalEntry::STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored JavaScript command journal schema unsupported");
    }
    if ((schema_version == AWAIT_STARTS_SCHEMA_VERSION) != data.await_started_at.has_value() ||
        (schema_version == SETTLED_MEMBERS_SCHEMA_VERSION && !data.settled_members.has_value()) ||
        (schema_version == ProgramJavaScriptCommandJournalEntry::MIN_STORAGE_SCHEMA_VERSION &&
         data.settled_members.has_value())) {
        throw std::invalid_argument(
            "Stored JavaScript command journal settled members or await starts disagree with its "
            "schema");
    }
    if (data.sequence == 0 || data.command_ordinal == 0) {
        throw std::invalid_argument(
            "JavaScript command journal sequence and ordinal must be positive");
    }
    if (!detail::is_sha256_identity(data.bundle_id)) {
        throw std::invalid_argument("JavaScript command journal bundle_id must be a sha256 identity");
    }
    if (data.effect_identity && !detail::is_sha256_identity(*data.effect_identity)) {
        throw std::invalid_argument(
            "JavaScript command journal effect_identity must be a sha256 identity");
    }

    std::string terminal_canon = "null";
    if (data.terminal_result) {
        if (!already_owned) {
            data.terminal_result = detail::owned_json_copy(*data.terminal_result);
        }
        // Results are intentionally opaque to this storage value. The runtime
        // validates the command-specific envelope before replay; when constructing
        // canonical bytes here, reuse this single serialization pass.
        if (canonical_bytes.empty()) {
            terminal_canon = detail::canonical_json_bytes(*data.terminal_result);
        } else {
            (void)detail::canonical_json_bytes(*data.terminal_result);
        }
    }

    std::string settled_canon;
    if (data.settled_members) {
        if (!already_owned) {
            data.settled_members = detail::owned_json_copy(*data.settled_members);
        }
        // Member results are opaque here as well; the runtime validates each
        // one before it replays the member.
        if (data.terminal_result || data.command.kind() != JavaScriptCommandKind::Join ||
            !data.settled_members->is_object() || data.settled_members->empty()) {
            throw std::invalid_argument(
                "JavaScript command journal settled members belong to a pending join");
        }
        if (canonical_bytes.empty()) {
            settled_canon = detail::canonical_json_bytes(*data.settled_members);
        } else {
            (void)detail::canonical_json_bytes(*data.settled_members);
        }
    }

    std::string await_canon;
    if (data.await_started_at) {
        if (!already_owned) {
            data.await_started_at = detail::owned_json_copy(*data.await_started_at);
        }
        const auto& starts = *data.await_started_at;
        if (data.terminal_result || !starts.is_object() || starts.empty()) {
            throw std::invalid_argument(
                "JavaScript command journal await starts belong to a pending command");
        }
        for (const auto& [operation_id, started_at] : starts.items()) {
            const bool milliseconds =
                started_at.is_number_unsigned() ||
                (started_at.is_number_integer() && started_at.get<std::int64_t>() >= 0);
            if (operation_id.empty() || !milliseconds) {
                throw std::invalid_argument(
                    "JavaScript command journal await start must be unsigned milliseconds");
            }
        }
        if (canonical_bytes.empty()) {
            await_canon = detail::canonical_json_bytes(*data.await_started_at);
        }
    }

    if (!canonical_bytes.empty()) {
        if (!stored_id.has_value()) {
            throw std::invalid_argument("JavaScript command journal field 'id' must be a string");
        }
        return ProgramJavaScriptCommandJournalEntry(
            std::make_shared<const ProgramJavaScriptCommandJournalEntry::Impl>(
                std::move(data), std::string(*stored_id), std::move(canonical_bytes)));
    }

    auto impl = std::make_shared<const ProgramJavaScriptCommandJournalEntry::Impl>(
        std::move(data), terminal_canon, settled_canon, await_canon);
    if (check_stored_id) {
        if (!stored_id.has_value()) {
            throw std::invalid_argument("JavaScript command journal field 'id' must be a string");
        }
        if (impl->id != *stored_id) {
            throw std::invalid_argument("Stored JavaScript command journal entry id mismatch");
        }
    }
    return ProgramJavaScriptCommandJournalEntry(std::move(impl));
}

ProgramJavaScriptCommandJournalEntry CommandJournalEntryAccess::seal_parsed(
    std::uint32_t                            schema_version,
    ProgramJavaScriptCommandJournalEntryData data,
    bool                                     check_stored_id,
    std::optional<std::string_view>          stored_id,
    std::string                              canonical_bytes) {
    return seal_parsed_owned(schema_version, std::move(data), check_stored_id, stored_id,
                             std::move(canonical_bytes), false);
}

std::size_t CommandJournalEntryAccess::held_bytes(const ProgramJavaScriptCommandJournalEntry& entry) noexcept {
    const ProgramJavaScriptCommandJournalEntry::Impl& impl = *entry.impl_;
    const ProgramJavaScriptCommandJournalEntryData&   data = impl.data;
    std::size_t bytes = sizeof(ProgramJavaScriptCommandJournalEntry::Impl) +
                        record_v3::string_heap_bytes(impl.canonical_bytes) +
                        JavaScriptCommandAccess::held_bytes(data.command) +
                        record_v3::string_heap_bytes(data.bundle_id) + record_v3::string_heap_bytes(impl.coordinate_id) +
                        record_v3::string_heap_bytes(impl.id);
    if (data.effect_identity) bytes += record_v3::string_heap_bytes(*data.effect_identity);
    for (const std::optional<json>* held : {&data.terminal_result, &data.settled_members, &data.await_started_at}) {
        if (held->has_value()) bytes += record_v3::document_bytes(**held);
    }
    return bytes;
}

}  // namespace detail

ProgramJavaScriptCommandJournalEntry::ProgramJavaScriptCommandJournalEntry(
    ProgramJavaScriptCommandJournalEntryData data)
    : impl_(detail::CommandJournalEntryAccess::seal_parsed_owned(
                storage_schema_version(data), std::move(data), false, std::nullopt, {}, false)
                .impl_) {}

ProgramJavaScriptCommandJournalEntry::ProgramJavaScriptCommandJournalEntry(
    std::shared_ptr<const Impl> impl)
    : impl_(std::move(impl)) {}

ProgramJavaScriptCommandJournalEntry ProgramJavaScriptCommandJournalEntry::parse(
    std::string_view stored_bytes) {
    const auto value = detail::parse_json_strict(stored_bytes);
    if (!value.is_object() || require_string(value, "format") != detail::kCommandJournalEntryFormat) {
        throw std::invalid_argument("Stored JavaScript command journal entry has unknown format");
    }
    detail::reject_unknown_fields(
        value, "Stored JavaScript command journal entry",
        {"format", "storage_schema_version", "id", "sequence", "bundle_id",
         "command_ordinal", "command", "effect_identity", "terminal_result",
         "settled_members", "await_started_at"});
    const auto schema_version = require_uint32(value, "storage_schema_version");
    if (schema_version < MIN_STORAGE_SCHEMA_VERSION || schema_version > STORAGE_SCHEMA_VERSION) {
        throw std::invalid_argument("Stored JavaScript command journal schema unsupported");
    }
    // Each version holds exactly the fields that select it.
    if ((schema_version == AWAIT_STARTS_SCHEMA_VERSION) != value.contains("await_started_at") ||
        (schema_version == SETTLED_MEMBERS_SCHEMA_VERSION && !value.contains("settled_members")) ||
        (schema_version == MIN_STORAGE_SCHEMA_VERSION && value.contains("settled_members"))) {
        throw std::invalid_argument(
            "Stored JavaScript command journal settled members or await starts disagree with its "
            "schema");
    }
    const auto& effect = value.at("effect_identity");
    std::optional<std::string> effect_identity;
    if (!effect.is_null()) effect_identity = require_string(value, "effect_identity");
    const auto& result = value.at("terminal_result");
    std::optional<json> terminal_result;
    if (!result.is_null()) terminal_result = detail::owned_json_copy(result);

    ProgramJavaScriptCommandJournalEntryData data{
        require_uint64(value, "sequence"),
        require_string(value, "bundle_id"),
        require_uint64(value, "command_ordinal"),
        JavaScriptCommand::from_json(value.at("command")),
        std::move(effect_identity),
        std::move(terminal_result),
        value.contains("settled_members")
            ? std::optional<json>(detail::owned_json_copy(value.at("settled_members")))
            : std::nullopt,
        value.contains("await_started_at")
            ? std::optional<json>(detail::owned_json_copy(value.at("await_started_at")))
            : std::nullopt};
    const std::optional<std::string> stored_id =
        (value.contains("id") && value.at("id").is_string())
            ? std::optional<std::string>(value.at("id").get<std::string>())
            : std::nullopt;
    return detail::CommandJournalEntryAccess::seal_parsed_owned(schema_version, std::move(data), true,
                                                              stored_id, {}, true);
}

std::uint64_t ProgramJavaScriptCommandJournalEntry::sequence() const noexcept {
    return impl_->data.sequence;
}

const std::string& ProgramJavaScriptCommandJournalEntry::bundle_id() const noexcept {
    return impl_->data.bundle_id;
}

std::uint64_t ProgramJavaScriptCommandJournalEntry::command_ordinal() const noexcept {
    return impl_->data.command_ordinal;
}

const JavaScriptCommand& ProgramJavaScriptCommandJournalEntry::command() const noexcept {
    return impl_->data.command;
}

std::optional<std::string> ProgramJavaScriptCommandJournalEntry::effect_identity() const {
    return impl_->data.effect_identity;
}

std::optional<json> ProgramJavaScriptCommandJournalEntry::terminal_result() const {
    return impl_->data.terminal_result
               ? std::optional<json>(detail::owned_json_copy(*impl_->data.terminal_result))
               : std::nullopt;
}

std::optional<json> ProgramJavaScriptCommandJournalEntry::settled_members() const {
    return impl_->data.settled_members
               ? std::optional<json>(detail::owned_json_copy(*impl_->data.settled_members))
               : std::nullopt;
}

std::optional<json> ProgramJavaScriptCommandJournalEntry::await_started_at() const {
    return impl_->data.await_started_at
               ? std::optional<json>(detail::owned_json_copy(*impl_->data.await_started_at))
               : std::nullopt;
}

bool ProgramJavaScriptCommandJournalEntry::pending() const noexcept {
    return !impl_->data.terminal_result.has_value();
}

bool ProgramJavaScriptCommandJournalEntry::completed() const noexcept {
    return impl_->data.terminal_result.has_value();
}

const std::string& ProgramJavaScriptCommandJournalEntry::coordinate_id() const noexcept {
    return impl_->coordinate_id;
}

const std::string& ProgramJavaScriptCommandJournalEntry::id() const noexcept {
    return impl_->id;
}

std::string ProgramJavaScriptCommandJournalEntry::serialize_canonical() const {
    return impl_->canonical_bytes;
}

std::string_view detail::CommandJournalEntryAccess::canonical_bytes(
    const ProgramJavaScriptCommandJournalEntry& entry) noexcept {
    return entry.impl_->canonical_bytes;
}

}  // namespace neograph::program

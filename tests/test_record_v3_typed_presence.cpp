#include "fixtures/record_v3_cases.h"
#include "fixtures/record_v3_oracle.h"
#include "record_v3_cbor.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_segment.h"
#include "record_v3_tuple.h"
#include "record_v3_typed.h"

#include "../src/core/canonical_json.h"

#include <gtest/gtest.h>

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The typed decoder against the field tables, slot by slot. For every table of a typed format and every member, the
// tuple of each fixture record is changed in one slot, and the typed decoder must treat the changed tuple as the table
// says: a member the table calls required cannot be a null slot, a member that requires a sibling is present exactly
// when the sibling is, a member that stands for none by a null slot cannot be an empty value, and a slot that is not
// of the member's shape or is missing is refused. Where the table lets the slot be null, the decoder must accept the
// record exactly when today's parser accepts the record the tuple stands for. Each (table, member) is its own test
// instance; members below a struct or a list are changed inside the instance of the top member that holds them.

namespace neograph::program::detail::record_v3 {
namespace {

constexpr RecordLimits kLimits{300};

StreamScope scope_of(StreamKind kind, std::uint64_t sequence = 1) {
    return StreamScope{kind, sequence, {}, {}};
}

struct EncodedTree {
    std::vector<StreamScope>               scopes;
    std::vector<std::vector<SegmentEntry>> entries;
    EntryRef                               root;
    std::vector<std::vector<std::size_t>>  peers;
};

// `text` and the records it embeds, one segment per stream, the root's first.
EncodedTree encode_tree(std::string_view text, StreamKind root_stream) {
    TransactionEncoder                encoder(kLimits);
    std::vector<StreamScope>          scopes;
    std::map<StreamKind, std::size_t> seg_by_kind;
    const auto                        segment_of_kind = [&](StreamKind kind) -> std::optional<std::size_t> {
        const auto it = seg_by_kind.find(kind);
        if (it != seg_by_kind.end()) return it->second;
        StreamScope       sc  = scope_of(kind);
        const std::size_t idx = encoder.add_segment(sc);
        scopes.push_back(std::move(sc));
        seg_by_kind[kind] = idx;
        return idx;
    };
    const std::size_t root_segment = *segment_of_kind(root_stream);
    const EntryRef    root         = encoder.add_record_tree(root_segment, text, segment_of_kind);
    std::vector<std::vector<std::size_t>> peers;
    for (std::size_t s = 0; s < encoder.segment_count(); ++s) peers.push_back(encoder.peers(s));
    return EncodedTree{std::move(scopes), encoder.finish(), root, std::move(peers)};
}

TransactionDecoder make_decoder(const EncodedTree& tree, const std::vector<std::vector<SegmentEntry>>& entries) {
    TransactionDecoder decoder(kLimits);
    for (std::size_t s = 0; s < tree.scopes.size(); ++s) {
        (void)decoder.add_segment(tree.scopes[s], entries[s],
                                  s < tree.peers.size() ? tree.peers[s] : std::vector<std::size_t>{});
    }
    return decoder;
}

std::vector<std::string> split_tuple(std::string_view tuple) {
    CborReader               reader(tuple);
    const std::uint64_t      count = reader.read_array();
    std::vector<std::string> items;
    items.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) items.emplace_back(reader.read_item(kLimits.max_depth));
    EXPECT_TRUE(reader.at_end());
    return items;
}

std::string join_tuple(const std::vector<std::string>& items) {
    std::string out;
    cbor_append_array_head(out, items.size());
    for (const auto& item : items) out.append(item);
    return out;
}

bool is_null_item(std::string_view item) {
    CborReader reader(item);
    return reader.next_is_null();
}

bool is_envelope(const TypeNode& type) {
    return type.kind == FieldKind::Format || type.kind == FieldKind::Version || type.kind == FieldKind::SelfId;
}

std::string test_name_of(std::string_view text) {
    std::string out;
    for (const char c : text) out.push_back(std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
    return out;
}

std::string table_label(const FieldTable& table) {
    const FormatEntry* fmt = find_format_code(table.format_code);
    return std::string(fmt == nullptr ? std::string_view("?") : fmt->format) + "/v" +
           std::to_string(table.storage_schema_version);
}

// The cases of tests/fixtures/record_v3_cases.h under the table each one belongs to, by the format and version the
// case names.
using Json = neograph::json;

std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<record_v3_cases::Case>> build_corpus() {
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<record_v3_cases::Case>> out;
    for (auto& c : record_v3_cases::cases()) {
        const Json         value = neograph::detail::parse_json_strict(c.text);
        const std::string  format_key(schema_data().format_member);
        const FormatEntry* fmt = find_format(value[format_key].get<std::string_view>());
        if (fmt == nullptr) continue;
        const auto version = static_cast<std::uint32_t>(value[std::string(fmt->version_member)].get<unsigned long long>());
        out[{fmt->code, version}].push_back(std::move(c));
    }
    return out;
}

const std::vector<record_v3_cases::Case>& cases_of(const FieldTable& table) {
    static const auto corpus = build_corpus();
    static const std::vector<record_v3_cases::Case> none;
    const auto it = corpus.find({table.format_code, table.storage_schema_version});
    return it == corpus.end() ? none : it->second;
}

// The tables whose format the typed decoder reads, and the members of each that take a slot of the tuple.
std::vector<std::pair<std::size_t, std::size_t>> member_targets() {
    std::vector<std::pair<std::size_t, std::size_t>> out;
    for (std::size_t t = 0; t < schema_data().tables.size(); ++t) {
        const FieldTable& table = schema_data().tables[t];
        if (!is_typed_format_code(table.format_code)) continue;
        const auto fields = fields_of(table);
        for (std::size_t f = 0; f < fields.size(); ++f) {
            if (!is_envelope(type_of(fields[f]))) out.emplace_back(t, f);
        }
    }
    return out;
}

// One list of members of a tuple or a struct, and what its slots hold.
struct Level {
    std::span<const FieldDecl> fields;
    std::vector<int>           slot_of;  // per member, its position in the tuple, or -1 for an envelope member
    std::vector<bool>          is_null;  // per member, whether its slot is null
};

// One member of the record at one place: where its slot is, and the list of members it belongs to.
struct Place {
    std::vector<std::size_t> slots;  // the slot position at each step down from the root tuple
    std::string              label;  // the members' names down from the record, list positions in brackets
    std::size_t              member = 0;
    std::shared_ptr<const Level> level;
    std::string              item;  // the slot's bytes in the unchanged tuple

    const FieldDecl& field() const { return level->fields[member]; }
};

void collect(std::span<const FieldDecl> fields, bool is_table, std::string_view tuple,
             const std::vector<std::size_t>& prefix, const std::string& label_prefix, std::vector<Place>& out) {
    const std::vector<std::string> items = split_tuple(tuple);
    auto level = std::make_shared<Level>();
    level->fields = fields;
    int next      = 0;
    for (const FieldDecl& field : fields) {
        if (is_table && is_envelope(type_of(field))) {
            level->slot_of.push_back(-1);
            level->is_null.push_back(false);
            continue;
        }
        level->slot_of.push_back(next);
        level->is_null.push_back(static_cast<std::size_t>(next) < items.size() && is_null_item(items[next]));
        ++next;
    }
    if (static_cast<std::size_t>(next) != items.size()) return;  // not the shape the table declares
    for (std::size_t i = 0; i < fields.size(); ++i) {
        if (level->slot_of[i] < 0) continue;
        const std::size_t slot = static_cast<std::size_t>(level->slot_of[i]);
        Place place;
        place.slots  = prefix;
        place.slots.push_back(slot);
        place.label  = label_prefix + (label_prefix.empty() ? "" : ".") + std::string(fields[i].name);
        place.member = i;
        place.level  = level;
        place.item   = items[slot];
        out.push_back(place);
        if (level->is_null[i]) continue;
        const TypeNode& type = type_of(fields[i]);
        if (type.kind == FieldKind::Struct) {
            collect(fields_of(struct_of(type)), false, items[slot], place.slots, place.label, out);
        } else if (type.kind == FieldKind::List && element_of(type).kind == FieldKind::Struct) {
            const std::vector<std::string> elements = split_tuple(items[slot]);
            for (std::size_t e = 0; e < elements.size(); ++e) {
                std::vector<std::size_t> element_prefix = place.slots;
                element_prefix.push_back(e);
                collect(fields_of(struct_of(element_of(type))), false, elements[e], element_prefix,
                        place.label + "[" + std::to_string(e) + "]", out);
            }
        }
    }
}

// `tuple` with the item at `slots` replaced by `edit`'s result, or removed when `edit` gives none.
std::string with_slot(std::string_view tuple, const std::vector<std::size_t>& slots, std::size_t depth,
                      const std::function<std::optional<std::string>()>& edit) {
    std::vector<std::string> items = split_tuple(tuple);
    const std::size_t        at    = slots[depth];
    if (depth + 1 == slots.size()) {
        if (const auto replacement = edit()) {
            items[at] = *replacement;
        } else {
            items.erase(items.begin() + static_cast<std::ptrdiff_t>(at));
        }
    } else {
        items[at] = with_slot(items[at], slots, depth + 1, edit);
    }
    return join_tuple(items);
}

std::string null_item() {
    std::string out;
    cbor_append_null(out);
    return out;
}

// An item that is not of the shape the member's type reads.
std::optional<std::string> wrong_shape_of(const TypeNode& type) {
    std::string out;
    switch (type.kind) {
        case FieldKind::UInt:
        case FieldKind::Int:
            cbor_append_text(out, "x");
            return out;
        case FieldKind::Json:
        case FieldKind::Format:
        case FieldKind::Version:
        case FieldKind::SelfId:
            return std::nullopt;  // every item is a JSON value; an envelope member has no slot
        default:
            cbor_append_uint(out, 0);
            return out;
    }
}

// The empty value of a member that stands for none by a null slot: empty text, or empty bytes.
std::optional<std::string> empty_value_of(const TypeNode& type) {
    std::string out;
    switch (type.kind) {
        case FieldKind::Text:
        case FieldKind::Token:
            cbor_append_text(out, "");
            return out;
        case FieldKind::Digest:
        case FieldKind::Link:
            cbor_append_bytes(out, "");
            return out;
        default:
            return std::nullopt;
    }
}

struct Decoded {
    bool                             accepted = false;
    std::optional<RecordV3ErrorCode> code;
    std::string                      what;
};

Decoded decode_entry(const EncodedTree& tree, const SegmentEntry& changed) {
    auto entries                         = tree.entries;
    entries[tree.root.segment][tree.root.index] = changed;
    Decoded result;
    try {
        TransactionDecoder decoder = make_decoder(tree, entries);
        (void)decode_typed(decoder, tree.root.segment, tree.root.index);
        result.accepted = true;
    } catch (const RecordV3Error& error) {
        result.code = error.code();
        result.what = error.what();
    } catch (const std::exception& error) {
        result.what = error.what();
    }
    return result;
}

bool parser_accepts(std::string_view format, const std::string& text) {
    try {
        (void)record_v3_oracle::todays_parse(format, text);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

// The text of the record that the changed tuple stands for, carrying the id its content gives; none when the tuple
// does not rebuild to a record, and then the changed entry's own id is left as it was.
std::optional<std::string> record_of(const EncodedTree& tree, SegmentEntry& changed, const FormatEntry& fmt) {
    auto entries                                = tree.entries;
    entries[tree.root.segment][tree.root.index] = changed;
    std::string text;
    try {
        TransactionDecoder decoder = make_decoder(tree, entries);
        text                       = decoder.rebuild(tree.root.segment, tree.root.index);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    if (!fmt.own_id) return text;
    try {
        Json              object = neograph::detail::parse_json_strict(text);
        const std::string id     = compute_own_id(text);
        object[std::string(fmt.self_member)] = id;
        changed.own_id                       = own_id_bytes(id);
        return neograph::detail::canonical_json_bytes(object);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

enum class Want { Refused, PresenceMismatch, TupleLengthMismatch, AgreesWithParser };

const char* name_of(Want want) {
    switch (want) {
        case Want::Refused: return "refused";
        case Want::PresenceMismatch: return "refused as a presence mismatch";
        case Want::TupleLengthMismatch: return "refused as a tuple length mismatch";
        case Want::AgreesWithParser: return "accepted exactly when today's parser accepts the record";
    }
    return "?";
}

std::string describe(const Decoded& decoded) {
    if (decoded.accepted) return "accepted";
    return "refused (" + (decoded.code ? std::string(to_string(*decoded.code)) : std::string("not a tuple error")) +
           ": " + decoded.what + ")";
}

class Probe {
public:
    Probe(const FieldTable& table, const FormatEntry& fmt, const record_v3_cases::Case& c, const EncodedTree& tree)
        : table_(table), fmt_(fmt), case_(c), tree_(tree) {}

    void check(const Place& place) const {
        const FieldDecl& field = place.field();
        const TypeNode&  type  = type_of(field);
        const Level&     level = *place.level;

        // The slot is missing.
        change(place, "slot missing", std::nullopt, Want::TupleLengthMismatch);

        // The slot is not of the member's shape.
        if (const auto shape = wrong_shape_of(type)) change(place, "slot of another shape", shape, Want::Refused);

        // The slot is an empty value where the table gives none a null slot.
        if (field.presence == Presence::EmptyMeansNone) {
            if (const auto empty = empty_value_of(type)) {
                // An empty token is refused as a token before it is read as a presence.
                change(place, "slot empty instead of null", empty,
                       type.kind == FieldKind::Text ? Want::PresenceMismatch : Want::Refused);
            }
        }

        // The slot is null.
        if (!level.is_null[place.member]) change(place, "slot null", null_item(), null_want(place));
    }

private:
    // What the table says of a null slot at this place.
    Want null_want(const Place& place) const {
        const Level&     level = *place.level;
        const FieldDecl& field = place.field();
        const TypeNode&  type  = type_of(field);
        // Another member requires this one, and is set.
        for (std::size_t g = 0; g < level.fields.size(); ++g) {
            if (level.fields[g].requires_field == place.member && !level.is_null[g]) return Want::PresenceMismatch;
        }
        if (field.requires_field != kNoIndex) {
            // This member requires a sibling that is set.
            if (!level.is_null[field.requires_field] &&
                (field.presence == Presence::Required || field.presence == Presence::AbsentUnlessSet)) {
                return Want::PresenceMismatch;
            }
            return Want::AgreesWithParser;
        }
        if (field.presence == Presence::Required && type.kind != FieldKind::Json) return Want::PresenceMismatch;
        return Want::AgreesWithParser;
    }

    void change(const Place& place, const std::string& what, const std::optional<std::string>& item, Want want) const {
        SegmentEntry changed = tree_.entries[tree_.root.segment][tree_.root.index];
        changed.tuple        = with_slot(changed.tuple, place.slots, 0, [&] { return item; });
        const std::string where = table_label(table_) + " (case " + case_.name + "), member " + place.label + ", " + what;

        if (want != Want::AgreesWithParser) {
            // When the tuple still rebuilds to a record, the record carries the id its content gives, so that only
            // the typed reading of the slot can refuse it; a tuple that does not rebuild is refused by the rebuild.
            const bool    rebuilds = record_of(tree_, changed, fmt_).has_value();
            const Decoded got      = decode_entry(tree_, changed);
            bool          ok       = !got.accepted;
            if (want == Want::PresenceMismatch && !rebuilds) ok = ok && got.code == RecordV3ErrorCode::PresenceMismatch;
            if (want == Want::TupleLengthMismatch) ok = ok && got.code == RecordV3ErrorCode::TupleLengthMismatch;
            EXPECT_TRUE(ok) << where << ": expected the typed decoder to leave it " << name_of(want) << ", observed "
                            << describe(got) << (rebuilds ? " (the tuple rebuilds to a record)" : "");
            return;
        }

        const std::optional<std::string> text = record_of(tree_, changed, fmt_);
        if (!text) {
            ADD_FAILURE() << where << ": the table lets the slot be null, but the tuple does not rebuild to a record";
            return;
        }
        const bool    parser = parser_accepts(fmt_.format, *text);
        const Decoded got    = decode_entry(tree_, changed);
        EXPECT_EQ(got.accepted, parser) << where << ": expected the typed decoder to be " << name_of(want)
                                        << " (today's parser " << (parser ? "accepts" : "refuses") << "), observed "
                                        << describe(got);
    }

    const FieldTable&            table_;
    const FormatEntry&           fmt_;
    const record_v3_cases::Case& case_;
    const EncodedTree&           tree_;
};

}  // namespace

class RecordV3TypedPresence : public ::testing::TestWithParam<std::pair<std::size_t, std::size_t>> {};

TEST_P(RecordV3TypedPresence, SlotsFollowTheTable) {
    const FieldTable& table = schema_data().tables[GetParam().first];
    const auto        fields = fields_of(table);
    ASSERT_FALSE(cases_of(table).empty()) << table_label(table) << " has no case in record_v3_cases.h";
    const FormatEntry* const fmt = find_format_code(table.format_code);
    ASSERT_NE(fmt, nullptr);

    // The slot position of the member among the slots of the tuple.
    std::size_t top_slot = 0;
    for (std::size_t i = 0; i < GetParam().second; ++i) {
        if (!is_envelope(type_of(fields[i]))) ++top_slot;
    }

    for (const auto& c : cases_of(table)) {
        const EncodedTree tree = encode_tree(c.text, fmt->owning_stream);
        const SegmentEntry& root = tree.entries[tree.root.segment][tree.root.index];
        std::vector<Place> places;
        collect(fields, true, root.tuple, {}, {}, places);
        ASSERT_FALSE(places.empty()) << table_label(table) << " (case " << c.name << ")";
        const Probe probe(table, *fmt, c, tree);
        for (const Place& place : places) {
            if (place.slots.front() == top_slot) probe.check(place);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Members, RecordV3TypedPresence, ::testing::ValuesIn(member_targets()),
                         [](const ::testing::TestParamInfo<std::pair<std::size_t, std::size_t>>& info) {
                             const FieldTable& table = schema_data().tables[info.param.first];
                             return test_name_of(table_label(table)) + "_" +
                                    test_name_of(fields_of(table)[info.param.second].name);
                         });

}  // namespace neograph::program::detail::record_v3

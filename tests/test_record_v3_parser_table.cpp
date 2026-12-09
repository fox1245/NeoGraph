#include "fixtures/record_v3_cases.h"
#include "fixtures/record_v3_oracle.h"
#include "record_v3_error.h"
#include "record_v3_schema.h"
#include "record_v3_tuple.h"

#include "../src/core/canonical_json.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Every parser of today's record formats against the field tables: a record a parser accepts fits its table, a member
// a table calls required is needed by the parser, and a member a table calls optional is optional. Each (table,
// member) is its own test instance, and every table must have a case in tests/fixtures/record_v3_cases.h.

namespace neograph::program::detail::record_v3 {
namespace {

using Json = neograph::json;

// A step into a record: a member name, or a position in a list.
struct Step {
    bool        is_index = false;
    std::string key;
    std::size_t position = 0;
};
using Path = std::vector<Step>;

Step member_step(std::string_view name) {
    return Step{false, std::string(name), 0};
}

Step index_step(std::size_t position) {
    return Step{true, {}, position};
}

std::string describe(const Path& path) {
    std::string out;
    for (const Step& step : path) {
        if (step.is_index) {
            out += "[" + std::to_string(step.position) + "]";
        } else {
            if (!out.empty()) out += ".";
            out += step.key;
        }
    }
    return out;
}

// The member names of a path, without list positions: how a rule names a member below a list.
std::string names_of(const Path& path) {
    std::string out;
    for (const Step& step : path) {
        if (step.is_index) continue;
        if (!out.empty()) out += ".";
        out += step.key;
    }
    return out;
}

// A copy of `value` in which the object at `path` is changed by `edit`. The record is rebuilt along the path, so no
// handle into it is kept.
template <typename Edit>
Json rebuilt(const Json& value, const Path& path, std::size_t depth, const Edit& edit) {
    if (depth == path.size()) {
        Json copy = value;
        edit(copy);
        return copy;
    }
    const Step& step = path[depth];
    if (step.is_index) {
        Json out = Json::array();
        for (std::size_t i = 0; i < value.size(); ++i) {
            out.push_back(i == step.position ? rebuilt(value[i], path, depth + 1, edit) : Json(value[i]));
        }
        return out;
    }
    Json out = Json::object();
    for (const auto& [key, member] : value.items()) {
        const std::string name(key);
        out[name] = name == step.key ? rebuilt(member, path, depth + 1, edit) : Json(member);
    }
    return out;
}

// The value the path leads to, or null when the record has no such place.
Json read_at(const Json& value, const Path& path, std::size_t depth = 0) {
    if (depth == path.size()) return Json(value);
    const Step& step = path[depth];
    if (step.is_index) {
        if (!value.is_array() || step.position >= value.size()) return Json(nullptr);
        return read_at(value[step.position], path, depth + 1);
    }
    if (!value.is_object() || !value.contains(step.key)) return Json(nullptr);
    return read_at(value[step.key], path, depth + 1);
}

std::string test_name_of(std::string_view text) {
    std::string out;
    for (const char c : text) {
        out.push_back(std::isalnum(static_cast<unsigned char>(c)) != 0 ? c : '_');
    }
    return out;
}

const FormatEntry* format_of(const Json& record) {
    const std::string key(schema_data().format_member);
    if (!record.is_object() || !record.contains(key) || !record[key].is_string()) return nullptr;
    return find_format(record[key].get<std::string_view>());
}

std::uint32_t version_of(const Json& record, const FormatEntry& fmt) {
    return static_cast<std::uint32_t>(record[std::string(fmt.version_member)].get<unsigned long long>());
}

// The cases of tests/fixtures/record_v3_cases.h, placed under the table each one belongs to by the format and version
// it names.
struct Corpus {
    std::vector<record_v3_cases::Case>                                    cases;
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::size_t>> by_table;
    std::vector<std::string>                                              unplaced;
};

Corpus build_corpus() {
    Corpus corpus;
    corpus.cases = record_v3_cases::cases();
    for (std::size_t i = 0; i < corpus.cases.size(); ++i) {
        const auto& c = corpus.cases[i];
        try {
            const Json         value = neograph::detail::parse_json_strict(c.text);
            const FormatEntry* fmt   = format_of(value);
            if (fmt == nullptr) {
                corpus.unplaced.push_back(c.name);
                continue;
            }
            corpus.by_table[{fmt->code, version_of(value, *fmt)}].push_back(i);
        } catch (const std::exception&) {
            corpus.unplaced.push_back(c.name);
        }
    }
    return corpus;
}

const Corpus& corpus() {
    static const Corpus value = build_corpus();
    return value;
}

std::vector<const record_v3_cases::Case*> cases_of(const FieldTable& table) {
    std::vector<const record_v3_cases::Case*> out;
    const auto it = corpus().by_table.find({table.format_code, table.storage_schema_version});
    if (it == corpus().by_table.end()) return out;
    for (const std::size_t index : it->second) out.push_back(&corpus().cases[index]);
    return out;
}

std::string table_label(const FieldTable& table) {
    const FormatEntry* fmt = find_format_code(table.format_code);
    return std::string(fmt == nullptr ? std::string_view("?") : fmt->format) + "/v" +
           std::to_string(table.storage_schema_version);
}

enum class Outcome { Accepted, Refused, Foreign };

const char* name_of(Outcome outcome) {
    switch (outcome) {
        case Outcome::Accepted: return "accepted";
        case Outcome::Refused: return "refused";
        case Outcome::Foreign: return "threw something that is not a std::exception";
    }
    return "?";
}

// What today's parser of the format does with the text, read against the sibling records the case names.
Outcome observe(const record_v3_cases::Case& c, const FormatEntry& fmt, const std::string& text) {
    try {
        (void)record_v3_oracle::todays_parse(fmt.format, text, c.context);
        return Outcome::Accepted;
    } catch (const std::exception&) {
        return Outcome::Refused;
    } catch (...) {
        return Outcome::Foreign;
    }
}

// The text of a changed record. A record with an own id carries the id its changed content gives, so that a refusal
// comes from the member check and not from a wrong id; `reseal` is false when the change is to the id member itself.
std::string text_of(const FormatEntry& fmt, Json object, bool reseal) {
    std::string text = neograph::detail::canonical_json_bytes(object);
    if (!reseal || !fmt.own_id) return text;
    std::string id;
    try {
        id = compute_own_id(text);
    } catch (const RecordV3Error&) {
        return text;
    }
    if (id.empty()) return text;
    object[std::string(fmt.self_member)] = id;
    return neograph::detail::canonical_json_bytes(object);
}

std::string zero_identity() {
    return "sha256:" + std::string(64, '0');
}

// A small value of the declared type: a zero number, an empty text, a zero digest, an empty list or object, and a
// struct whose declared members carry their own small values.
Json small_value(const TypeNode& type, std::size_t depth = 0) {
    switch (type.kind) {
        case FieldKind::Bool:
            return Json(false);
        case FieldKind::Text:
        case FieldKind::Format:
        case FieldKind::EmbeddedText:
            return Json("");
        case FieldKind::Token:
            return Json("x");
        case FieldKind::Digest:
        case FieldKind::SelfId:
        case FieldKind::Link:
            return Json(zero_identity());
        case FieldKind::Json:
        case FieldKind::UInt:
        case FieldKind::Int:
        case FieldKind::Version:
            return Json(0);
        case FieldKind::Embedded:
            return Json::object();
        case FieldKind::List:
            return Json::array();
        case FieldKind::Struct: {
            if (depth >= 8) return Json::object();
            Json object = Json::object();
            for (const FieldDecl& field : fields_of(struct_of(type))) {
                const std::string key(field.name);
                if (field.presence == Presence::Nullable) {
                    object[key] = Json(nullptr);
                } else if (field.presence == Presence::EmptyMeansNone) {
                    object[key] = "";
                } else {
                    object[key] = small_value(type_of(field), depth + 1);
                }
            }
            return object;
        }
    }
    return Json(nullptr);
}

// A member name that no table of the format lists.
std::string undeclared_member_name(std::uint32_t format_code) {
    std::set<std::string> members;
    for (const FieldTable& table : schema_data().tables) {
        if (table.format_code != format_code) continue;
        for (const FieldDecl& field : fields_of(table)) members.insert(std::string(field.name));
    }
    std::string candidate = "undeclared_member";
    while (members.count(candidate) != 0) candidate.push_back('_');
    return candidate;
}


// A member the table calls absent-unless-set whose absence the parser refuses in one case, because another rule of the
// record needs it there. Each entry names the case, the member below the record (list positions left out) and the rule.
struct SemanticRule {
    std::string_view case_name;
    std::string_view member;
    std::string_view reason;
};

const std::vector<SemanticRule>& semantic_rules() {
    static const std::vector<SemanticRule> rules = {
        {"publication_v7", "run_lineage", "a publication that records a replay source needs the run lineage (validate_pub)"},
        {"publication_v7_synthesis", "run_lineage",
         "a publication that records a replay source needs the run lineage (validate_pub)"},
        {"publication_v8_lineage", "child_relations.expected_epoch",
         "a child relation part names at least one of its members (parse_relation_part)"},
        {"publication_v8_fenced", "child_relations.expected_epoch",
         "a child relation part names at least one of its members (parse_relation_part)"},
        {"publication_v8_bare", "child_relations.expected_epoch",
         "a child relation part names at least one of its members (parse_relation_part)"},
        {"relation_open", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_open", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_completed", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_completed", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_completed", "child.terminal_result",
         "a completed child carries its terminal result (validate_child_shape)"},
        {"relation_replaced", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_replaced", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_replaced", "child.terminal_result",
         "a completed child carries its terminal result (validate_child_shape)"},
        {"relation_replaced", "child.terminal_generation",
         "a result of another run than the child's own carries a generation of 2 or more (validate_child_shape)"},
        {"relation_v2_open", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_v2_open", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_v2_completed", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_v2_completed", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_v2_completed", "child.terminal_result",
         "a completed child carries its terminal result (validate_child_shape)"},
        {"relation_v2_replaced", "child.invocation.parent_run_id", "a relation row's child binds its parent (validate)"},
        {"relation_v2_replaced", "child.invocation.child_depth", "a relation row's child binds its parent (validate)"},
        {"relation_v2_replaced", "child.terminal_result",
         "a completed child carries its terminal result (validate_child_shape)"},
        {"relation_v2_replaced", "child.terminal_generation",
         "a result of another run than the child's own carries a generation of 2 or more (validate_child_shape)"},
        {"run_record_with_children", "children.invocation.parent_run_id",
         "a child of a run record binds its parent (validate_legacy_children)"},
        {"run_record_with_children", "children.invocation.child_depth",
         "a child of a run record binds its parent (validate_legacy_children)"},
        {"run_record_v4_children", "children.invocation.parent_run_id",
         "a child of a run record binds its parent (validate_legacy_children)"},
        {"run_record_v4_children", "children.invocation.child_depth",
         "a child of a run record binds its parent (validate_legacy_children)"},
        {"run_record_v4_children", "children.terminal_result",
         "a completed child carries its terminal result (validate_child_shape)"},
        {"run_record_v4_children", "children.terminal_generation",
         "a result of another run than the child's own carries a generation of 2 or more (validate_child_shape)"},
        {"context_artifact_v2_class", "stability_class",
         "a version 2 artifact declares at least one member of that version (parse_json)"},
        {"context_artifact_v2_anchor", "anchor_mode",
         "a version 2 artifact declares at least one member of that version (parse_json)"},
        {"context_epoch_v1_successor", "predecessor_id", "an epoch past the first names its predecessor (create)"},
        {"context_epoch_v2_stable_first", "predecessor_id", "an epoch past the first names its predecessor (create)"},
        {"context_epoch_v2_stable_first", "ordered_artifact_ids",
         "the stable-first layout records ordered_artifact_ids (create)"},
        {"context_epoch_v2_extends", "predecessor_id", "an epoch past the first names its predecessor (create)"},
        {"context_epoch_v2_extends", "ordered_artifact_ids",
         "an epoch that extends its predecessor records ordered_artifact_ids (create)"},
        {"context_epoch_v2_breaks", "prefix_claim",
         "break_reason belongs to a claim that breaks, and only to it (create)"},
        {"context_epoch_v2_breaks", "break_reason",
         "break_reason belongs to a claim that breaks, and only to it (create)"},
        {"context_receipt_v2_family", "encoder_family",
         "a version 2 receipt records at least one member of that version (parse_json)"},
        {"context_receipt_v2_assembled", "prefix_boundary", "prefix_digest needs its prefix_boundary (create_structural)"},
        {"context_receipt_v2_assembled", "break_reason",
         "a receipt's break_reason is its epoch's (validate_context_assembly_receipt)"},
    };
    return rules;
}

const SemanticRule* rule_for(std::string_view case_name, std::string_view member) {
    for (const SemanticRule& rule : semantic_rules()) {
        if (rule.case_name == case_name && rule.member == member) return &rule;
    }
    return nullptr;
}

// One case of one table, and the changes tried on it.
class CaseProbe {
public:
    CaseProbe(const record_v3_cases::Case& c, const FormatEntry& fmt, const FieldTable& table, Json record,
              std::set<std::string>* rule_hits = nullptr)
        : case_(c), fmt_(fmt), table_(table), record_(std::move(record)), rule_hits_(rule_hits) {}

    const Json& record() const { return record_; }

    // The record after `change`, which edits the object at `path` of a copy of the case's record; `reseal` as in
    // text_of.
    template <typename Change>
    void expect(Outcome wanted, bool reseal, const std::string& what, const Path& path, const Change& change) const {
        Json changed = rebuilt(record_, path, 0, change);
        const Outcome got = observe(case_, fmt_, text_of(fmt_, std::move(changed), reseal));
        EXPECT_EQ(got, wanted) << table_label(table_) << " (case " << case_.name << "): " << what << ": expected "
                               << name_of(wanted) << ", observed " << name_of(got);
    }

    // The presence the declaration gives the member, checked on this case: at `object_path`, in the list `fields`.
    void check_member(const Path& object_path, std::span<const FieldDecl> fields, std::size_t at) const {
        const FieldDecl&  field = fields[at];
        const std::string name(field.name);
        const Json        object  = read_at(record_, object_path);
        if (!object.is_object()) return;
        const bool        present = object.contains(name);
        const TypeNode&   type    = type_of(field);
        const std::string where   = describe(object_path) + (object_path.empty() ? "" : ".") + name;
        const std::string member_path = names_of(object_path) + (names_of(object_path).empty() ? "" : ".") + name;
        const bool        envelope =
            type.kind == FieldKind::Format || type.kind == FieldKind::Version || type.kind == FieldKind::SelfId;
        const bool reseal = type.kind != FieldKind::SelfId;

        switch (field.presence) {
            case Presence::Required:
            case Presence::Nullable:
            case Presence::EmptyMeansNone: {
                if (!present && field.requires_field != kNoIndex &&
                    !object.contains(std::string(fields[field.requires_field].name))) {
                    break;  // absent together with the member it requires
                }
                if (!present) {
                    ADD_FAILURE() << table_label(table_) << " (case " << case_.name << "): the case lacks the member "
                                  << where << " that its table calls present";
                    return;
                }
                expect(Outcome::Refused, reseal, "without the member " + where, object_path,
                       [&](Json& changed) { changed.erase(name); });
                if (field.presence == Presence::Required && type.kind != FieldKind::Json && !envelope) {
                    expect(Outcome::Refused, reseal, "the member " + where + " is null", object_path,
                           [&](Json& changed) { changed[name] = Json(nullptr); });
                }
                break;
            }
            case Presence::AbsentUnlessSet: {
                if (!present) break;
                // Members that require one another are absent together.
                std::set<std::size_t> group{at};
                for (bool grown = true; grown;) {
                    grown = false;
                    for (std::size_t i = 0; i < fields.size(); ++i) {
                        for (const std::size_t member : std::vector<std::size_t>(group.begin(), group.end())) {
                            const bool linked = fields[i].requires_field == member ||
                                                (fields[member].requires_field == i);
                            if (linked && group.insert(i).second) grown = true;
                        }
                    }
                }
                const SemanticRule* rule = rule_for(case_.name, member_path);
                if (rule != nullptr && rule_hits_ != nullptr) rule_hits_->insert(case_.name + "|" + member_path);
                expect(rule == nullptr ? Outcome::Accepted : Outcome::Refused, reseal,
                       "without the member " + where + (rule == nullptr ? "" : " (" + std::string(rule->reason) + ")"),
                       object_path, [&](Json& changed) {
                           for (const std::size_t index : group) changed.erase(std::string(fields[index].name));
                       });
                expect(Outcome::Refused, reseal, "the member " + where + " is null", object_path,
                       [&](Json& changed) { changed[name] = Json(nullptr); });
                break;
            }
        }

        if (present) {
            Path path = object_path;
            path.push_back(member_step(name));
            descend(object[name], type, path);
        }
    }

private:
    // The struct values below a member: the members of each are checked as the table's own are.
    void descend(const Json& value, const TypeNode& type, const Path& path) const {
        if (type.kind == FieldKind::Struct) {
            if (!value.is_object()) return;
            const auto fields = fields_of(struct_of(type));
            for (std::size_t i = 0; i < fields.size(); ++i) check_member(path, fields, i);
        } else if (type.kind == FieldKind::List) {
            if (!value.is_array()) return;
            const TypeNode& element = element_of(type);
            for (std::size_t i = 0; i < value.size(); ++i) {
                Path next = path;
                next.push_back(index_step(i));
                descend(value[i], element, next);
            }
        }
    }

    const record_v3_cases::Case& case_;
    const FormatEntry&           fmt_;
    const FieldTable&            table_;
    Json                         record_;
    std::set<std::string>*       rule_hits_;
};

struct MemberTarget {
    std::size_t table = 0;
    std::size_t field = 0;
};

std::vector<std::size_t> table_targets() {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < schema_data().tables.size(); ++i) out.push_back(i);
    return out;
}

std::vector<MemberTarget> member_targets() {
    std::vector<MemberTarget> out;
    for (std::size_t t = 0; t < schema_data().tables.size(); ++t) {
        const std::size_t count = fields_of(schema_data().tables[t]).size();
        for (std::size_t f = 0; f < count; ++f) out.push_back({t, f});
    }
    return out;
}

std::string table_name(const FieldTable& table) {
    return test_name_of(table_label(table));
}

}  // namespace

TEST(RecordV3ParserTableCoverage, EveryCaseBelongsToATable) {
    EXPECT_FALSE(corpus().cases.empty());
    EXPECT_TRUE(corpus().unplaced.empty()) << "a case names no registered format: " << corpus().unplaced.front();
    for (const auto& [key, indexes] : corpus().by_table) {
        EXPECT_NE(find_table(key.first, key.second), nullptr)
            << "case " << corpus().cases[indexes.front()].name << " names a table the schema does not declare";
    }
}

TEST(RecordV3ParserTableCoverage, EveryTableHasACase) {
    EXPECT_FALSE(schema_data().tables.empty());
    for (const FieldTable& table : schema_data().tables) {
        EXPECT_FALSE(cases_of(table).empty()) << table_label(table) << " has no case in record_v3_cases.h";
    }
}

class RecordV3ParserTable : public ::testing::TestWithParam<std::size_t> {
protected:
    const FieldTable& table() const { return schema_data().tables[GetParam()]; }
    const FormatEntry& format() const {
        const FormatEntry* fmt = find_format_code(table().format_code);
        EXPECT_NE(fmt, nullptr);
        return *fmt;
    }
};

TEST_P(RecordV3ParserTable, CaseIsAcceptedUnderItsOwnId) {
    const auto cases = cases_of(table());
    ASSERT_FALSE(cases.empty()) << table_label(table()) << " has no case in record_v3_cases.h";
    for (const auto* c : cases) {
        SCOPED_TRACE(table_label(table()) + " (case " + c->name + ")");
        EXPECT_EQ(observe(*c, format(), c->text), Outcome::Accepted) << "the parser refused the case";
        if (!format().own_id) continue;
        const Json  record = neograph::detail::parse_json_strict(c->text);
        std::string computed;
        try {
            computed = compute_own_id(c->text);
        } catch (const RecordV3Error& error) {
            ADD_FAILURE() << "the id of the case could not be computed: " << error.what();
            continue;
        }
        if (computed.empty()) continue;
        ASSERT_TRUE(record.contains(std::string(format().self_member)));
        EXPECT_EQ(record[std::string(format().self_member)].get<std::string>(), computed)
            << "the case does not carry the id its content gives";
    }
}

TEST_P(RecordV3ParserTable, UndeclaredMemberIsRefused) {
    const auto cases = cases_of(table());
    ASSERT_FALSE(cases.empty()) << table_label(table()) << " has no case in record_v3_cases.h";
    const std::string member = undeclared_member_name(table().format_code);
    for (const auto* c : cases) {
        const CaseProbe probe(*c, format(), table(), neograph::detail::parse_json_strict(c->text));
        ASSERT_EQ(observe(*c, format(), c->text), Outcome::Accepted) << table_label(table()) << " " << c->name;
        probe.expect(Outcome::Refused, true, "with the member " + member, {},
                     [&](Json& changed) { changed[member] = Json(0); });
    }
}

TEST_P(RecordV3ParserTable, MemberOfAnotherVersionIsRefused) {
    const auto cases = cases_of(table());
    ASSERT_FALSE(cases.empty()) << table_label(table()) << " has no case in record_v3_cases.h";
    std::set<std::string> own_members;
    for (const FieldDecl& field : fields_of(table())) own_members.insert(std::string(field.name));

    for (const auto* c : cases) {
        const CaseProbe probe(*c, format(), table(), neograph::detail::parse_json_strict(c->text));
        ASSERT_EQ(observe(*c, format(), c->text), Outcome::Accepted) << table_label(table()) << " " << c->name;
        std::set<std::string> tried;
        for (const FieldTable& other : schema_data().tables) {
            if (other.format_code != table().format_code) continue;
            if (other.storage_schema_version == table().storage_schema_version) continue;
            for (const FieldDecl& field : fields_of(other)) {
                const std::string member(field.name);
                if (own_members.count(member) != 0 || !tried.insert(member).second) continue;
                probe.expect(Outcome::Refused, true,
                             "with the member " + member + " of version " + std::to_string(other.storage_schema_version), {},
                             [&](Json& changed) { changed[member] = small_value(type_of(field)); });
            }
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Tables, RecordV3ParserTable, ::testing::ValuesIn(table_targets()),
                         [](const ::testing::TestParamInfo<std::size_t>& info) {
                             return table_name(schema_data().tables[info.param]);
                         });

class RecordV3ParserTableMember : public ::testing::TestWithParam<MemberTarget> {
protected:
    const FieldTable& table() const { return schema_data().tables[GetParam().table]; }
};

TEST_P(RecordV3ParserTableMember, PresenceMatchesTheTable) {
    const auto cases = cases_of(table());
    ASSERT_FALSE(cases.empty()) << table_label(table()) << " has no case in record_v3_cases.h";
    const FormatEntry* const fmt = find_format_code(table().format_code);
    ASSERT_NE(fmt, nullptr);
    const auto        fields = fields_of(table());
    const std::string member(fields[GetParam().field].name);
    std::set<std::string> rule_hits;
    for (const auto* c : cases) {
        const CaseProbe probe(*c, *fmt, table(), neograph::detail::parse_json_strict(c->text), &rule_hits);
        ASSERT_EQ(observe(*c, *fmt, c->text), Outcome::Accepted) << table_label(table()) << " " << c->name;
        probe.check_member({}, fields, GetParam().field);
    }
    // A rule of this member that no case exercised is stale.
    for (const SemanticRule& rule : semantic_rules()) {
        const bool here = std::any_of(cases.begin(), cases.end(), [&](const auto* c) { return c->name == rule.case_name; });
        const std::string head = std::string(rule.member).substr(0, std::string(rule.member).find('.'));
        if (!here || head != member) continue;
        EXPECT_EQ(rule_hits.count(std::string(rule.case_name) + "|" + std::string(rule.member)), 1U)
            << "no probe reached the member " << rule.member << " of case " << rule.case_name;
    }
}

INSTANTIATE_TEST_SUITE_P(Members, RecordV3ParserTableMember, ::testing::ValuesIn(member_targets()),
                         [](const ::testing::TestParamInfo<MemberTarget>& info) {
                             const FieldTable& table = schema_data().tables[info.param.table];
                             return table_name(table) + "_" +
                                    test_name_of(fields_of(table)[info.param.field].name);
                         });

}  // namespace neograph::program::detail::record_v3

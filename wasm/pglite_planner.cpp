// Stateless codec and validator bridge for JavaScript PostgreSQL / PGlite host stores.
//
// Exposes `ng_store_plan_call(op, payload_json)` and `ng_store_plan_reply()` so `wasm/pglite_stores.mjs` can reuse
// NeoGraph's exact C++ validation rules (`src/program/transition_validator.h`, `src/program/publication_plan.h`,
// canonical record parsers, and PostgreSQL history integrity checks) inside serialized PGlite transactions without
// duplicating domain logic or bundling PostgreSQL drivers into WebAssembly.
#include "js_store_codec.h"

#include "canonical_json.h"
#include "command_publication_head.h"
#include "publication_plan.h"
#include "transition_history_fold.h"
#include "transition_validator.h"

#include <neograph/program/activation.h>
#include <neograph/program/bundle.h>
#include <neograph/program/module.h>
#include <neograph/program/task_graph_fragment.h>
#include <neograph/program/transition_store.h>
#include <neograph/program/version.h>

#include <emscripten.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <exception>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::wasm {
namespace {

namespace tr = program::detail::transition;

std::string& plan_reply() {
    static auto* text = new std::string;
    return *text;
}

std::string kind_of(const std::exception& error) {
    if (dynamic_cast<const std::invalid_argument*>(&error)) return "invalid_argument";
    if (dynamic_cast<const std::out_of_range*>(&error)) return "out_of_range";
    if (dynamic_cast<const std::domain_error*>(&error)) return "domain_error";
    if (dynamic_cast<const std::length_error*>(&error)) return "length_error";
    if (dynamic_cast<const std::logic_error*>(&error)) return "logic_error";
    return "runtime_error";
}

void set_error_reply(const std::string& kind, const std::string& message) {
    json out     = json::object();
    out["kind"]    = json(kind);
    out["message"] = json(message);
    plan_reply()   = out.dump();
}

json require_object_field(const json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key)) {
        throw std::invalid_argument(std::string("missing member '") + key + "'");
    }
    return obj.at(key);
}

std::string require_string_field(const json& obj, const char* key) {
    const auto& value = require_object_field(obj, key);
    if (!value.is_string()) throw std::invalid_argument(std::string("member '") + key + "' must be a string");
    return value.get<std::string>();
}

std::optional<std::string> optional_string_field(const json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || obj.at(key).is_null()) return std::nullopt;
    const auto& value = obj.at(key);
    if (!value.is_string()) throw std::invalid_argument(std::string("member '") + key + "' must be a string");
    return value.get<std::string>();
}

std::uint64_t parse_u64_value(const json& value, const char* field) {
    if (value.is_string()) {
        const auto text = value.get<std::string>();
        if (text.empty()) throw std::invalid_argument(std::string("empty unsigned integer for '") + field + "'");
        for (const char ch : text) {
            if (ch < '0' || ch > '9') {
                throw std::invalid_argument(std::string("invalid unsigned integer for '") + field + "'");
            }
        }
        std::uint64_t parsed    = 0;
        const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), parsed, 10);
        if (ec != std::errc{} || ptr != text.data() + text.size()) {
            throw std::invalid_argument(std::string("out-of-range unsigned integer for '") + field + "'");
        }
        return parsed;
    }
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (value.is_number_integer()) {
        const auto signed_val = value.get<long long>();
        if (signed_val < 0) throw std::invalid_argument(std::string("negative integer for '") + field + "'");
        return static_cast<std::uint64_t>(signed_val);
    }
    throw std::invalid_argument(std::string("expected unsigned integer for '") + field + "'");
}

std::uint64_t require_u64_field(const json& obj, const char* key) {
    return parse_u64_value(require_object_field(obj, key), key);
}

std::optional<std::uint64_t> optional_u64_field(const json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || obj.at(key).is_null()) return std::nullopt;
    return parse_u64_value(obj.at(key), key);
}

std::string context_publication_bytes(const program::ProgramContextPublication& context) {
    json artifacts = json::array();
    for (const auto& artifact : context.artifacts) {
        artifacts.push_back(program::detail::parse_json_strict(artifact.serialize_canonical()));
    }
    return program::detail::canonical_json_bytes(
        json{{"epoch", program::detail::parse_json_strict(context.epoch.serialize_canonical())},
             {"artifacts", std::move(artifacts)},
             {"assembly_receipt",
              program::detail::parse_json_strict(context.assembly_receipt.serialize_canonical())}});
}

program::ProgramContextPublication parse_context_publication_bytes(std::string_view bytes,
                                                                   const program::ProgramRunRecord& run) {
    const auto encoded = program::detail::parse_json_strict(bytes);
    if (!encoded.is_object()) throw std::invalid_argument("Stored Program context publication must be an object");
    program::detail::reject_unknown_fields(encoded, "Stored Program context publication",
                                           {"epoch", "artifacts", "assembly_receipt"});
    if (!encoded.contains("epoch") || !encoded.contains("artifacts") || !encoded.contains("assembly_receipt") ||
        !encoded.at("artifacts").is_array()) {
        throw std::invalid_argument("Stored Program context publication is incomplete");
    }
    auto epoch = ContextEpoch::parse(program::detail::canonical_json_bytes(encoded.at("epoch")));
    std::vector<ContextArtifact> artifacts;
    for (const auto& artifact : encoded.at("artifacts")) {
        artifacts.push_back(ContextArtifact::parse(program::detail::canonical_json_bytes(artifact)));
    }
    auto receipt = ContextAssemblyReceipt::parse(
        program::detail::canonical_json_bytes(encoded.at("assembly_receipt")), epoch, artifacts);
    program::ProgramContextPublication context{std::move(epoch), std::move(artifacts), std::move(receipt)};
    program::validate_program_context_publication(context, run);
    return context;
}

program::ProgramJavaScriptCommandJournalEntry parse_command_row_json(const json& row) {
    const auto sequence      = require_u64_field(row, "sequence");
    const auto coordinate_id = require_string_field(row, "coordinate_id");
    const auto bytes         = require_string_field(row, "canonical_bytes");
    auto       entry         = program::ProgramJavaScriptCommandJournalEntry::parse(bytes);
    if (entry.sequence() != sequence || entry.coordinate_id() != coordinate_id) {
        throw std::invalid_argument("Stored PostgreSQL JavaScript command is corrupt");
    }
    return entry;
}

struct ParsedRunHead {
    program::ProgramRunRecord           run_record;
    program::ProgramJournalRecord       journal_record;
    std::optional<program::MigrationPlan> migration_plan;
    std::string                         journal_record_bytes;
    std::string                         last_publication_bytes;
};

ParsedRunHead parse_run_head_json(std::string_view owner_scope, std::string_view run_id, const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Stored PostgreSQL Program transition head shape is invalid");
    const auto run_bytes  = require_string_field(value, "run_record_bytes");
    const auto j_bytes    = require_string_field(value, "journal_record_bytes");
    const auto plan_bytes = optional_string_field(value, "migration_plan_bytes");
    const auto last_bytes = require_string_field(value, "last_publication_bytes");
    auto       run        = program::ProgramRunRecord::parse(run_bytes);
    if (run.owner_scope() != owner_scope || run.run_id() != run_id) {
        throw std::invalid_argument("Stored Program run record key binding is corrupt");
    }
    auto journal = program::ProgramJournalRecord::parse(j_bytes);
    if (journal.run_id != run_id || run.journal_head() != journal.id ||
        run.bundle_id() != journal.bundle_id || run.program_version_id() != journal.program_version_id) {
        throw std::invalid_argument("Stored Program publication head binding is corrupt");
    }
    std::optional<program::MigrationPlan> plan;
    if (plan_bytes) plan = program::MigrationPlan::parse(*plan_bytes);
    return ParsedRunHead{std::move(run), std::move(journal), std::move(plan), j_bytes, last_bytes};
}

program::ProgramExecutionLease parse_lease_json(std::string_view owner_scope, std::string_view run_id, const json& value) {
    if (!value.is_object()) throw std::invalid_argument("Stored PostgreSQL execution lease shape is invalid");
    const auto lease_id    = require_string_field(value, "lease_id");
    const auto lease_bytes = require_string_field(value, "lease_bytes");
    auto       lease       = program::ProgramExecutionLease::parse(lease_bytes);
    if (lease.owner_scope() != owner_scope || lease.run_id() != run_id || lease.id() != lease_id) {
        throw std::invalid_argument("Stored PostgreSQL execution lease is corrupt");
    }
    return lease;
}

program::ProgramRunLineage parse_lineage_bytes(std::string_view owner_scope, std::string_view lineage_id,
                                               std::string_view bytes) {
    auto lineage = program::ProgramRunLineage::parse(bytes);
    if (lineage.owner_scope() != owner_scope || lineage.lineage_id() != lineage_id) {
        throw std::invalid_argument("Stored PostgreSQL Program lineage head binding is corrupt");
    }
    return lineage;
}

std::vector<program::ProgramChildSynthesisRecord> fold_synthesis_rows(const json& rows, std::string_view owner_scope,
                                                                      std::string_view run_id) {
    if (!rows.is_array()) throw std::invalid_argument("synthesis_logs entry must be an array");
    std::vector<program::ProgramChildSynthesisRecord> heads;
    for (const auto& row : rows) {
        const auto proposal_id = require_string_field(row, "proposal_id");
        const auto head_id     = require_string_field(row, "head_id");
        const auto bytes       = require_string_field(row, "canonical_bytes");
        auto       entry       = program::ProgramChildSynthesisRecord::parse(bytes);
        if (entry.data().proposal.id() != proposal_id || entry.id() != head_id) {
            throw std::invalid_argument("Stored child synthesis key is corrupt");
        }
        if (entry.data().proposal.data().owner_scope != owner_scope ||
            entry.data().parent.run.run_id() != run_id ||
            !program::is_valid_program_child_synthesis_append(heads, entry)) {
            throw std::invalid_argument("Stored child synthesis history is corrupt");
        }
        auto found = std::find_if(heads.begin(), heads.end(), [&](const auto& head) {
            return head.data().proposal.id() == entry.data().proposal.id();
        });
        if (found == heads.end()) {
            heads.push_back(std::move(entry));
        } else {
            *found = std::move(entry);
        }
    }
    return heads;
}

std::vector<HookOutboxEntry> fold_hook_rows(const json& rows, std::string_view owner_scope, std::string_view run_id,
                                            const program::ProgramRunRecord& run) {
    (void)owner_scope;
    (void)run_id;
    if (!rows.is_array()) throw std::invalid_argument("hook_logs entry must be an array");
    tr::HookHeadFold heads;
    for (const auto& row : rows) {
        const auto invocation_id = require_string_field(row, "invocation_id");
        const auto bytes         = require_string_field(row, "canonical_bytes");
        auto       entry         = HookOutboxEntry::parse(bytes);
        if (entry.data().invocation.id() != invocation_id) {
            throw std::invalid_argument("Stored PostgreSQL hook invocation is corrupt");
        }
        if (!heads.append_checked(entry, run)) {
            throw std::invalid_argument("Stored PostgreSQL hook history is corrupt");
        }
    }
    return std::move(heads).heads();
}

struct SnapshotMissingKey {
    std::string   kind;
    std::string   key1;
    std::string   key2;
    std::uint64_t num = 0;
};

json need_read_reply(const SnapshotMissingKey& missing) {
    json need     = json::object();
    need["kind"]  = missing.kind;
    need["key1"]  = missing.key1;
    need["key2"]  = missing.key2;
    need["num"]   = std::to_string(missing.num);
    return json{{"status", "need_read"}, {"need", std::move(need)}};
}

class SnapshotTransitionReads final : public tr::TransitionReads {
public:
    SnapshotTransitionReads(std::string_view owner_scope, const json& snapshot)
        : owner_scope_(owner_scope), snapshot_(snapshot) {}

    std::optional<ParsedRunHead> load_head_entry(std::string_view run_id) {
        const std::string key(run_id);
        if (const auto it = heads_.find(key); it != heads_.end()) return it->second;
        const auto& node = lookup1("run_heads", "run_head", run_id);
        std::optional<ParsedRunHead> parsed;
        if (!node.is_null()) parsed = parse_run_head_json(owner_scope_, run_id, node);
        heads_.emplace(key, parsed);
        return parsed;
    }

    std::optional<program::ProgramExecutionLease> load_lease_entry(std::string_view run_id) {
        const std::string key(run_id);
        if (const auto it = leases_.find(key); it != leases_.end()) return it->second;
        const auto& node = lookup1("leases", "lease", run_id);
        std::optional<program::ProgramExecutionLease> parsed;
        if (!node.is_null()) parsed = parse_lease_json(owner_scope_, run_id, node);
        leases_.emplace(key, parsed);
        return parsed;
    }

    std::optional<program::GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        const auto& node = lookup2("capsules", "capsule", run_id, lineage_head_id);
        if (node.is_null()) return std::nullopt;
        if (!node.is_object()) throw std::invalid_argument("Stored PostgreSQL graph migration capsule shape is invalid");
        const auto capsule_id    = require_string_field(node, "capsule_id");
        const auto capsule_bytes = require_string_field(node, "capsule_bytes");
        auto       capsule       = program::GraphMigrationCapsule::parse(capsule_bytes);
        if (capsule.owner_scope() != owner_scope_ || capsule.source_run_id() != run_id ||
            capsule.source_lineage_head_id() != lineage_head_id || capsule.id() != capsule_id) {
            throw std::invalid_argument("Stored PostgreSQL graph migration capsule is corrupt");
        }
        return capsule;
    }

    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        const auto& node = lookup2("effect_ids", "effect_id", run_id, effect_id);
        if (!node.is_boolean()) throw std::invalid_argument("effect_ids entry must be a boolean");
        return node.get<bool>();
    }

    tr::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        const auto& rows = lookup1("command_logs", "command_log", run_id);
        if (!rows.is_array()) throw std::invalid_argument("command_logs entry must be an array");
        std::vector<program::ProgramJavaScriptCommandJournalEntry> result;
        result.reserve(rows.size());
        for (const auto& row : rows) result.push_back(parse_command_row_json(row));
        if (!result.empty()) {
            const auto run = run_record(run_id, Lock::None);
            if (!run || !tr::valid_command_history_append(*run, {}, result)) {
                throw std::invalid_argument("Stored PostgreSQL JavaScript command history is corrupt");
            }
        }
        return tr::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(std::move(result));
    }

    std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_command(
        std::string_view run_id) override {
        const auto& node = lookup1("latest_commands", "latest_command", run_id);
        if (node.is_null()) return std::nullopt;
        return parse_command_row_json(node);
    }

    std::optional<program::ProgramRunRecord> run_record(std::string_view run_id, Lock) override {
        const auto head = load_head_entry(run_id);
        if (!head) return std::nullopt;
        return head->run_record;
    }

    std::optional<program::ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        const auto head = load_head_entry(run_id);
        if (!head) return std::nullopt;
        return head->journal_record;
    }

    std::optional<program::ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        const std::string key(lineage_id);
        if (const auto it = lineages_.find(key); it != lineages_.end()) return it->second;
        const auto& node = lookup1("lineage_heads", "lineage_head", lineage_id);
        std::optional<program::ProgramRunLineage> parsed;
        if (!node.is_null()) {
            if (!node.is_string()) throw std::invalid_argument("lineage_heads entry must be a string");
            parsed = parse_lineage_bytes(owner_scope_, lineage_id, node.get<std::string>());
        }
        lineages_.emplace(key, parsed);
        return parsed;
    }

    std::optional<program::ProgramRunGeneration> generation(std::string_view lineage_id,
                                                            std::uint64_t ordinal) override {
        const std::string ord_text = std::to_string(ordinal);
        const auto        map      = object_field("generations");
        const auto        lit      = map.find(std::string(lineage_id));
        if (lit == map.end()) {
            throw SnapshotMissingKey{"generation", std::string(lineage_id), "", ordinal};
        }
        const auto lineage_obj = *lit;
        if (!lineage_obj.is_object()) {
            throw SnapshotMissingKey{"generation", std::string(lineage_id), "", ordinal};
        }
        const auto git = lineage_obj.find(ord_text);
        if (git == lineage_obj.end()) {
            throw SnapshotMissingKey{"generation", std::string(lineage_id), "", ordinal};
        }
        const auto gen_entry = *git;
        if (gen_entry.is_null()) return std::nullopt;
        if (!gen_entry.is_object()) throw std::invalid_argument("generations entry must be an object");
        const auto gen_id = require_string_field(gen_entry, "generation_id");
        const auto bytes  = require_string_field(gen_entry, "canonical_bytes");
        auto       value  = program::ProgramRunGeneration::parse(bytes);
        if (value.owner_scope() != owner_scope_ || value.lineage_id() != lineage_id ||
            value.generation() != ordinal || value.id() != gen_id) {
            throw std::invalid_argument("Stored PostgreSQL Program generation binding is corrupt");
        }
        return value;
    }

    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto& node = lookup1("run_lineages", "run_lineage", run_id);
        if (node.is_null()) return std::nullopt;
        if (!node.is_string()) throw std::invalid_argument("run_lineages entry must be a string");
        return node.get<std::string>();
    }

    tr::Borrowed<std::vector<program::ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        const auto& rows = lookup1("context_logs", "context_log", run_id);
        if (!rows.is_array()) throw std::invalid_argument("context_logs entry must be an array");
        std::vector<program::ProgramContextPublication> result;
        if (rows.empty()) return tr::Borrowed<std::vector<program::ProgramContextPublication>>(std::move(result));
        const auto run = run_record(run_id, Lock::None);
        if (!run) throw std::invalid_argument("Stored context log exists without a run head");
        result.reserve(rows.size());
        for (const auto& row : rows) {
            const auto sequence = require_u64_field(row, "sequence");
            const auto bytes    = require_string_field(row, "canonical_bytes");
            auto       context  = parse_context_publication_bytes(bytes, *run);
            if (context.epoch.sequence() != sequence) {
                throw std::invalid_argument("Stored PostgreSQL context sequence is corrupt");
            }
            result.push_back(std::move(context));
        }
        return tr::Borrowed<std::vector<program::ProgramContextPublication>>(std::move(result));
    }

    bool context_history_is_intact(const std::vector<program::ProgramContextPublication>& history) override {
        return tr::context_chain_is_intact(history);
    }

    tr::Borrowed<std::vector<program::ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        const auto& rows = lookup1("synthesis_logs", "synthesis_log", run_id);
        return tr::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>(
            fold_synthesis_rows(rows, owner_scope_, run_id));
    }

    tr::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id,
                                                          const program::ProgramRunRecord& run) override {
        const auto& rows = lookup1("hook_logs", "hook_log", run_id);
        return tr::Borrowed<std::vector<HookOutboxEntry>>(fold_hook_rows(rows, owner_scope_, run_id, run));
    }

    std::optional<program::ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock) override {
        const auto& node = lookup1("relation_heads", "relation_head", parent_run_id);
        if (node.is_null()) return std::nullopt;
        if (!node.is_string()) throw std::invalid_argument("relation_heads entry must be a string");
        auto head = program::ProgramChildRelationHead::parse(node.get<std::string>());
        if (head.data().owner_scope != owner_scope_ || head.data().parent_run_id != parent_run_id) {
            throw std::invalid_argument("Stored PostgreSQL Program child relation head binding is corrupt");
        }
        return head;
    }

    std::optional<program::ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                              std::string_view child_run_id, Lock) override {
        const auto& node = lookup2("relation_rows", "relation_row", parent_run_id, child_run_id);
        if (node.is_null()) return std::nullopt;
        if (!node.is_string()) throw std::invalid_argument("relation_rows entry must be a string");
        auto row = program::ProgramChildRelation::parse(node.get<std::string>());
        if (row.owner_scope() != owner_scope_ || row.parent_run_id() != parent_run_id ||
            row.child_run_id() != child_run_id) {
            throw std::invalid_argument("Stored PostgreSQL Program child relation binding is corrupt");
        }
        return row;
    }

private:
    json object_field(const char* section) const {
        if (!snapshot_.is_object()) return json::object();
        const auto it = snapshot_.find(section);
        if (it == snapshot_.end()) return json::object();
        auto val = *it;
        if (!val.is_object()) return json::object();
        return val;
    }

    json lookup1(const char* section, const char* kind, std::string_view key1) const {
        const auto map = object_field(section);
        const auto it  = map.find(std::string(key1));
        if (it == map.end()) throw SnapshotMissingKey{kind, std::string(key1), "", 0};
        return *it;
    }

    json lookup2(const char* section, const char* kind, std::string_view key1, std::string_view key2) const {
        const auto outer = object_field(section);
        const auto it1   = outer.find(std::string(key1));
        if (it1 == outer.end()) {
            throw SnapshotMissingKey{kind, std::string(key1), std::string(key2), 0};
        }
        const auto inner = *it1;
        if (!inner.is_object()) {
            throw SnapshotMissingKey{kind, std::string(key1), std::string(key2), 0};
        }
        const auto it2 = inner.find(std::string(key2));
        if (it2 == inner.end()) {
            throw SnapshotMissingKey{kind, std::string(key1), std::string(key2), 0};
        }
        return *it2;
    }

    std::string_view                                                owner_scope_;
    const json&                                                     snapshot_;
    std::map<std::string, std::optional<ParsedRunHead>>             heads_;
    std::map<std::string, std::optional<program::ProgramExecutionLease>> leases_;
    std::map<std::string, std::optional<program::ProgramRunLineage>>     lineages_;
};

json encode_relation_writes(const std::optional<program::ProgramChildRelation>&     row,
                            const std::optional<program::ProgramChildRelationHead>& head) {
    if (!row || !head) return json(nullptr);
    return json{
        {"head",
         {{"owner_scope", head->data().owner_scope},
          {"parent_run_id", head->data().parent_run_id},
          {"head_bytes", head->serialize_canonical()}}},
        {"row",
         {{"owner_scope", row->owner_scope()},
          {"parent_run_id", row->parent_run_id()},
          {"child_run_id", row->child_run_id()},
          {"ordinal", std::to_string(row->ordinal())},
          {"open", row->is_open()},
          {"row_bytes", row->serialize_canonical()}}},
    };
}

// Mirror of src/program/task_graph_fragment.cpp:same_record_identity.
bool same_fragment_identity(const program::TaskGraphFragmentRecord& lhs,
                            const program::TaskGraphFragmentRecord& rhs) {
    if (!(lhs.fragment == rhs.fragment) || lhs.tasks.size() != rhs.tasks.size()) return false;
    std::map<std::string, std::string, std::less<>> left;
    std::map<std::string, std::string, std::less<>> right;
    for (const auto& task : lhs.tasks) {
        if (!left.emplace(task.task_id, task.operation_id).second) return false;
    }
    for (const auto& task : rhs.tasks) {
        if (!right.emplace(task.task_id, task.operation_id).second) return false;
    }
    return left == right;
}

// ---- Individual op handlers ----------------------------------------------------------------------------------------

json handle_program_parse_admitted(const json& payload) {
    const auto bundle_text  = require_string_field(payload, "bundle");
    const auto version_text = require_string_field(payload, "version");
    const auto bundle       = program::ProgramBundle::parse(bundle_text);
    const auto version      = program::ProgramVersion::parse(version_text);
    if (version.bundle_id() != bundle.id()) {
        throw std::invalid_argument("Program version does not bind the published bundle");
    }
    return json{
        {"bundle_id", bundle.id()},
        {"bundle_bytes", bundle.serialize_canonical()},
        {"version_id", version.id()},
        {"version_bundle_id", version.bundle_id()},
        {"owner_scope", version.ownership_scope()},
        {"policy_snapshot_hash", version.policy_snapshot().fingerprint()},
        {"version_bytes", version.serialize_canonical()},
    };
}

json handle_program_verify_bundle(const json& payload) {
    const auto id    = require_string_field(payload, "id");
    const auto bytes = require_string_field(payload, "canonical_bytes");
    const auto parsed = program::ProgramBundle::parse(bytes);
    if (parsed.id() != id) {
        throw std::runtime_error("PostgreSQL Program bundle metadata does not match its canonical value");
    }
    return json{{"id", parsed.id()}, {"canonical_bytes", parsed.serialize_canonical()}};
}

json handle_program_verify_version(const json& payload) {
    const auto id             = require_string_field(payload, "id");
    const auto bundle_id      = require_string_field(payload, "bundle_id");
    const auto owner_scope    = require_string_field(payload, "owner_scope");
    const auto bytes          = require_string_field(payload, "canonical_bytes");
    const auto expected_owner = optional_string_field(payload, "expected_owner_scope");
    const auto parsed         = program::ProgramVersion::parse(bytes);
    if (parsed.id() != id || parsed.bundle_id() != bundle_id || parsed.ownership_scope() != owner_scope ||
        (expected_owner && owner_scope != *expected_owner)) {
        throw std::runtime_error("PostgreSQL Program version metadata does not match its canonical value");
    }
    return json{
        {"id", parsed.id()},
        {"bundle_id", parsed.bundle_id()},
        {"owner_scope", parsed.ownership_scope()},
        {"policy_snapshot_hash", parsed.policy_snapshot().fingerprint()},
        {"canonical_bytes", parsed.serialize_canonical()},
    };
}

json handle_program_verify_activation(const json& payload) {
    const auto owner_scope       = require_string_field(payload, "owner_scope");
    const auto activation_bytes  = optional_string_field(payload, "activation_bytes");
    const auto target_bytes      = optional_string_field(payload, "target_version_bytes");
    const auto gen_text          = optional_string_field(payload, "generation");
    const auto active_vid        = optional_string_field(payload, "active_version_id");
    const auto policy_hash       = optional_string_field(payload, "policy_snapshot_hash");
    if (!activation_bytes) return json{{"activation_bytes", nullptr}, {"version_bytes", nullptr}};
    const auto activation = program::ProgramActivation::parse(*activation_bytes);
    if (activation.owner_scope() != owner_scope ||
        (gen_text && std::to_string(activation.generation()) != *gen_text) ||
        (active_vid && activation.active_version_id() != *active_vid) ||
        (policy_hash && activation.policy_snapshot_hash() != *policy_hash)) {
        throw std::runtime_error("PostgreSQL Program activation metadata does not match its canonical value");
    }
    if (!target_bytes) {
        throw std::runtime_error("PostgreSQL Program activation references a missing version");
    }
    const auto version = program::ProgramVersion::parse(*target_bytes);
    if (version.id() != activation.active_version_id() || version.ownership_scope() != owner_scope ||
        version.policy_snapshot().fingerprint() != activation.policy_snapshot_hash()) {
        throw std::runtime_error("PostgreSQL Program activation target is not owner/policy bound");
    }
    return json{
        {"activation_bytes", activation.serialize_canonical()},
        {"version_bytes", version.serialize_canonical()},
    };
}

json handle_program_plan_activate(const json& payload) {
    const auto owner_scope          = require_string_field(payload, "owner_scope");
    const auto expected_generation  = require_u64_field(payload, "expected_generation");
    const auto version_id           = require_string_field(payload, "version_id");
    const auto policy_snapshot_hash = require_string_field(payload, "policy_snapshot_hash");
    if (owner_scope.empty()) throw std::invalid_argument("Program activation owner scope must not be empty");
    const auto version_bytes = optional_string_field(payload, "version_bytes");
    if (!version_bytes) throw std::invalid_argument("Cannot activate an unpublished Program version");
    const auto version = program::ProgramVersion::parse(*version_bytes);
    if (version.ownership_scope() != owner_scope) {
        throw std::invalid_argument("Program activation owner scope does not match the version");
    }
    if (version.policy_snapshot().fingerprint() != policy_snapshot_hash) {
        throw std::invalid_argument("Program activation policy hash does not match the version");
    }
    std::optional<program::ProgramActivation> current;
    if (const auto current_bytes = optional_string_field(payload, "current_activation_bytes")) {
        const auto target_bytes = optional_string_field(payload, "current_target_version_bytes");
        current                 = program::ProgramActivation::parse(*current_bytes);
        if (current->owner_scope() != owner_scope) {
            throw std::runtime_error("PostgreSQL Program activation metadata does not match its canonical value");
        }
        if (!target_bytes) {
            throw std::runtime_error("PostgreSQL Program activation references a missing version");
        }
        const auto current_target = program::ProgramVersion::parse(*target_bytes);
        if (current_target.ownership_scope() != owner_scope ||
            current_target.policy_snapshot().fingerprint() != current->policy_snapshot_hash()) {
            throw std::runtime_error("PostgreSQL Program activation target is not owner/policy bound");
        }
    }
    const auto generation = current ? current->generation() : std::uint64_t{0};
    if (generation != expected_generation) return json{{"outcome", "conflict"}};
    if (current && current->active_version_id() == version_id &&
        current->policy_snapshot_hash() == policy_snapshot_hash) {
        return json{{"outcome", "already_present"}};
    }
    if (expected_generation == std::numeric_limits<std::uint64_t>::max()) {
        throw std::overflow_error("Program activation generation exhausted");
    }
    const auto activation = program::ProgramActivation::create(program::ProgramActivationData{
        owner_scope, version_id, expected_generation + 1, policy_snapshot_hash});
    return json{
        {"outcome", "activate"},
        {"activation",
         {{"owner_scope", owner_scope},
          {"generation", std::to_string(activation.generation())},
          {"expected_generation", std::to_string(expected_generation)},
          {"active_version_id", activation.active_version_id()},
          {"policy_snapshot_hash", activation.policy_snapshot_hash()},
          {"canonical_bytes", activation.serialize_canonical()}}},
    };
}

json handle_module_parse(const json& payload) {
    const auto bytes  = require_string_field(payload, "module_bytes");
    const auto module = program::ProgramModule::parse(bytes);
    return json{
        {"id", module.id()},
        {"owner_scope", module.owner_scope()},
        {"lifecycle", Codec<program::ModuleLifecycle>::encode(module.lifecycle())},
        {"canonical_bytes", module.serialize_canonical()},
    };
}

program::ProgramModule apply_module_lifecycle(const program::ProgramModule& base,
                                             program::ModuleLifecycle lifecycle) {
    if (base.lifecycle() == lifecycle) return base;
    auto body         = program::detail::parse_json_strict(base.serialize_canonical());
    body["lifecycle"] = Codec<program::ModuleLifecycle>::encode(lifecycle);
    return program::ProgramModule::parse(program::detail::canonical_json_bytes(body));
}

json handle_module_set_lifecycle(const json& payload) {
    const auto current_bytes     = optional_string_field(payload, "current_bytes");
    const auto current_lifecycle = optional_string_field(payload, "current_lifecycle");
    const auto next_lifecycle    = Codec<program::ModuleLifecycle>::decode(require_object_field(payload, "next_lifecycle"));
    if (!current_bytes) throw std::invalid_argument("Unknown module identity");
    const auto base                = program::ProgramModule::parse(*current_bytes);
    const auto effective_lifecycle = current_lifecycle
        ? Codec<program::ModuleLifecycle>::decode(json(*current_lifecycle))
        : base.lifecycle();
    if (effective_lifecycle == program::ModuleLifecycle::Revoked &&
        next_lifecycle != program::ModuleLifecycle::Revoked) {
        throw std::invalid_argument("Revoked module lifecycle cannot be reopened");
    }
    const auto updated = apply_module_lifecycle(base, next_lifecycle);
    return json{
        {"id", updated.id()},
        {"owner_scope", updated.owner_scope()},
        {"lifecycle", Codec<program::ModuleLifecycle>::encode(updated.lifecycle())},
        {"canonical_bytes", updated.serialize_canonical()},
    };
}

json handle_module_with_lifecycle(const json& payload) {
    const auto canonical_bytes   = require_string_field(payload, "canonical_bytes");
    const auto current_lifecycle = require_string_field(payload, "lifecycle");
    const auto base              = program::ProgramModule::parse(canonical_bytes);
    const auto lifecycle         = Codec<program::ModuleLifecycle>::decode(json(current_lifecycle));
    return json{
        {"canonical_bytes", apply_module_lifecycle(base, lifecycle).serialize_canonical()},
    };
}

json handle_fragment_plan_publish(const json& payload) {
    const auto record_bytes   = require_string_field(payload, "record_bytes");
    const auto existing_bytes = optional_string_field(payload, "existing_bytes");
    auto       copy           = program::TaskGraphFragmentRecord::parse(
        program::TaskGraphFragmentRecord::parse(record_bytes).serialize_canonical());
    if (existing_bytes) {
        const auto existing = program::TaskGraphFragmentRecord::parse(*existing_bytes);
        if (same_fragment_identity(existing, copy)) {
            return json{{"outcome", "already_present"}};
        }
        return json{{"outcome", "conflict"}};
    }
    copy.revision  = 1;
    copy.published = true;
    const auto canonical = copy.serialize_canonical();
    return json{
        {"outcome", "published"},
        {"fragment_id", copy.fragment.fragment_id()},
        {"owner_scope", copy.fragment.owner_scope()},
        {"parent_run_id", copy.fragment.parent_run_id()},
        {"expansion_operation_id", copy.fragment.expansion_operation_id()},
        {"proposal_hash", copy.fragment.proposal_hash()},
        {"revision", std::to_string(copy.revision)},
        {"published", copy.published},
        {"canonical_bytes", canonical},
    };
}

json handle_fragment_plan_compare_update(const json& payload) {
    const auto fragment_id       = require_string_field(payload, "fragment_id");
    const auto expected_revision = require_u64_field(payload, "expected_revision");
    const auto record_bytes      = require_string_field(payload, "record_bytes");
    const auto existing_bytes    = optional_string_field(payload, "existing_bytes");
    auto       copy              = program::TaskGraphFragmentRecord::parse(
        program::TaskGraphFragmentRecord::parse(record_bytes).serialize_canonical());
    if (copy.fragment.fragment_id() != fragment_id) return json{{"outcome", "conflict"}};
    if (!existing_bytes) return json{{"outcome", "missing"}};
    const auto existing = program::TaskGraphFragmentRecord::parse(*existing_bytes);
    if (!same_fragment_identity(existing, copy) || existing.revision != expected_revision ||
        expected_revision == std::numeric_limits<std::uint64_t>::max()) {
        return json{{"outcome", "conflict"}};
    }
    copy.revision  = expected_revision + 1;
    copy.published = true;
    return json{
        {"outcome", "published"},
        {"fragment_id", fragment_id},
        {"expected_revision", std::to_string(expected_revision)},
        {"revision", std::to_string(copy.revision)},
        {"published", copy.published},
        {"canonical_bytes", copy.serialize_canonical()},
    };
}

struct ParsedPublishRequest {
    std::string                                   owner_scope;
    std::string                                   expected_journal_head;
    std::uint64_t                                 expected_fence = 0;
    program::ProgramTransitionPublication         publication;
    std::optional<program::ProgramExecutionLease> expected_lease;
    std::optional<program::ProgramExecutionLease> next_lease;
    std::optional<std::string>                    prepared_bytes;
};

ParsedPublishRequest parse_publish_request(const json& payload) {
    auto owner_scope           = require_string_field(payload, "owner_scope");
    auto expected_journal_head = require_string_field(payload, "expected_journal_head");
    const auto expected_fence  = require_u64_field(payload, "expected_fence");
    auto publication           = program::ProgramTransitionPublication::parse(
        require_string_field(payload, "publication_bytes"));
    auto expected_lease = Codec<std::optional<program::ProgramExecutionLease>>::decode(
        require_object_field(payload, "expected_lease"));
    auto next_lease = Codec<std::optional<program::ProgramExecutionLease>>::decode(
        require_object_field(payload, "next_lease"));
    auto prepared_bytes = tr::prepare_transition(
        owner_scope, expected_journal_head, expected_fence, publication, nullptr, nullptr,
        expected_lease ? &*expected_lease : nullptr, next_lease ? &*next_lease : nullptr);
    return ParsedPublishRequest{
        std::move(owner_scope),
        std::move(expected_journal_head),
        expected_fence,
        std::move(publication),
        std::move(expected_lease),
        std::move(next_lease),
        std::move(prepared_bytes),
    };
}

json handle_transition_prepare_publish(const json& payload) {
    const auto parsed = parse_publish_request(payload);
    if (!parsed.prepared_bytes) {
        return json{{"ok", false}, {"result", "conflict"}};
    }
    const tr::TransitionRequest request{
        parsed.owner_scope,
        parsed.expected_journal_head,
        parsed.expected_fence,
        parsed.publication,
        *parsed.prepared_bytes,
        nullptr,
        nullptr,
        parsed.expected_lease ? &*parsed.expected_lease : nullptr,
        parsed.next_lease ? &*parsed.next_lease : nullptr,
        false,
        nullptr,
    };
    const auto lock_plan = tr::plan_publication_locks(request);
    json       relation_rows = json::array();
    for (const auto& [parent, child] : lock_plan.relation_rows) {
        relation_rows.push_back(json::array({parent, child}));
    }
    json effect_ids = json::array();
    for (const auto& effect : parsed.publication.effects) {
        effect_ids.push_back(effect.effect().effect_id());
    }
    return json{
        {"ok", true},
        {"owner_scope", parsed.owner_scope},
        {"run_id", parsed.publication.run_record.run_id()},
        {"logical_run_id", parsed.publication.run_record.logical_run_id()},
        {"lineage_ids", lock_plan.lineage_ids},
        {"run_ids", lock_plan.run_ids},
        {"relation_parent_ids", lock_plan.relation_parent_ids},
        {"relation_rows", std::move(relation_rows)},
        {"effect_ids", std::move(effect_ids)},
        {"has_context_publication", parsed.publication.context_publication.has_value()},
        {"has_syntheses", !parsed.publication.child_synthesis_records.empty()},
        {"has_hooks", !parsed.publication.hook_outbox_entries.empty()},
        {"has_commands", !parsed.publication.commands.empty()},
    };
}

json handle_transition_plan_publish(const json& payload) {
    const auto parsed = parse_publish_request(payload);
    if (!parsed.prepared_bytes) {
        return json{{"status", "done"}, {"result", "conflict"}};
    }
    const auto& snapshot = require_object_field(payload, "snapshot");
    SnapshotTransitionReads reads(parsed.owner_scope, snapshot);
    const auto& run_id = parsed.publication.run_record.run_id();

    const auto current_head_opt  = reads.load_head_entry(run_id);
    const auto current_lease_opt = reads.load_lease_entry(run_id);
    // Keep fence comparison before validate_transition / AlreadyPresent so superseded attempts answer Stale.
    if (current_head_opt &&
        tr::writer_fence_is_below_stored(parsed.expected_fence,
                                         current_head_opt->run_record.continuation().fence)) {
        return json{{"status", "done"}, {"result", "stale"}};
    }

    std::optional<tr::CurrentHead> current;
    if (current_head_opt) {
        current.emplace(tr::CurrentHead{
            current_head_opt->run_record,
            current_head_opt->journal_record,
            current_head_opt->migration_plan,
            current_head_opt->last_publication_bytes,
        });
    }
    const tr::TransitionRequest request{
        parsed.owner_scope,
        parsed.expected_journal_head,
        parsed.expected_fence,
        parsed.publication,
        *parsed.prepared_bytes,
        nullptr,
        nullptr,
        parsed.expected_lease ? &*parsed.expected_lease : nullptr,
        parsed.next_lease ? &*parsed.next_lease : nullptr,
        false,
        nullptr,
    };
    tr::TransitionPlan plan;
    const auto verdict = tr::validate_transition(
        request, current ? &*current : nullptr, current_lease_opt ? &*current_lease_opt : nullptr, reads, plan);
    if (verdict == tr::TransitionVerdict::Conflict) return json{{"status", "done"}, {"result", "conflict"}};
    if (verdict == tr::TransitionVerdict::AlreadyPresent) {
        return json{{"status", "done"}, {"result", "already_present"}};
    }

    const auto& pub            = parsed.publication;
    const auto& migration_plan = current ? current->migration_plan : pub.migration_plan;
    json        writes         = json::object();
    writes["head"] = json{
        {"update", current.has_value()},
        {"owner_scope", parsed.owner_scope},
        {"run_id", run_id},
        {"expected_journal_record_bytes",
         current_head_opt ? json(current_head_opt->journal_record_bytes) : json(nullptr)},
        {"run_record_bytes", pub.run_record.serialize_canonical()},
        {"journal_record_bytes", pub.journal_record.serialize_canonical()},
        {"migration_plan_bytes",
         migration_plan ? json(migration_plan->serialize_canonical()) : json(nullptr)},
        {"last_publication_bytes", *parsed.prepared_bytes},
    };
    json events = json::array();
    for (const auto& event : pub.events) {
        events.push_back(json{{"sequence", std::to_string(event.sequence)},
                              {"canonical_bytes", event.serialize_canonical()}});
    }
    writes["events"] = std::move(events);

    json effects = json::array();
    for (const auto& effect : pub.effects) {
        effects.push_back(json{{"sequence", std::to_string(effect.sequence())},
                               {"effect_id", effect.effect().effect_id()},
                               {"canonical_bytes", effect.serialize_canonical()}});
    }
    writes["effects"] = std::move(effects);

    json commands = json::array();
    for (const auto& cmd : pub.commands) {
        commands.push_back(json{{"sequence", std::to_string(cmd.sequence())},
                                {"coordinate_id", cmd.coordinate_id()},
                                {"canonical_bytes", cmd.serialize_canonical()}});
    }
    writes["commands"] = std::move(commands);

    if (pub.context_publication) {
        writes["context"] = json{{"sequence", std::to_string(pub.context_publication->epoch.sequence())},
                                 {"canonical_bytes", context_publication_bytes(*pub.context_publication)}};
    } else {
        writes["context"] = nullptr;
    }

    json syntheses = json::array();
    for (const auto& entry : pub.child_synthesis_records) {
        syntheses.push_back(json{{"proposal_id", entry.data().proposal.id()},
                                 {"head_id", entry.id()},
                                 {"canonical_bytes", entry.serialize_canonical()}});
    }
    writes["syntheses"] = std::move(syntheses);

    json hooks = json::array();
    for (const auto& entry : pub.hook_outbox_entries) {
        hooks.push_back(json{{"invocation_id", entry.data().invocation.id()},
                             {"head_id", entry.id()},
                             {"canonical_bytes", entry.serialize_canonical()}});
    }
    writes["hooks"] = std::move(hooks);

    if (pub.run_lineage) {
        json lin = json{
            {"exists", plan.lineage_head_exists},
            {"run_lineage_recorded", plan.run_lineage_recorded},
            {"owner_scope", pub.run_lineage->owner_scope()},
            {"lineage_id", pub.run_lineage->lineage_id()},
            {"head_id", pub.run_lineage->id()},
            {"head_bytes", pub.run_lineage->serialize_canonical()},
        };
        if (pub.run_generation) {
            lin["generation"] = json{
                {"generation", std::to_string(pub.run_generation->generation())},
                {"generation_id", pub.run_generation->id()},
                {"canonical_bytes", pub.run_generation->serialize_canonical()},
                {"publication_bytes", *parsed.prepared_bytes},
            };
        } else {
            lin["generation"] = nullptr;
        }
        writes["lineage"] = std::move(lin);
    } else {
        writes["lineage"] = nullptr;
    }

    writes["fork_source_lineage"] = pub.fork_source_lineage
                                        ? json{{"owner_scope", pub.fork_source_lineage->owner_scope()},
                                               {"lineage_id", pub.fork_source_lineage->lineage_id()},
                                               {"head_id", pub.fork_source_lineage->id()},
                                               {"head_bytes", pub.fork_source_lineage->serialize_canonical()}}
                                        : json(nullptr);
    writes["replay_source_lineage"] = pub.recorded_replay_source_lineage
                                          ? json{{"owner_scope", pub.recorded_replay_source_lineage->owner_scope()},
                                                 {"lineage_id", pub.recorded_replay_source_lineage->lineage_id()},
                                                 {"head_id", pub.recorded_replay_source_lineage->id()},
                                                 {"head_bytes",
                                                  pub.recorded_replay_source_lineage->serialize_canonical()}}
                                          : json(nullptr);

    if (plan.relation_row && plan.relation_head) {
        writes["relation_head"] = json{
            {"owner_scope", plan.relation_head->data().owner_scope},
            {"parent_run_id", plan.relation_head->data().parent_run_id},
            {"head_bytes", plan.relation_head->serialize_canonical()},
        };
        writes["relation_row"] = json{
            {"owner_scope", plan.relation_row->owner_scope()},
            {"parent_run_id", plan.relation_row->parent_run_id()},
            {"child_run_id", plan.relation_row->child_run_id()},
            {"ordinal", std::to_string(plan.relation_row->ordinal())},
            {"open", plan.relation_row->is_open()},
            {"row_bytes", plan.relation_row->serialize_canonical()},
        };
    } else {
        writes["relation_head"] = nullptr;
        writes["relation_row"]  = nullptr;
    }
    if (plan.closed_relation_head) {
        writes["closed_relation_head"] = json{
            {"owner_scope", plan.closed_relation_head->data().owner_scope},
            {"parent_run_id", plan.closed_relation_head->data().parent_run_id},
            {"head_bytes", plan.closed_relation_head->serialize_canonical()},
        };
    } else {
        writes["closed_relation_head"] = nullptr;
    }

    if (parsed.next_lease) {
        writes["lease"] = json{
            {"op", "insert"},
            {"owner_scope", parsed.next_lease->owner_scope()},
            {"run_id", parsed.next_lease->run_id()},
            {"lease_id", parsed.next_lease->id()},
            {"lease_bytes", parsed.next_lease->serialize_canonical()},
        };
    } else if (parsed.expected_lease) {
        writes["lease"] = json{
            {"op", "delete"},
            {"owner_scope", parsed.expected_lease->owner_scope()},
            {"run_id", parsed.expected_lease->run_id()},
            {"lease_id", parsed.expected_lease->id()},
        };
    } else {
        writes["lease"] = json{{"op", "none"}};
    }

    return json{{"status", "done"}, {"result", "published"}, {"writes", std::move(writes)}};
}

json handle_transition_plan_takeover(const json& payload) {
    const auto owner_scope           = require_string_field(payload, "owner_scope");
    const auto run_id                = require_string_field(payload, "run_id");
    const auto expected_journal_head = require_string_field(payload, "expected_journal_head");
    const auto expected_fence        = require_u64_field(payload, "expected_fence");
    const auto expected_lease =
        Codec<std::optional<program::ProgramExecutionLease>>::decode(require_object_field(payload, "expected_lease"));
    if (!tr::valid_takeover_request(owner_scope, run_id, expected_journal_head, expected_fence)) {
        return json{{"status", "done"}, {"result", "conflict"}};
    }
    const auto& snapshot = require_object_field(payload, "snapshot");
    SnapshotTransitionReads reads(owner_scope, snapshot);
    const auto              head_opt  = reads.load_head_entry(run_id);
    if (!head_opt) return json{{"status", "done"}, {"result", "conflict"}};
    if (tr::writer_fence_is_below_stored(expected_fence, head_opt->run_record.continuation().fence)) {
        return json{{"status", "done"}, {"result", "stale"}};
    }
    const auto lease_opt = reads.load_lease_entry(run_id);
    if (!tr::takeover_lease_binds(owner_scope, head_opt->run_record, lease_opt ? &*lease_opt : nullptr,
                                  expected_lease ? &*expected_lease : nullptr)) {
        return json{{"status", "done"}, {"result", "conflict"}};
    }
    std::optional<program::ProgramRunLineage> current_lineage;
    if (const auto lineage_id = reads.run_lineage_id(run_id)) {
        current_lineage = reads.lineage_head(*lineage_id, tr::TransitionReads::Lock::Update);
        if (!current_lineage) return json{{"status", "done"}, {"result", "conflict"}};
    }
    const auto takeover = tr::prepare_takeover(owner_scope, run_id, expected_journal_head, expected_fence,
                                               head_opt->run_record, head_opt->journal_record, current_lineage);
    if (!takeover) return json{{"status", "done"}, {"result", "conflict"}};

    json writes = json::object();
    writes["head"] = json{
        {"owner_scope", owner_scope},
        {"run_id", run_id},
        {"expected_journal_record_bytes", head_opt->journal_record_bytes},
        {"run_record_bytes", takeover->run_record.serialize_canonical()},
        {"journal_record_bytes", takeover->journal_record.serialize_canonical()},
        {"migration_plan_bytes",
         head_opt->migration_plan ? json(head_opt->migration_plan->serialize_canonical()) : json(nullptr)},
        {"last_publication_bytes", ""},
    };
    writes["lineage"] = takeover->run_lineage
                            ? json{{"owner_scope", takeover->run_lineage->owner_scope()},
                                   {"lineage_id", takeover->run_lineage->lineage_id()},
                                   {"head_id", takeover->run_lineage->id()},
                                   {"head_bytes", takeover->run_lineage->serialize_canonical()}}
                            : json(nullptr);
    writes["delete_lease"] = expected_lease
                                 ? json{{"owner_scope", expected_lease->owner_scope()},
                                        {"run_id", expected_lease->run_id()},
                                        {"lease_id", expected_lease->id()}}
                                 : json(nullptr);
    return json{{"status", "done"}, {"result", "published"}, {"writes", std::move(writes)}};
}

json handle_transition_plan_relation_insert(const json& payload) {
    const auto owner_scope           = require_string_field(payload, "owner_scope");
    const auto parent_run_id         = require_string_field(payload, "parent_run_id");
    const auto expected_parent_fence = require_u64_field(payload, "expected_parent_fence");
    const auto child                 = Codec<program::ProgramChildRecord>::decode(require_object_field(payload, "child"));
    if (owner_scope.empty() || parent_run_id.empty()) {
        const program::ProgramChildRelationOutcome refused{
            program::ProgramChildRelationStatus::Refused, program::ProgramChildRelationRefusal::Invalid,
            std::nullopt, std::nullopt};
        return json{{"status", "done"},
                    {"outcome", Codec<program::ProgramChildRelationOutcome>::encode(refused)},
                    {"writes", nullptr}};
    }
    const auto& snapshot = require_object_field(payload, "snapshot");
    SnapshotTransitionReads reads(owner_scope, snapshot);
    const auto planned = tr::plan_relation_insert(reads, owner_scope, parent_run_id, expected_parent_fence, child, false);
    const program::ProgramChildRelationOutcome outcome{planned.status, planned.refusal, planned.row, planned.head};
    return json{
        {"status", "done"},
        {"outcome", Codec<program::ProgramChildRelationOutcome>::encode(outcome)},
        {"writes", planned.status == program::ProgramChildRelationStatus::Applied
                       ? encode_relation_writes(planned.row, planned.head)
                       : json(nullptr)},
    };
}

json handle_transition_plan_relation_update(const json& payload) {
    const auto owner_scope          = require_string_field(payload, "owner_scope");
    const auto parent_run_id        = require_string_field(payload, "parent_run_id");
    const auto expected_fence       = require_u64_field(payload, "expected_fence");
    const auto expected_row_version = optional_u64_field(payload, "expected_row_version");
    const auto next                 = Codec<program::ProgramChildRecord>::decode(require_object_field(payload, "child"));
    if (owner_scope.empty() || parent_run_id.empty()) {
        const program::ProgramChildRelationOutcome refused{
            program::ProgramChildRelationStatus::Refused, program::ProgramChildRelationRefusal::Invalid,
            std::nullopt, std::nullopt};
        return json{{"status", "done"},
                    {"outcome", Codec<program::ProgramChildRelationOutcome>::encode(refused)},
                    {"writes", nullptr}};
    }
    const auto& snapshot = require_object_field(payload, "snapshot");
    SnapshotTransitionReads reads(owner_scope, snapshot);
    const auto planned = tr::plan_relation_update(reads, owner_scope, parent_run_id, expected_fence,
                                                  expected_row_version, next, nullptr);
    const program::ProgramChildRelationOutcome outcome{planned.status, planned.refusal, planned.row, planned.head};
    return json{
        {"status", "done"},
        {"outcome", Codec<program::ProgramChildRelationOutcome>::encode(outcome)},
        {"writes", planned.status == program::ProgramChildRelationStatus::Applied
                       ? encode_relation_writes(planned.row, planned.head)
                       : json(nullptr)},
    };
}

json handle_transition_check_run_head(const json& payload) {
    const auto owner_scope   = require_string_field(payload, "owner_scope");
    const auto run_id        = require_string_field(payload, "run_id");
    const auto run_bytes     = require_string_field(payload, "run_record_bytes");
    const auto journal_bytes = require_string_field(payload, "journal_record_bytes");
    const auto run           = program::ProgramRunRecord::parse(run_bytes);
    const auto journal       = program::ProgramJournalRecord::parse(journal_bytes);
    program::detail::validate_run_publication_head(run, journal, owner_scope, run_id);
    std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_cmd;
    if (payload.contains("latest_command") && !payload.at("latest_command").is_null()) {
        latest_cmd = parse_command_row_json(payload.at("latest_command"));
        const program::ProgramCommandPublicationHead cmd_head{run, journal, latest_cmd};
        program::detail::validate_command_publication_head(cmd_head, owner_scope, run_id);
    }
    return json{
        {"run_record", run.serialize_canonical()},
        {"journal_record", journal.serialize_canonical()},
        {"latest_command",
         latest_cmd ? json(latest_cmd->serialize_canonical()) : json(nullptr)},
    };
}

json handle_transition_check_commands(const json& payload) {
    const auto owner_scope    = require_string_field(payload, "owner_scope");
    const auto run_id         = require_string_field(payload, "run_id");
    const auto after_sequence = require_u64_field(payload, "after_sequence");
    const auto& rows          = require_object_field(payload, "rows");
    if (!rows.is_array()) throw std::invalid_argument("rows must be an array");
    std::vector<program::ProgramJavaScriptCommandJournalEntry> all;
    all.reserve(rows.size());
    for (const auto& row : rows) all.push_back(parse_command_row_json(row));
    if (!all.empty()) {
        const auto run_bytes = optional_string_field(payload, "run_record_bytes");
        if (!run_bytes) throw std::invalid_argument("Stored PostgreSQL JavaScript command history is corrupt");
        const auto run = program::ProgramRunRecord::parse(*run_bytes);
        if (run.owner_scope() != owner_scope || run.run_id() != run_id ||
            !tr::valid_command_history_append(run, {}, all)) {
            throw std::invalid_argument("Stored PostgreSQL JavaScript command history is corrupt");
        }
    }
    std::vector<program::ProgramJavaScriptCommandJournalEntry> filtered;
    for (auto& entry : all) {
        if (entry.sequence() > after_sequence) filtered.push_back(std::move(entry));
    }
    return Codec<std::vector<program::ProgramJavaScriptCommandJournalEntry>>::encode(filtered);
}

json handle_transition_check_contexts(const json& payload) {
    const auto owner_scope    = require_string_field(payload, "owner_scope");
    const auto run_id         = require_string_field(payload, "run_id");
    const auto after_sequence = require_u64_field(payload, "after_sequence");
    const auto run_bytes      = optional_string_field(payload, "run_record_bytes");
    const auto& rows          = require_object_field(payload, "rows");
    if (!rows.is_array()) throw std::invalid_argument("rows must be an array");
    if (!run_bytes) return json::array();
    const auto run = program::ProgramRunRecord::parse(*run_bytes);
    if (run.owner_scope() != owner_scope || run.run_id() != run_id) {
        throw std::invalid_argument("Stored Program run record key binding is corrupt");
    }
    std::vector<program::ProgramContextPublication> all;
    all.reserve(rows.size());
    for (const auto& row : rows) {
        const auto sequence = require_u64_field(row, "sequence");
        const auto bytes    = require_string_field(row, "canonical_bytes");
        auto       context  = parse_context_publication_bytes(bytes, run);
        if (context.epoch.sequence() != sequence) {
            throw std::invalid_argument("Stored PostgreSQL context sequence is corrupt");
        }
        all.push_back(std::move(context));
    }
    if (!tr::context_chain_is_intact(all)) {
        throw std::invalid_argument("Stored PostgreSQL context history is not contiguous");
    }
    std::vector<program::ProgramContextPublication> filtered;
    for (auto& context : all) {
        if (context.epoch.sequence() > after_sequence) filtered.push_back(std::move(context));
    }
    return Codec<std::vector<program::ProgramContextPublication>>::encode(filtered);
}

json handle_transition_fold_syntheses(const json& payload) {
    const auto owner_scope = require_string_field(payload, "owner_scope");
    const auto run_id      = require_string_field(payload, "run_id");
    const auto& rows       = require_object_field(payload, "rows");
    const auto heads       = fold_synthesis_rows(rows, owner_scope, run_id);
    return Codec<std::vector<program::ProgramChildSynthesisRecord>>::encode(heads);
}

json handle_transition_fold_hooks(const json& payload) {
    const auto owner_scope = require_string_field(payload, "owner_scope");
    const auto run_id      = require_string_field(payload, "run_id");
    const auto run_bytes   = optional_string_field(payload, "run_record_bytes");
    const auto& rows       = require_object_field(payload, "rows");
    if (!run_bytes) return json::array();
    const auto run = program::ProgramRunRecord::parse(*run_bytes);
    if (run.owner_scope() != owner_scope || run.run_id() != run_id) {
        throw std::invalid_argument("Stored Program run record key binding is corrupt");
    }
    const auto heads = fold_hook_rows(rows, owner_scope, run_id, run);
    return Codec<std::vector<HookOutboxEntry>>::encode(heads);
}

json dispatch_plan(std::string_view op, const json& payload) {
    if (op == "program_parse_admitted") return handle_program_parse_admitted(payload);
    if (op == "program_verify_bundle") return handle_program_verify_bundle(payload);
    if (op == "program_verify_version") return handle_program_verify_version(payload);
    if (op == "program_verify_activation") return handle_program_verify_activation(payload);
    if (op == "program_plan_activate") return handle_program_plan_activate(payload);
    if (op == "module_parse") return handle_module_parse(payload);
    if (op == "module_set_lifecycle") return handle_module_set_lifecycle(payload);
    if (op == "module_with_lifecycle") return handle_module_with_lifecycle(payload);
    if (op == "fragment_plan_publish") return handle_fragment_plan_publish(payload);
    if (op == "fragment_plan_compare_update") return handle_fragment_plan_compare_update(payload);
    if (op == "transition_prepare_publish") return handle_transition_prepare_publish(payload);
    if (op == "transition_plan_publish") return handle_transition_plan_publish(payload);
    if (op == "transition_plan_takeover") return handle_transition_plan_takeover(payload);
    if (op == "transition_plan_relation_insert") return handle_transition_plan_relation_insert(payload);
    if (op == "transition_plan_relation_update") return handle_transition_plan_relation_update(payload);
    if (op == "transition_check_run_head") return handle_transition_check_run_head(payload);
    if (op == "transition_check_commands") return handle_transition_check_commands(payload);
    if (op == "transition_check_contexts") return handle_transition_check_contexts(payload);
    if (op == "transition_fold_syntheses") return handle_transition_fold_syntheses(payload);
    if (op == "transition_fold_hooks") return handle_transition_fold_hooks(payload);
    throw std::invalid_argument("unknown store plan op: " + std::string(op));
}

}  // namespace
}  // namespace neograph::wasm

extern "C" {

EMSCRIPTEN_KEEPALIVE int ng_store_plan_call(const char* op, const char* payload_json) {
    try {
        const auto payload =
            neograph::json::parse(payload_json ? std::string_view(payload_json) : std::string_view("{}"));
        neograph::wasm::plan_reply() =
            neograph::wasm::dispatch_plan(op ? std::string_view(op) : std::string_view(""), payload).dump();
        return 0;
    } catch (const neograph::wasm::SnapshotMissingKey& missing) {
        try {
            neograph::wasm::plan_reply() = neograph::wasm::need_read_reply(missing).dump();
            return 0;
        } catch (const std::exception& error) {
            neograph::wasm::set_error_reply(neograph::wasm::kind_of(error), error.what());
        } catch (...) {
            neograph::wasm::set_error_reply("runtime_error", "unknown failure");
        }
    } catch (const std::exception& error) {
        neograph::wasm::set_error_reply(neograph::wasm::kind_of(error), error.what());
    } catch (...) {
        neograph::wasm::set_error_reply("runtime_error", "unknown failure");
    }
    return 1;
}

EMSCRIPTEN_KEEPALIVE const char* ng_store_plan_reply() { return neograph::wasm::plan_reply().c_str(); }

}  // extern "C"

#include <neograph/program/admission.h>
#include <neograph/program/compiler.h>

#include "bundle_access.h"
#include "canonical_json.h"
#include "javascript.h"
#include "../core/json_walk.h"
#include "registry_access.h"
#include "wasm_runtime.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__EMSCRIPTEN__)
#include <emscripten/stack.h>
#endif

using neograph::detail::check_walk_depth;

namespace neograph::program {

#if defined(__EMSCRIPTEN__)
std::size_t javascript_stack_ceiling() noexcept {
    constexpr std::size_t kHeadroom = 64u * 1024u;
    const auto total =
        static_cast<std::size_t>(emscripten_stack_get_base() - emscripten_stack_get_end());
    return total > kHeadroom ? total - kHeadroom : 0;
}
#endif

namespace {

constexpr std::array<std::string_view, 9> kBudgetResources = {
    "wall_time_ms",         "model_tokens",           "monetary_microunits",
    "max_concurrency",      "max_program_operations", "max_core_steps",
    "max_dynamic_compiles", "max_child_depth",        "max_total_children",
};

bool budget_not_greater_than(const RunBudget& left, const RunBudget& right) noexcept {
    return left.wall_time_ms <= right.wall_time_ms &&
           left.model_tokens <= right.model_tokens &&
           left.monetary_microunits <= right.monetary_microunits &&
           left.max_concurrency <= right.max_concurrency &&
           left.max_program_operations <= right.max_program_operations &&
           left.max_core_steps <= right.max_core_steps &&
           left.max_dynamic_compiles <= right.max_dynamic_compiles &&
           left.max_child_depth <= right.max_child_depth &&
           left.max_total_children <= right.max_total_children;
}

json budget_document(const ProgramBudgetBounds& bounds) {
    if (!budget_not_greater_than(bounds.minimum, bounds.maximum)) {
        throw std::invalid_argument(
            "JavaScript Program host-owned budget minimum exceeds its maximum");
    }
    const std::array<std::uint64_t, 9> minima = {
        bounds.minimum.wall_time_ms, bounds.minimum.model_tokens,
        bounds.minimum.monetary_microunits, bounds.minimum.max_concurrency,
        bounds.minimum.max_program_operations, bounds.minimum.max_core_steps,
        bounds.minimum.max_dynamic_compiles, bounds.minimum.max_child_depth,
        bounds.minimum.max_total_children,
    };
    const std::array<std::uint64_t, 9> maxima = {
        bounds.maximum.wall_time_ms, bounds.maximum.model_tokens,
        bounds.maximum.monetary_microunits, bounds.maximum.max_concurrency,
        bounds.maximum.max_program_operations, bounds.maximum.max_core_steps,
        bounds.maximum.max_dynamic_compiles, bounds.maximum.max_child_depth,
        bounds.maximum.max_total_children,
    };
    json result = json::array();
    for (std::size_t index = 0; index < kBudgetResources.size(); ++index) {
        result.push_back({{"resource", std::string(kBudgetResources[index])},
                          {"minimum", minima[index]},
                          {"maximum", maxima[index]}});
    }
    return result;
}

std::string escape_pointer_segment(std::string_view segment) {
    std::string result;
    result.reserve(segment.size());
    for (const char value : segment) {
        if (value == '~')
            result += "~0";
        else if (value == '/')
            result += "~1";
        else
            result.push_back(value);
    }
    return result;
}

std::string child_pointer(std::string_view parent, std::string_view child) {
    std::string result(parent);
    result.push_back('/');
    result += escape_pointer_segment(child);
    return result;
}

std::string core_pointer(std::string_view pointer) {
    if (pointer.empty()) return "/root/definition";
    return std::string("/root/definition") + std::string(pointer);
}

bool is_inline_conditional(const json& edge) {
    if (!edge.is_object()) return false;
    if (edge.contains("condition")) return true;
    return edge.contains("type") && edge["type"].is_string() &&
           edge["type"].get<std::string>() == "conditional";
}

std::string authored_conditional_pointer(const json& definition, std::size_t normalized_index) {
    std::size_t seen = 0;
    if (definition.is_object() && definition.contains("edges") && definition["edges"].is_array()) {
        std::size_t authored_index = 0;
        for (const auto& edge : definition["edges"]) {
            if (is_inline_conditional(edge)) {
                if (seen == normalized_index) return "/edges/" + std::to_string(authored_index);
                ++seen;
            }
            ++authored_index;
        }
    }
    return "/conditional_edges/" + std::to_string(normalized_index - seen);
}

std::string authored_core_pointer(const json& definition, std::string_view normalized_pointer) {
    constexpr std::string_view prefix = "/conditional_edges/";
    if (!normalized_pointer.starts_with(prefix)) return core_pointer(normalized_pointer);
    const auto  tail   = normalized_pointer.substr(prefix.size());
    std::size_t digits = 0;
    std::size_t index  = 0;
    while (digits < tail.size() && tail[digits] >= '0' && tail[digits] <= '9') {
        index = index * 10 + static_cast<std::size_t>(tail[digits] - '0');
        ++digits;
    }
    if (digits == 0 || (digits < tail.size() && tail[digits] != '/'))
        return core_pointer(normalized_pointer);
    return core_pointer(authored_conditional_pointer(definition, index) +
                        std::string(tail.substr(digits)));
}

bool is_ancestor_pointer(std::string_view ancestor, std::string_view pointer) {
    if (ancestor == pointer) return true;
    if (ancestor.empty()) return !pointer.empty() && pointer.front() == '/';
    return pointer.size() > ancestor.size() && pointer.starts_with(ancestor) &&
           pointer[ancestor.size()] == '/';
}

json identity_json(const ExecutableIdentity& identity) {
    return json{{"kind", std::string(to_string(identity.kind))},
                {"name", identity.name},
                {"semantic_version", identity.semantic_version},
                {"implementation_digest", identity.implementation_digest}};
}

bool identity_less(const ExecutableIdentity& lhs, const ExecutableIdentity& rhs) {
    return std::tuple{to_string(lhs.kind), lhs.name, lhs.semantic_version,
                      lhs.implementation_digest} < std::tuple{to_string(rhs.kind), rhs.name,
                                                              rhs.semantic_version,
                                                              rhs.implementation_digest};
}

bool has_control_character(std::string_view value) noexcept {
    for (std::size_t index = 0; index < value.size(); ++index) {
        const auto character = static_cast<unsigned char>(value[index]);
        if (character < 0x20 || character == 0x7f) return true;
        if (character == 0xc2 && index + 1 < value.size()) {
            const auto continuation = static_cast<unsigned char>(value[index + 1]);
            if (continuation >= 0x80 && continuation <= 0x9f) return true;
        }
    }
    return false;
}

std::optional<std::uint64_t> unsigned_integer(const json& value) {
    if (value.is_number_unsigned()) return value.get<std::uint64_t>();
    if (!value.is_number_integer()) return std::nullopt;
    const auto signed_value = value.get<std::int64_t>();
    if (signed_value < 0) return std::nullopt;
    return static_cast<std::uint64_t>(signed_value);
}

struct PendingDiagnostic {
    Diagnostic       diagnostic;
    std::string      generated_pointer;
    std::string      canonical_witness;
    // The coordinate a successful bundle seals: no builder call site.
    SourceCoordinate sealed_primary;
    bool             sealed   = true;
    bool             returned = true;
    // Returned copies only (X1). Diagnostics that share a cascade key report
    // one root cause, such as one unknown name: the first one is returned and
    // the others become its related locations.
    DiagnosticHelp help;
    std::string    cascade_key;
    std::string    cascade_label;
};

struct ReleasedWarnings {
    std::vector<Diagnostic> sealed;
    std::vector<Diagnostic> returned;
};

class DiagnosticAccumulator {
public:
    explicit DiagnosticAccumulator(const ProgramSource& source)
        : source_id_(source.source_id()),
          javascript_source_(source.kind() == SourceKind::JavaScript),
          mappings_(source.source_map()) {
        std::sort(mappings_.begin(), mappings_.end(), [](const auto& lhs, const auto& rhs) {
            return std::tie(lhs.generated_pointer, lhs.authored.source_id,
                            lhs.authored.json_pointer) < std::tie(rhs.generated_pointer,
                                                                  rhs.authored.source_id,
                                                                  rhs.authored.json_pointer);
        });
    }

    // The returned reference is valid until the next add.
    PendingDiagnostic& add(CompilePhase       phase,
                           std::string        code,
                           DiagnosticSeverity severity,
                           std::string        generated_pointer,
                           std::string        message,
                           json               witness = json::object(),
                           std::optional<SourceSpan> span = std::nullopt) {
        PendingDiagnostic pending;
        pending.generated_pointer   = std::move(generated_pointer);
        pending.diagnostic.phase    = phase;
        pending.diagnostic.code     = std::move(code);
        pending.diagnostic.severity = severity;
        pending.diagnostic.primary  = map(pending.generated_pointer, true);
        pending.sealed_primary      = map(pending.generated_pointer, false);
        if (span) pending.diagnostic.primary.span = pending.sealed_primary.span = std::move(span);
        pending.diagnostic.message  = std::move(message);
        pending.diagnostic.witness  = detail::owned_json_copy(witness);
        pending.canonical_witness   = detail::canonical_json_bytes(pending.diagnostic.witness);
        pending.help.doc            = diagnostic_doc_link(pending.diagnostic.code);
        diagnostics_.push_back(std::move(pending));
        return diagnostics_.back();
    }

    // An authoring lint is returned with the compile but never sealed.
    PendingDiagnostic& add_unsealed_warning(CompilePhase phase,
                                            std::string  code,
                                            std::string  generated_pointer,
                                            std::string  message,
                                            json         witness) {
        auto& pending = add(phase, std::move(code), DiagnosticSeverity::Warning,
                            std::move(generated_pointer), std::move(message), std::move(witness));
        pending.sealed = false;
        return pending;
    }

    // A warning under the original validation rules: sealed, but not returned
    // (the current rules report their own version of it).
    void add_sealed_warning(CompilePhase phase,
                            std::string  code,
                            std::string  generated_pointer,
                            std::string  message,
                            json         witness) {
        add(phase, std::move(code), DiagnosticSeverity::Warning, std::move(generated_pointer),
            std::move(message), std::move(witness));
        diagnostics_.back().returned = false;
    }

    // Where a help entry points: the builder call site when one covers the
    // pointer, and otherwise the generated pointer itself, even for a
    // JavaScript source (help is returned only, so it may be precise).
    SourceCoordinate help_coordinate(std::string_view generated_pointer) const {
        auto coordinate = map(generated_pointer, true);
        if (coordinate.json_pointer.empty()) coordinate.json_pointer = std::string(generated_pointer);
        return coordinate;
    }

    // Builder call sites locate returned diagnostics that no source-map entry
    // covers. They never reach the bundle source map or its sealed diagnostics.
    void add_call_sites(std::vector<SourceMapEntry> call_sites) {
        call_sites_ = std::move(call_sites);
    }

    bool has_errors() const noexcept {
        return std::any_of(diagnostics_.begin(), diagnostics_.end(), [](const auto& pending) {
            return pending.diagnostic.severity == DiagnosticSeverity::Error;
        });
    }

    [[noreturn]] void throw_error() {
        sort();
        throw ProgramCompileError(returned_diagnostics());
    }

    ReleasedWarnings release_warnings() {
        sort();
        ReleasedWarnings result;
        for (auto& pending : diagnostics_) {
            if (!pending.sealed) continue;
            auto sealed    = sealed_diagnostic(pending.diagnostic);
            sealed.primary = pending.sealed_primary;
            result.sealed.push_back(std::move(sealed));
        }
        result.returned = returned_diagnostics();
        diagnostics_.clear();
        return result;
    }

private:
    // The returned copies, in order: help attached, each cascade folded into
    // its first diagnostic, and at most MAX_RETURNED_DIAGNOSTICS of them
    // (errors first) plus a note counting the rest.
    std::vector<Diagnostic> returned_diagnostics() const {
        std::vector<Diagnostic>            result;
        std::map<std::string, std::size_t> first_of_cascade;
        for (const auto& pending : diagnostics_) {
            if (!pending.returned) continue;
            if (!pending.cascade_key.empty()) {
                const auto [found, inserted] =
                    first_of_cascade.emplace(pending.cascade_key, result.size());
                if (!inserted) {
                    result[found->second].help->related.push_back(
                        {pending.cascade_label, help_coordinate(pending.generated_pointer)});
                    continue;
                }
            }
            auto diagnostic = pending.diagnostic;
            diagnostic.help = pending.help;
            result.push_back(std::move(diagnostic));
        }
        if (result.size() <= MAX_RETURNED_DIAGNOSTICS) return result;
        std::stable_sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) {
            return static_cast<int>(lhs.severity) < static_cast<int>(rhs.severity);
        });
        const auto omitted = result.size() - MAX_RETURNED_DIAGNOSTICS;
        result.resize(MAX_RETURNED_DIAGNOSTICS);
        Diagnostic note;
        note.phase    = CompilePhase::Seal;
        note.code     = std::string(DIAGNOSTICS_TRUNCATED_CODE);
        note.severity = DiagnosticSeverity::Note;
        note.primary  = SourceCoordinate{source_id_, "", std::nullopt};
        note.message  = std::to_string(omitted) +
                       " more diagnostic(s) omitted; fix the ones above and compile again";
        note.witness  = json{{"omitted", omitted}, {"limit", MAX_RETURNED_DIAGNOSTICS}};
        note.help     = DiagnosticHelp{diagnostic_doc_link(note.code), {}, {}, {}};
        result.push_back(std::move(note));
        return result;
    }

    void sort() {
        std::sort(diagnostics_.begin(), diagnostics_.end(), [](const auto& lhs, const auto& rhs) {
            return std::tuple{static_cast<int>(lhs.diagnostic.phase), lhs.generated_pointer,
                              lhs.diagnostic.code, lhs.canonical_witness} <
                   std::tuple{static_cast<int>(rhs.diagnostic.phase), rhs.generated_pointer,
                              rhs.diagnostic.code, rhs.canonical_witness};
        });
    }

    static const SourceMapEntry* closest_mapping(const std::vector<SourceMapEntry>& mappings,
                                                 std::string_view generated_pointer) {
        const SourceMapEntry* best = nullptr;
        for (const auto& entry : mappings) {
            if (!is_ancestor_pointer(entry.generated_pointer, generated_pointer)) continue;
            if (!best || entry.generated_pointer.size() > best->generated_pointer.size()) {
                best = &entry;
            }
        }
        return best;
    }

    SourceCoordinate map(std::string_view generated_pointer, bool use_call_sites) const {
        const SourceMapEntry* best = closest_mapping(mappings_, generated_pointer);
        if (!best) {
            // A diagnostic inside a builder-produced subtree points at that call.
            if (const auto* call =
                    use_call_sites ? closest_mapping(call_sites_, generated_pointer) : nullptr) {
                return SourceCoordinate{call->authored.source_id, std::string(generated_pointer),
                                        call->authored.span};
            }
            return SourceCoordinate{
                source_id_, javascript_source_ ? std::string{} : std::string(generated_pointer),
                std::nullopt};
        }
        SourceCoordinate result = best->authored;
        if (best->generated_pointer == generated_pointer) return result;
        result.span.reset();
        result.json_pointer += generated_pointer.substr(best->generated_pointer.size());
        return result;
    }

    std::string                    source_id_;
    bool                           javascript_source_;
    std::vector<SourceMapEntry>    mappings_;
    std::vector<SourceMapEntry>    call_sites_;
    std::vector<PendingDiagnostic> diagnostics_;
};

// ---------------------------------------------------------------------------
// X1 help: candidates, suggestions and related locations (returned only)
// ---------------------------------------------------------------------------

std::vector<std::string> pointer_tokens(std::string_view pointer) {
    std::vector<std::string> tokens;
    if (pointer.empty()) return tokens;
    std::size_t begin = 1;
    while (true) {
        const auto end = pointer.find('/', begin);
        std::string token(pointer.substr(begin, end == std::string_view::npos ? std::string_view::npos
                                                                            : end - begin));
        std::string unescaped;
        for (std::size_t index = 0; index < token.size(); ++index) {
            if (token[index] == '~' && index + 1 < token.size() &&
                (token[index + 1] == '0' || token[index + 1] == '1')) {
                unescaped.push_back(token[index + 1] == '0' ? '~' : '/');
                ++index;
            } else {
                unescaped.push_back(token[index]);
            }
        }
        tokens.push_back(std::move(unescaped));
        if (end == std::string_view::npos) break;
        begin = end + 1;
    }
    return tokens;
}

std::string pointer_of(const std::vector<std::string>& tokens, std::size_t count) {
    std::string result;
    for (std::size_t index = 0; index < count && index < tokens.size(); ++index)
        result = child_pointer(result, tokens[index]);
    return result;
}

void add_rename_help(DiagnosticHelp&                 help,
                     std::string_view                parent,
                     const std::string&              field,
                     const std::vector<std::string>& known) {
    help.candidates = diagnostic_name_candidates(field, known);
    if (help.candidates.empty()) return;
    const auto& best = help.candidates.front();
    help.suggestions.push_back({"Rename '" + field + "' to '" + best + "'",
                                {{"move", child_pointer(parent, best), child_pointer(parent, field),
                                  nullptr}},
                                SuggestionApplicability::Maybe});
}

// What the author wrote for a Core pointer, as a JavaScript builder call.
std::string builder_call(const std::vector<std::string>& tokens) {
    const auto quoted = [](const std::string& value) { return json(value).dump(); };
    if (tokens.empty()) return "ng.graph()";
    const auto& head = tokens[0];
    if (head == "retry_policy") return "graph.retryPolicy({...})";
    if (head == "nodes" && tokens.size() >= 3 && tokens[2] == "barrier")
        return "graph.barrier(" + quoted(tokens[1]) + ", [...])";
    if (head == "nodes" && tokens.size() >= 2) return "graph.node(" + quoted(tokens[1]) + ", {...})";
    if (head == "channels" && tokens.size() >= 2)
        return "graph.channel(" + quoted(tokens[1]) + ", {...})";
    if (head == "edges") return "graph.edge(...)";
    if (head == "conditional_edges") return "graph.conditionalEdge(...)";
    if (head == "interrupt_before") return "graph.interruptBefore(...)";
    if (head == "interrupt_after") return "graph.interruptAfter(...)";
    if (head == "metadata") return "graph.metadata({...})";
    if (head == "node_retry_policies" && tokens.size() >= 2)
        return "graph.retryPolicy(" + quoted(tokens[1]) + ", {...})";
    if (head == "failure_edges") return "graph.retryPolicy(node, {on_failure: ...})";
    if (head == "failure_exits" && tokens.size() >= 2)
        return "graph.failureExit(" + quoted(tokens[1]) + ", {...})";
    return "ng.graph()";
}

// Keys the strict Core parser reads in the object at `parent`.
std::vector<std::string> known_core_keys(const std::vector<std::string>& parent,
                                         const json&                     definition) {
    if (parent.empty())
        return {"schema_version",    "name",          "channels",        "nodes",
                "edges",             "conditional_edges", "interrupt_before", "interrupt_after",
                "retry_policy",      "metadata",       "node_retry_policies", "failure_edges",
                "failure_exits"};
    if (parent.size() == 2 && parent[0] == "channels")
        return {"reducer", "initial", "retention", "retention_limit", "persistence"};
    if (parent.size() == 2 && parent[0] == "nodes") return {"type", "barrier"};
    if (parent.size() == 3 && parent[0] == "nodes" && parent[2] == "barrier") return {"wait_for"};
    if (parent.size() == 2 && parent[0] == "conditional_edges")
        return {"from", "condition", "routes", "config"};
    if (parent.size() == 2 && parent[0] == "edges") {
        const auto edge = definition.is_object() && definition.contains("edges") &&
                                  definition["edges"].is_array()
                              ? definition["edges"]
                              : json::array();
        std::size_t index = 0;
        for (const auto digit : parent[1]) {
            if (digit < '0' || digit > '9') return {"from", "to"};
            index = index * 10 + static_cast<std::size_t>(digit - '0');
        }
        if (index < edge.size() && is_inline_conditional(edge[index]))
            return {"from", "condition", "routes", "config", "type"};
        return {"from", "to"};
    }
    if (parent.size() == 1 && parent[0] == "retry_policy")
        return {"max_retries", "initial_delay_ms", "backoff_multiplier", "max_delay_ms"};
    if (parent.size() == 2 && parent[0] == "node_retry_policies")
        return {"max_retries", "initial_delay_ms", "backoff_multiplier", "max_delay_ms",
                "non_retryable", "max_visits", "error_text", "attempt_timeout_ms"};
    if (parent.size() == 2 && parent[0] == "failure_edges") return {"from", "to", "error_channel"};
    if (parent.size() == 2 && parent[0] == "failure_exits") return {"code"};
    return {};
}

// Program-document pointers of every string in a node-reference position
// (edges, routes, barrier members, interrupts) equal to `name`, sorted.
std::vector<std::string> reference_paths(const json& definition, const std::string& name) {
    std::vector<std::string> paths;
    if (!definition.is_object()) return paths;
    const std::string base  = "/root/definition";
    const auto        check = [&](const json& value, std::string pointer) {
        if (value.is_string() && value.get<std::string>() == name) paths.push_back(std::move(pointer));
    };
    const auto routes = [&](const json& edge, const std::string& pointer) {
        if (!edge.contains("routes") || !edge["routes"].is_object()) return;
        for (const auto& [key, target] : edge["routes"].items())
            check(target, pointer + "/routes/" + escape_pointer_segment(key));
    };
    for (const auto* field : {"edges", "conditional_edges", "failure_edges"}) {
        if (!definition.contains(field) || !definition[field].is_array()) continue;
        std::size_t index = 0;
        for (const auto& edge : definition[field]) {
            const auto pointer = base + "/" + field + "/" + std::to_string(index++);
            if (!edge.is_object()) continue;
            if (edge.contains("from")) check(edge["from"], pointer + "/from");
            if (edge.contains("to")) check(edge["to"], pointer + "/to");
            routes(edge, pointer);
        }
    }
    if (definition.contains("nodes") && definition["nodes"].is_object()) {
        for (const auto& [node, config] : definition["nodes"].items()) {
            if (!config.is_object() || !config.contains("barrier") ||
                !config["barrier"].is_object() || !config["barrier"].contains("wait_for") ||
                !config["barrier"]["wait_for"].is_array())
                continue;
            const auto  pointer = base + "/nodes/" + escape_pointer_segment(node) + "/barrier/wait_for";
            std::size_t index   = 0;
            for (const auto& entry : config["barrier"]["wait_for"]) {
                const auto entry_pointer = pointer + "/" + std::to_string(index++);
                check(entry, entry_pointer);
                if (!entry.is_object() || !entry.contains("any_of") || !entry["any_of"].is_array())
                    continue;
                std::size_t alternative = 0;
                for (const auto& source : entry["any_of"])
                    check(source, entry_pointer + "/any_of/" + std::to_string(alternative++));
            }
        }
    }
    for (const auto* field : {"interrupt_before", "interrupt_after"}) {
        if (!definition.contains(field) || !definition[field].is_array()) continue;
        std::size_t index = 0;
        for (const auto& node : definition[field])
            check(node, base + "/" + field + "/" + std::to_string(index++));
    }
    std::sort(paths.begin(), paths.end());
    return paths;
}

struct HelpContext {
    bool                                               javascript = false;
    json                                               definition = json::object();
    std::vector<std::string>                           nodes;
    std::vector<std::string>                           channels;
    std::map<ExecutableKind, std::vector<std::string>> registry;
};

HelpContext help_context(const RegistrySnapshot& registry, const json& definition, bool javascript) {
    HelpContext context;
    context.javascript = javascript;
    context.definition = definition;
    for (const auto* field : {"nodes", "channels"}) {
        if (!definition.is_object() || !definition.contains(field) || !definition[field].is_object())
            continue;
        auto& names = std::string(field) == "nodes" ? context.nodes : context.channels;
        for (const auto& [name, unused] : definition[field].items()) {
            (void)unused;
            names.push_back(name);
        }
    }
    for (const auto& identity : registry.identities())
        context.registry[identity.kind].push_back(identity.name);
    return context;
}

std::optional<ExecutableKind> registry_kind(std::string_view kind) {
    if (kind == "node") return ExecutableKind::Node;
    if (kind == "reducer") return ExecutableKind::Reducer;
    if (kind == "condition") return ExecutableKind::Condition;
    return std::nullopt;
}

// An unknown registry name: candidates of its kind and the replacement edit.
void add_registry_help(PendingDiagnostic&   pending,
                       const HelpContext&   context,
                       ExecutableKind       kind,
                       const std::string&   name,
                       const std::string&   generated_pointer) {
    const auto found = context.registry.find(kind);
    if (found != context.registry.end())
        pending.help.candidates = diagnostic_name_candidates(name, found->second);
    pending.cascade_key   = "registry:" + std::string(to_string(kind)) + ":" + name;
    pending.cascade_label = "also uses '" + name + "'";
    if (pending.help.candidates.empty()) return;
    const auto& best = pending.help.candidates.front();
    pending.help.suggestions.push_back({"Replace '" + name + "' with '" + best + "'",
                                        {{"replace", generated_pointer, "", json(best)}},
                                        SuggestionApplicability::Maybe});
}

void add_unknown_fields(DiagnosticAccumulator&                  diagnostics,
                        const json&                             value,
                        std::string_view                        pointer,
                        std::initializer_list<std::string_view> allowed) {
    if (!value.is_object()) return;
    const std::vector<std::string> known(allowed.begin(), allowed.end());
    for (const auto& [field, ignored] : value.items()) {
        (void)ignored;
        if (std::find(allowed.begin(), allowed.end(), field) != allowed.end()) continue;
        auto& pending = diagnostics.add(CompilePhase::Schema, "P_SCHEMA_UNKNOWN_FIELD",
                                        DiagnosticSeverity::Error, child_pointer(pointer, field),
                                        "Unknown field in closed Program-v1 object",
                                        json{{"field", field}});
        add_rename_help(pending.help, pointer, field, known);
    }
}

void add_required(DiagnosticAccumulator& diagnostics,
                  std::string_view       parent,
                  std::string_view       field) {
    diagnostics.add(CompilePhase::Schema, "P_SCHEMA_REQUIRED", DiagnosticSeverity::Error,
                    child_pointer(parent, field), "Required Program-v1 field is absent",
                    json{{"field", field}});
}

std::string json_type_name(const json& value) {
    if (value.is_null()) return "null";
    if (value.is_boolean()) return "boolean";
    if (value.is_number_integer() || value.is_number_unsigned()) return "integer";
    if (value.is_number_float()) return "number";
    if (value.is_string()) return "string";
    if (value.is_array()) return "array";
    if (value.is_object()) return "object";
    return "unknown";
}

void add_type(DiagnosticAccumulator& diagnostics,
              std::string_view       pointer,
              std::string_view       expected,
              const json&            actual) {
    diagnostics.add(CompilePhase::Schema, "P_SCHEMA_TYPE", DiagnosticSeverity::Error,
                    std::string(pointer), "Program-v1 field has the wrong JSON type",
                    json{{"expected", expected}, {"actual", json_type_name(actual)}});
}

bool valid_nonempty_utf8(std::string_view value) {
    if (value.empty()) return false;
    try {
        detail::validate_utf8(value);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

struct ParsedProgram {
    std::uint32_t                       schema_version = 0;
    ContractRecord                      input_contract;
    ContractRecord                      output_contract;
    std::string                         root_name;
    json                                core_definition;
    std::vector<BudgetRequirement>      budgets;
    std::map<std::string, std::string>  budget_pointers;
};

void validate_program_version(const ProgramSource&   source,
                              const json&            document,
                              ParsedProgram&          output,
                              DiagnosticAccumulator& diagnostics) {
    constexpr std::string_view pointer = "/program_schema_version";
    if (!is_supported_program_schema_version(source.schema_version())) {
        diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                        std::string(pointer), "Program source metadata uses an unsupported schema version",
                        json{{"source_schema_version", source.schema_version()},
                             {"supported",
                              json::array({PROGRAM_SCHEMA_VERSION_V1,
                                           PROGRAM_SCHEMA_VERSION_V2,
                                           PROGRAM_SCHEMA_VERSION_V3,
                                           PROGRAM_SCHEMA_VERSION_V4})}});
    }
    if (!document.contains("program_schema_version")) {
        diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                        std::string(pointer), "Program document requires an explicit schema version",
                        json{{"supported",
                              json::array({PROGRAM_SCHEMA_VERSION_V1,
                                           PROGRAM_SCHEMA_VERSION_V2,
                                           PROGRAM_SCHEMA_VERSION_V3,
                                           PROGRAM_SCHEMA_VERSION_V4})}});
        return;
    }
    const auto encoded = unsigned_integer(document["program_schema_version"]);
    if (!encoded || !is_supported_program_schema_version(*encoded)) {
        diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                        std::string(pointer), "Program document uses an unsupported schema version",
                        json{{"supported",
                              json::array({PROGRAM_SCHEMA_VERSION_V1,
                                           PROGRAM_SCHEMA_VERSION_V2,
                                           PROGRAM_SCHEMA_VERSION_V3,
                                           PROGRAM_SCHEMA_VERSION_V4})}});
        return;
    }
    output.schema_version = static_cast<std::uint32_t>(*encoded);
    if (source.schema_version() != output.schema_version) {
        diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                        std::string(pointer),
                        "Program source metadata and document schema versions must match",
                        json{{"source_schema_version", source.schema_version()},
                             {"document_schema_version", output.schema_version}});
    }
}

void validate_contract(const json&            document,
                       std::string_view       field,
                       ContractRecord&        output,
                       DiagnosticAccumulator& diagnostics) {
    const auto pointer = child_pointer("", field);
    if (!document.contains(std::string(field))) {
        add_required(diagnostics, "", field);
        return;
    }
    const auto& value = document[std::string(field)];
    if (!value.is_object()) {
        add_type(diagnostics, pointer, "object", value);
        return;
    }
    add_unknown_fields(diagnostics, value, pointer, {"schema_version", "schema"});
    if (!value.contains("schema_version")) {
        add_required(diagnostics, pointer, "schema_version");
    } else {
        const auto version = unsigned_integer(value["schema_version"]);
        if (!version) {
            add_type(diagnostics, child_pointer(pointer, "schema_version"), "uint64",
                     value["schema_version"]);
        } else if (*version != 1) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                            child_pointer(pointer, "schema_version"),
                            "Program contract requires schema version 1",
                            json{{"supported", 1}, {"actual", *version}});
        } else
            output.schema_version = 1;
    }
    if (!value.contains("schema")) {
        add_required(diagnostics, pointer, "schema");
    } else if (!value["schema"].is_object()) {
        add_type(diagnostics, child_pointer(pointer, "schema"), "object", value["schema"]);
    } else {
        output.schema = detail::owned_json_copy(value["schema"]);
        try {
            validate_contract_schema(output, child_pointer(pointer, "schema"));
        } catch (const std::exception& error) {
            diagnostics.add(CompilePhase::Schema, "P_CONTRACT_SCHEMA", DiagnosticSeverity::Error,
                            child_pointer(pointer, "schema"),
                            "Program contract uses an invalid or unsupported schema",
                            json{{"error", error.what()}});
        }
    }
}

void validate_root(const json&            document,
                   ParsedProgram&         output,
                   DiagnosticAccumulator& diagnostics) {
    constexpr std::string_view pointer = "/root";
    if (!document.contains("root")) {
        add_required(diagnostics, "", "root");
        return;
    }
    const auto& root = document["root"];
    if (!root.is_object()) {
        add_type(diagnostics, pointer, "object", root);
        return;
    }
    add_unknown_fields(diagnostics, root, pointer,
                       {"op", "name", "definition", "children", "condition", "then", "else",
                        "body", "max_iterations", "max_attempts", "branches", "min_success",
                        "items", "child_binding", "timeout_ms", "scope", "reason", "value",
                        "item_source", "input_binding", "output_binding", "max_items",
                        "max_in_flight", "max_output_bytes", "failure_policy", "proposal_source",
                        "max_tasks", "max_edges", "max_depth", "max_dynamic_compiles",
                        "max_total_children", "max_concurrency"});
    if (!root.contains("op")) {
        add_required(diagnostics, pointer, "op");
    } else if (!root["op"].is_string()) {
        add_type(diagnostics, "/root/op", "string", root["op"]);
    } else {
        const auto op = root["op"].get<std::string>();
        static constexpr std::array<std::string_view, 17> operations = {
            "call_core", "sequence", "branch", "loop", "retry", "parallel", "race", "quorum",
            "map",       "spawn",    "await",  "emit", "checkpoint", "cancel", "return",
            "parallel_map", "expand_task_graph"};
        if (std::find(operations.begin(), operations.end(), op) == operations.end()) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_OPERATION",
                            DiagnosticSeverity::Error, "/root/op",
                            "Program root operation is not supported",
                            json{{"operation", op}});
        } else if (output.schema_version == PROGRAM_SCHEMA_VERSION_V1 && op != "call_core") {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_OPERATION",
                            DiagnosticSeverity::Error, "/root/op",
                            "Program schema version 1 permits only a call_core root",
                            json{{"schema_version", PROGRAM_SCHEMA_VERSION_V1},
                                 {"operation", op},
                                 {"supported", "call_core"}});
        } else if (op == "expand_task_graph" &&
                   output.schema_version != PROGRAM_SCHEMA_VERSION_V4) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_OPERATION",
                            DiagnosticSeverity::Error, "/root/op",
                            "expand_task_graph requires Program schema version 4",
                            json{{"minimum_schema_version", PROGRAM_SCHEMA_VERSION_V4},
                                 {"actual_schema_version", output.schema_version}});
        }
    }
    if (!root.contains("name")) {
        diagnostics.add(CompilePhase::Normalize, "P_ROOT_NAME", DiagnosticSeverity::Error,
                        "/root/name", "Program root name is required", json::object());
    } else if (!root["name"].is_string()) {
        add_type(diagnostics, "/root/name", "string", root["name"]);
    } else {
        output.root_name = root["name"].get<std::string>();
        if (!valid_nonempty_utf8(output.root_name)) {
            diagnostics.add(CompilePhase::Normalize, "P_ROOT_NAME", DiagnosticSeverity::Error,
                            "/root/name", "Program root name must be nonempty UTF-8",
                            json::object());
        }
    }
    if (!root.contains("definition")) {
        add_required(diagnostics, pointer, "definition");
        return;
    }
    if (!root["definition"].is_object()) {
        add_type(diagnostics, "/root/definition", "object", root["definition"]);
        return;
    }
    output.core_definition = detail::owned_json_copy(root["definition"]);
    const auto& definition = output.core_definition;
    if (!definition.contains("schema_version")) {
        diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                        "/root/definition/schema_version",
                        "Embedded Core definition requires explicit schema version 1",
                        json{{"supported", 1}});
    } else {
        const auto version = unsigned_integer(definition["schema_version"]);
        if (!version || *version != 1) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_VERSION", DiagnosticSeverity::Error,
                            "/root/definition/schema_version",
                            "Embedded Core definition requires schema version 1",
                            json{{"supported", 1}});
        }
    }
    if (!definition.contains("name") || !definition["name"].is_string()) {
        diagnostics.add(CompilePhase::Normalize, "P_ROOT_NAME", DiagnosticSeverity::Error,
                        "/root/definition/name",
                        "Embedded Core definition requires an explicit string name",
                        json::object());
    } else {
        const auto core_name = definition["name"].get<std::string>();
        if (!valid_nonempty_utf8(core_name) || core_name != output.root_name) {
            diagnostics.add(CompilePhase::Normalize, "P_ROOT_NAME", DiagnosticSeverity::Error,
                            "/root/definition/name",
                            "Root name must equal the embedded Core topology name",
                            json{{"root_name", output.root_name}, {"core_name", core_name}});
        }
    }
    if (!definition.contains("nodes")) {
        add_required(diagnostics, "/root/definition", "nodes");
    } else if (!definition["nodes"].is_object()) {
        add_type(diagnostics, "/root/definition/nodes", "nonempty object", definition["nodes"]);
    } else if (definition["nodes"].empty()) {
        diagnostics.add(CompilePhase::Normalize, "P_ROOT_OPERATION", DiagnosticSeverity::Error,
                        "/root/definition/nodes",
                        "A call_core operation requires at least one Core node", json::object());
    }
}
void validate_condition(const json&            value,
                        std::string_view       pointer,
                        DiagnosticAccumulator& diagnostics,
                        std::size_t            depth = 0) {
    check_walk_depth(depth, "Program condition check");
    if (!value.is_object()) {
        add_type(diagnostics, pointer, "object", value);
        return;
    }
    add_unknown_fields(diagnostics, value, pointer,
                       {"path", "equals", "not_equals", "exists", "all", "any", "not"});
    std::size_t alternatives = 0;
    for (const auto field : {"equals", "not_equals", "exists", "all", "any", "not"}) {
        if (value.contains(field)) ++alternatives;
    }
    if (value.contains("path") &&
        (!value["path"].is_string() || value["path"].get<std::string>().empty())) {
        add_type(diagnostics, child_pointer(pointer, "path"), "nonempty string", value["path"]);
    } else if (value.contains("path")) {
        try {
            detail::validate_json_pointer(value["path"].get<std::string>());
        } catch (const std::exception& error) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_CONDITION", DiagnosticSeverity::Error,
                            child_pointer(pointer, "path"),
                            "Program condition path must be a valid RFC 6901 JSON pointer",
                            json{{"error", error.what()}});
        }
    }
    if (alternatives != 1) {
        diagnostics.add(CompilePhase::Normalize, "P_PLAN_CONDITION", DiagnosticSeverity::Error,
                        std::string(pointer), "A Program condition requires exactly one predicate",
                        json{{"predicates", alternatives}});
        return;
    }
    if ((value.contains("equals") || value.contains("not_equals") || value.contains("exists")) &&
        !value.contains("path")) {
        add_required(diagnostics, pointer, "path");
    }
    if (value.contains("exists") && !value["exists"].is_boolean())
        add_type(diagnostics, child_pointer(pointer, "exists"), "boolean", value["exists"]);
    if (value.contains("all") || value.contains("any")) {
        const auto  field = value.contains("all") ? "all" : "any";
        const auto& list  = value[field];
        if (!list.is_array() || list.empty()) {
            add_type(diagnostics, child_pointer(pointer, field), "nonempty array", list);
        } else {
            for (std::size_t index = 0; index < list.size(); ++index)
                validate_condition(
                    list[index],
                    child_pointer(child_pointer(pointer, field), std::to_string(index)),
                    diagnostics, depth + 1);
        }
    }
    if (value.contains("not"))
        validate_condition(value["not"], child_pointer(pointer, "not"), diagnostics, depth + 1);
}

std::string lower_operation(const json& authored,
                            std::string        operation_id,
                            std::string_view   pointer,
                            std::string_view   root_name,
                            std::uint32_t      schema_version,
                            bool               is_root,
                            std::vector<json>& operations,
                            DiagnosticAccumulator& diagnostics) {
    if (!authored.is_object()) {
        add_type(diagnostics, pointer, "object", authored);
        return operation_id;
    }
    if (!authored.contains("op")) {
        add_required(diagnostics, pointer, "op");
        return operation_id;
    }
    if (!authored["op"].is_string()) {
        add_type(diagnostics, child_pointer(pointer, "op"), "string", authored["op"]);
        return operation_id;
    }

    const auto op      = authored["op"].get<std::string>();
    const auto allowed = [&](std::initializer_list<std::string_view> fields) {
        add_unknown_fields(diagnostics, authored, pointer, fields);
    };
    json       lowered{{"id", operation_id}, {"op", op}, {"source_pointer", std::string(pointer)}};
    const auto child = [&](const json& value, std::string_view field, std::size_t index) {
        const auto child_id = operation_id + "." + std::to_string(index);
        return lower_operation(value, child_id, child_pointer(pointer, field) + "/" +
                                               std::to_string(index),
                               root_name, schema_version, false, operations, diagnostics);
    };
    const auto singular_child = [&](const json& value, std::string_view field, std::size_t index) {
        const auto child_id = operation_id + "." + std::to_string(index);
        return lower_operation(value, child_id, child_pointer(pointer, field),
                               root_name, schema_version, false, operations, diagnostics);
    };
    const auto required_object = [&](std::string_view field) -> std::optional<json> {
        const auto field_pointer = child_pointer(pointer, field);
        const auto key           = std::string(field);
        if (!authored.contains(key)) {
            add_required(diagnostics, pointer, field);
            return std::nullopt;
        }
        const auto value = authored[key];
        if (!value.is_object()) {
            add_type(diagnostics, field_pointer, "object", value);
            return std::nullopt;
        }
        return value;
    };
    const auto optional_string = [&](std::string_view field) {
        const auto key = std::string(field);
        if (!authored.contains(key)) return;
        if (!authored[key].is_string() || authored[key].get<std::string>().empty())
            add_type(diagnostics, child_pointer(pointer, field), "nonempty string", authored[key]);
        else
            lowered[key] = authored[key].get<std::string>();
    };
    const auto optional_bound = [&](std::string_view field, std::uint64_t maximum) {
        const auto key = std::string(field);
        if (!authored.contains(key)) return;
        const auto value = unsigned_integer(authored[key]);
        if (!value || *value == 0 || *value > maximum) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_BOUND", DiagnosticSeverity::Error,
                            child_pointer(pointer, field),
                            "Program operation bound is outside its supported range",
                            json{{"maximum", maximum}});
        } else {
            lowered[key] = *value;
        }
    };

    if (op == "call_core") {
        if (is_root)
            allowed({"op", "name", "definition"});
        else
            allowed({"op", "core"});
        if (authored.contains("core") &&
            (!authored["core"].is_string() || authored["core"].get<std::string>() != root_name)) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_CORE", DiagnosticSeverity::Error,
                            child_pointer(pointer, "core"),
                            "Every call_core operation must reference the sealed root Core",
                            json{{"required", std::string(root_name)}});
        }
        lowered["core"] = std::string(root_name);
    } else if (op == "sequence") {
        if (is_root)
            allowed({"op", "name", "definition", "children"});
        else
            allowed({"op", "children"});
        if (!authored.contains("children") || !authored["children"].is_array() ||
            authored["children"].empty()) {
            if (!authored.contains("children"))
                add_required(diagnostics, pointer, "children");
            else
                add_type(diagnostics, child_pointer(pointer, "children"), "nonempty array",
                         authored["children"]);
        } else {
            json ids = json::array();
            for (std::size_t index = 0; index < authored["children"].size(); ++index)
                ids.push_back(child(authored["children"][index], "children", index));
            lowered["children"] = std::move(ids);
        }
    } else if (op == "branch") {
        if (is_root)
            allowed({"op", "name", "definition", "condition", "then", "else"});
        else
            allowed({"op", "condition", "then", "else"});
        if (!authored.contains("condition"))
            add_required(diagnostics, pointer, "condition");
        else {
            validate_condition(authored["condition"], child_pointer(pointer, "condition"),
                               diagnostics);
            lowered["condition"] = detail::owned_json_copy(authored["condition"]);
        }
        const auto then_value = required_object("then");
        if (then_value) lowered["then"] = singular_child(*then_value, "then", 0);
        if (authored.contains("else")) {
            const auto else_value = required_object("else");
            if (else_value) lowered["else"] = singular_child(*else_value, "else", 1);
        }
    } else if (op == "loop") {
        if (is_root)
            allowed({"op", "name", "definition", "condition", "body", "max_iterations"});
        else
            allowed({"op", "condition", "body", "max_iterations"});
        if (!authored.contains("condition"))
            add_required(diagnostics, pointer, "condition");
        else {
            validate_condition(authored["condition"], child_pointer(pointer, "condition"),
                               diagnostics);
            lowered["condition"] = detail::owned_json_copy(authored["condition"]);
        }
        const auto body = required_object("body");
        if (body) lowered["body"] = singular_child(*body, "body", 0);
        if (!authored.contains("max_iterations")) {
            add_required(diagnostics, pointer, "max_iterations");
        } else if (const auto maximum = unsigned_integer(authored["max_iterations"]);
                   !maximum || *maximum == 0 || *maximum > 1000000) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_BOUND", DiagnosticSeverity::Error,
                            child_pointer(pointer, "max_iterations"),
                            "Program loop bound must be in the range 1..1000000", json::object());
        } else {
            lowered["max_iterations"] = *maximum;
        }
    } else if (op == "retry") {
        if (is_root)
            allowed({"op", "name", "definition", "body", "max_attempts"});
        else
            allowed({"op", "body", "max_attempts"});
        const auto body = required_object("body");
        if (body) lowered["body"] = singular_child(*body, "body", 0);
        if (!authored.contains("max_attempts")) {
            add_required(diagnostics, pointer, "max_attempts");
        } else if (const auto maximum = unsigned_integer(authored["max_attempts"]);
                   !maximum || *maximum == 0 || *maximum > 1000000) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_BOUND", DiagnosticSeverity::Error,
                            child_pointer(pointer, "max_attempts"),
                            "Program retry bound must be in the range 1..1000000", json::object());
        } else {
            lowered["max_attempts"] = *maximum;
        }
    } else if (op == "parallel" || op == "race") {
        if (is_root)
            allowed({"op", "name", "definition", "branches"});
        else
            allowed({"op", "branches"});
        if (!authored.contains("branches") || !authored["branches"].is_array() ||
            authored["branches"].size() < 2) {
            if (!authored.contains("branches"))
                add_required(diagnostics, pointer, "branches");
            else
                add_type(diagnostics, child_pointer(pointer, "branches"),
                         "array with at least two entries", authored["branches"]);
        } else if (op == "race" && authored["branches"].size() != 2) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_RACE_ARITY",
                            DiagnosticSeverity::Error, child_pointer(pointer, "branches"),
                            "Program race currently requires exactly two branches",
                            json{{"actual", authored["branches"].size()}, {"supported", 2}});
        } else {
            json ids = json::array();
            for (std::size_t index = 0; index < authored["branches"].size(); ++index)
                ids.push_back(child(authored["branches"][index], "branches", index));
            lowered["branches"] = std::move(ids);
        }
    } else if (op == "quorum") {
        if (is_root)
            allowed({"op", "name", "definition", "branches", "min_success"});
        else
            allowed({"op", "branches", "min_success"});
        if (!authored.contains("branches") || !authored["branches"].is_array() ||
            authored["branches"].size() < 2) {
            if (!authored.contains("branches"))
                add_required(diagnostics, pointer, "branches");
            else
                add_type(diagnostics, child_pointer(pointer, "branches"), "array with two entries",
                         authored["branches"]);
        } else {
            json ids = json::array();
            for (std::size_t index = 0; index < authored["branches"].size(); ++index)
                ids.push_back(child(authored["branches"][index], "branches", index));
            lowered["branches"] = std::move(ids);
            if (!authored.contains("min_success")) {
                add_required(diagnostics, pointer, "min_success");
            } else if (const auto minimum = unsigned_integer(authored["min_success"]);
                       !minimum || *minimum == 0 || *minimum > authored["branches"].size()) {
                diagnostics.add(CompilePhase::Normalize, "P_PLAN_QUORUM", DiagnosticSeverity::Error,
                                child_pointer(pointer, "min_success"),
                                "Program quorum min_success must be within its branch count",
                                json{{"branch_count", authored["branches"].size()}});
            } else {
                lowered["min_success"] = *minimum;
            }
        }
    } else if (op == "map") {
        if (is_root)
            allowed({"op", "name", "definition", "items", "body"});
        else
            allowed({"op", "items", "body"});
        if (!authored.contains("items") || !authored["items"].is_array() ||
            authored["items"].empty() || authored["items"].size() > 1000000) {
            if (!authored.contains("items"))
                add_required(diagnostics, pointer, "items");
            else
                add_type(diagnostics, child_pointer(pointer, "items"),
                         "nonempty array with at most 1000000 entries", authored["items"]);
        } else {
            lowered["items"] = detail::owned_json_copy(authored["items"]);
        }
        const auto body = required_object("body");
        if (body) lowered["body"] = singular_child(*body, "body", 0);
    } else if (op == "parallel_map") {
        if (schema_version != PROGRAM_SCHEMA_VERSION_V3) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_OPERATION", DiagnosticSeverity::Error,
                            child_pointer(pointer, "op"),
                            "parallel_map requires Program schema version 3",
                            json{{"minimum_schema_version", PROGRAM_SCHEMA_VERSION_V3},
                                 {"actual_schema_version", schema_version}});
        }
        if (is_root) {
            allowed({"op", "name", "definition", "item_source", "child_binding", "input_binding",
                     "output_binding", "max_items", "max_in_flight", "max_output_bytes",
                     "failure_policy"});
        } else {
            allowed({"op", "item_source", "child_binding", "input_binding", "output_binding",
                     "max_items", "max_in_flight", "max_output_bytes", "failure_policy"});
        }

        std::optional<std::uint64_t> literal_item_count;
        if (!authored.contains("item_source")) {
            add_required(diagnostics, pointer, "item_source");
        } else if (!authored["item_source"].is_object()) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_SOURCE",
                            DiagnosticSeverity::Error, child_pointer(pointer, "item_source"),
                            "parallel_map item_source must be an object", json::object());
        } else {
            const auto& item_source = authored["item_source"];
            const auto  item_pointer = child_pointer(pointer, "item_source");
            add_unknown_fields(diagnostics, item_source, item_pointer, {"literal", "artifact", "field"});
            const bool has_literal  = item_source.contains("literal");
            const bool has_artifact = item_source.contains("artifact");
            const bool has_field    = item_source.contains("field");
            if (has_literal) {
                if (has_artifact || has_field || !item_source["literal"].is_array() ||
                    item_source["literal"].size() > 1000000) {
                    diagnostics.add(
                        CompilePhase::Normalize, "P_PARALLEL_MAP_SOURCE", DiagnosticSeverity::Error,
                        item_pointer,
                        "parallel_map item_source must contain exactly one bounded literal array",
                        json::object());
                } else {
                    literal_item_count = item_source["literal"].size();
                    lowered["item_source"] =
                        json{{"literal", detail::owned_json_copy(item_source["literal"])}};
                }
            } else if (has_artifact || has_field) {
                if (!has_artifact || !has_field || !item_source["artifact"].is_string() ||
                    item_source["artifact"].get<std::string>() != "input" ||
                    !item_source["field"].is_string()) {
                    diagnostics.add(
                        CompilePhase::Normalize, "P_PARALLEL_MAP_SOURCE", DiagnosticSeverity::Error,
                        item_pointer,
                        "parallel_map item_source must name an input artifact JSON Pointer",
                        json::object());
                } else {
                    try {
                        detail::validate_json_pointer(item_source["field"].get<std::string>());
                        lowered["item_source"] =
                            json{{"artifact", "input"}, {"field", item_source["field"]}};
                    } catch (const std::exception& error) {
                        diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_SOURCE",
                                        DiagnosticSeverity::Error,
                                        child_pointer(item_pointer, "field"),
                                        "parallel_map item_source field must be a JSON Pointer",
                                        json{{"detail", error.what()}});
                    }
                }
            } else {
                diagnostics.add(
                    CompilePhase::Normalize, "P_PARALLEL_MAP_SOURCE", DiagnosticSeverity::Error,
                    item_pointer,
                    "parallel_map item_source requires literal items or an input artifact field",
                    json::object());
            }
        }

        if (!authored.contains("child_binding") || !authored["child_binding"].is_string() ||
            authored["child_binding"].get<std::string>().empty()) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                            DiagnosticSeverity::Error, child_pointer(pointer, "child_binding"),
                            "parallel_map requires a nonempty admitted child binding",
                            json::object());
        } else {
            lowered["child_binding"] = authored["child_binding"].get<std::string>();
        }

        const auto validate_endpoint = [&](const json& endpoint,
                                           std::string_view endpoint_pointer)
            -> std::optional<std::string> {
            if (!endpoint.is_object()) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                                DiagnosticSeverity::Error, std::string(endpoint_pointer),
                                "parallel_map binding endpoint must be an object", json::object());
                return std::nullopt;
            }
            add_unknown_fields(diagnostics, endpoint, endpoint_pointer, {"field"});
            if (!endpoint.contains("field") || !endpoint["field"].is_string()) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                                DiagnosticSeverity::Error,
                                child_pointer(endpoint_pointer, "field"),
                                "parallel_map binding endpoint requires a JSON Pointer field",
                                json::object());
                return std::nullopt;
            }
            try {
                const auto field = endpoint["field"].get<std::string>();
                detail::validate_json_pointer(field);
                return field;
            } catch (const std::exception& error) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                                DiagnosticSeverity::Error,
                                child_pointer(endpoint_pointer, "field"),
                                "parallel_map binding field must be a JSON Pointer",
                                json{{"detail", error.what()}});
                return std::nullopt;
            }
        };

        if (!authored.contains("input_binding") || !authored["input_binding"].is_object()) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                            DiagnosticSeverity::Error, child_pointer(pointer, "input_binding"),
                            "parallel_map requires input_binding", json::object());
        } else {
            const auto& input_binding = authored["input_binding"];
            const auto input_pointer = child_pointer(pointer, "input_binding");
            add_unknown_fields(diagnostics, input_binding, input_pointer, {"from", "to"});
            if (!input_binding.contains("from") || !input_binding.contains("to")) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                                DiagnosticSeverity::Error, input_pointer,
                                "parallel_map input_binding requires from and to endpoints",
                                json::object());
            } else {
                const auto from =
                    validate_endpoint(input_binding["from"], child_pointer(input_pointer, "from"));
                const auto to =
                    validate_endpoint(input_binding["to"], child_pointer(input_pointer, "to"));
                if (from && to) {
                    lowered["input_binding"] =
                        json{{"from", json{{"field", *from}}}, {"to", json{{"field", *to}}}};
                }
            }
        }

        if (!authored.contains("output_binding") || !authored["output_binding"].is_object()) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                            DiagnosticSeverity::Error, child_pointer(pointer, "output_binding"),
                            "parallel_map requires output_binding", json::object());
        } else {
            const auto& output_binding = authored["output_binding"];
            const auto output_pointer = child_pointer(pointer, "output_binding");
            add_unknown_fields(diagnostics, output_binding, output_pointer, {"from"});
            if (!output_binding.contains("from")) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BINDING",
                                DiagnosticSeverity::Error, output_pointer,
                                "parallel_map output_binding requires a from endpoint",
                                json::object());
            } else if (const auto from = validate_endpoint(
                           output_binding["from"], child_pointer(output_pointer, "from"))) {
                lowered["output_binding"] = json{{"from", json{{"field", *from}}}};
            }
        }

        const auto map_bound = [&](std::string_view field, std::uint64_t maximum)
            -> std::optional<std::uint64_t> {
            const auto key = std::string(field);
            if (!authored.contains(key)) {
                add_required(diagnostics, pointer, field);
                return std::nullopt;
            }
            const auto value = unsigned_integer(authored[key]);
            if (!value || *value == 0 || *value > maximum) {
                diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BOUND",
                                DiagnosticSeverity::Error, child_pointer(pointer, field),
                                "parallel_map bound is outside its supported range",
                                json{{"maximum", maximum}});
                return std::nullopt;
            }
            lowered[key] = *value;
            return value;
        };
        const auto max_items       = map_bound("max_items", 1000000);
        const auto max_in_flight   = map_bound("max_in_flight", 1000000);
        const auto max_output_bytes = map_bound("max_output_bytes", 1ULL << 30);
        (void)max_output_bytes;
        if (max_items && max_in_flight && *max_in_flight > *max_items) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BOUND",
                            DiagnosticSeverity::Error, child_pointer(pointer, "max_in_flight"),
                            "parallel_map max_in_flight cannot exceed max_items",
                            json{{"max_items", *max_items}, {"max_in_flight", *max_in_flight}});
        }
        if (literal_item_count && max_items && *literal_item_count > *max_items) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_BOUND",
                            DiagnosticSeverity::Error, child_pointer(pointer, "max_items"),
                            "parallel_map literal item count cannot exceed max_items",
                            json{{"literal_item_count", *literal_item_count},
                                 {"max_items", *max_items}});
        }
        if (!authored.contains("failure_policy") || !authored["failure_policy"].is_string() ||
            (authored["failure_policy"].get<std::string>() != "fail_fast" &&
             authored["failure_policy"].get<std::string>() != "collect")) {
            diagnostics.add(CompilePhase::Normalize, "P_PARALLEL_MAP_FAILURE",
                            DiagnosticSeverity::Error, child_pointer(pointer, "failure_policy"),
                            "parallel_map failure_policy must be fail_fast or collect",
                            json::object());
        } else {
            lowered["failure_policy"] = authored["failure_policy"].get<std::string>();
        }
    } else if (op == "expand_task_graph") {
        if (schema_version != PROGRAM_SCHEMA_VERSION_V4) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_OPERATION",
                            DiagnosticSeverity::Error, child_pointer(pointer, "op"),
                            "expand_task_graph requires Program schema version 4",
                            json{{"required_schema_version", PROGRAM_SCHEMA_VERSION_V4},
                                 {"actual_schema_version", schema_version}});
        }
        if (is_root)
            allowed({"op", "name", "definition", "proposal_source", "max_tasks", "max_edges",
                     "max_depth", "max_dynamic_compiles", "max_total_children",
                     "max_concurrency", "failure_policy"});
        else
            allowed({"op", "proposal_source", "max_tasks", "max_edges", "max_depth",
                     "max_dynamic_compiles", "max_total_children", "max_concurrency",
                     "failure_policy"});
        const auto source = required_object("proposal_source");
        if (source) {
            add_unknown_fields(diagnostics, *source, child_pointer(pointer, "proposal_source"),
                               {"inline", "artifact", "field"});
            const auto source_pointer = child_pointer(pointer, "proposal_source");
            const bool has_inline = source->contains("inline");
            const bool has_artifact = source->contains("artifact");
            const bool has_field = source->contains("field");
            if (has_inline) {
                if (source->size() != 1 || !(*source)["inline"].is_object()) {
                    diagnostics.add(CompilePhase::Normalize, "P_EXPAND_SOURCE",
                                    DiagnosticSeverity::Error, source_pointer,
                                    "expand_task_graph inline proposal_source must contain only an object",
                                    json::object());
                } else {
                    lowered["proposal_source"] =
                        json{{"inline", detail::owned_json_copy((*source)["inline"])}};
                }
            } else if (has_artifact || has_field) {
                if (source->size() != 2 || !has_artifact || !has_field ||
                    !(*source)["artifact"].is_string() ||
                    (*source)["artifact"].get<std::string>() != "input" ||
                    !(*source)["field"].is_string()) {
                    diagnostics.add(CompilePhase::Normalize, "P_EXPAND_SOURCE",
                                    DiagnosticSeverity::Error, source_pointer,
                                    "expand_task_graph proposal_source must name an input JSON Pointer",
                                    json::object());
                } else {
                    try {
                        detail::validate_json_pointer((*source)["field"].get<std::string>());
                        lowered["proposal_source"] = detail::owned_json_copy(*source);
                    } catch (const std::exception& error) {
                        diagnostics.add(CompilePhase::Normalize, "P_EXPAND_SOURCE",
                                        DiagnosticSeverity::Error,
                                        child_pointer(source_pointer, "field"),
                                        "expand_task_graph proposal_source field must be a JSON Pointer",
                                        json{{"detail", error.what()}});
                    }
                }
            } else {
                diagnostics.add(CompilePhase::Normalize, "P_EXPAND_SOURCE",
                                DiagnosticSeverity::Error, source_pointer,
                                "expand_task_graph proposal_source requires inline or input artifact",
                                json::object());
            }
        }
        const auto required_bound = [&](std::string_view field, std::uint64_t maximum) {
            const auto key = std::string(field);
            if (!authored.contains(key)) {
                add_required(diagnostics, pointer, field);
                return;
            }
            const auto value = unsigned_integer(authored[key]);
            if (!value || *value == 0 || *value > maximum) {
                diagnostics.add(CompilePhase::Normalize, "P_EXPAND_BOUND",
                                DiagnosticSeverity::Error, child_pointer(pointer, field),
                                "expand_task_graph bound is outside its supported range",
                                json{{"maximum", maximum}});
            } else {
                lowered[key] = *value;
            }
        };
        required_bound("max_tasks", 1000000);
        required_bound("max_edges", 4000000);
        required_bound("max_depth", 1024);
        required_bound("max_dynamic_compiles", 1000000);
        required_bound("max_total_children", 1000000);
        required_bound("max_concurrency", 1000000);
        if (!authored.contains("failure_policy") || !authored["failure_policy"].is_string() ||
            (authored["failure_policy"].get<std::string>() != "fail_fast" &&
             authored["failure_policy"].get<std::string>() != "collect")) {
            diagnostics.add(CompilePhase::Normalize, "P_EXPAND_FAILURE",
                            DiagnosticSeverity::Error, child_pointer(pointer, "failure_policy"),
                            "expand_task_graph failure_policy must be fail_fast or collect",
                            json::object());
        } else {
            lowered["failure_policy"] = authored["failure_policy"].get<std::string>();
        }
    } else if (op == "spawn") {
        if (is_root)
            allowed({"op", "name", "definition", "child_binding", "body"});
        else
            allowed({"op", "child_binding", "body"});
        if (!authored.contains("child_binding") || !authored["child_binding"].is_string() ||
            authored["child_binding"].get<std::string>().empty()) {
            add_required(diagnostics, pointer, "child_binding");
        } else {
            lowered["child_binding"] = authored["child_binding"].get<std::string>();
        }
        if (authored.contains("body")) {
            diagnostics.add(CompilePhase::Normalize, "P_PLAN_SPAWN_SHAPE",
                            DiagnosticSeverity::Error, child_pointer(pointer, "body"),
                            "Program spawn dispatches a separately admitted child binding; it has "
                            "no inline body",
                            json::object());
        }
    } else if (op == "await") {
        if (is_root)
            allowed({"op", "name", "definition", "body", "timeout_ms"});
        else
            allowed({"op", "body", "timeout_ms"});
        const auto body = required_object("body");
        if (body) lowered["body"] = singular_child(*body, "body", 0);
        optional_bound("timeout_ms", 24ULL * 60ULL * 60ULL * 1000ULL);
    } else if (op == "checkpoint") {
        if (is_root)
            allowed({"op", "name", "definition", "body"});
        else
            allowed({"op", "body"});
        if (authored.contains("body")) {
            const auto body = required_object("body");
            if (body) lowered["body"] = singular_child(*body, "body", 0);
        }
    } else if (op == "cancel") {
        if (is_root)
            allowed({"op", "name", "definition", "scope", "reason"});
        else
            allowed({"op", "scope", "reason"});
        if (authored.contains("scope")) {
            if (!authored["scope"].is_string() || authored["scope"].get<std::string>().empty()) {
                add_type(diagnostics, child_pointer(pointer, "scope"), "nonempty string",
                         authored["scope"]);
            } else if (authored["scope"].get<std::string>() != "run") {
                diagnostics.add(CompilePhase::Normalize, "P_PLAN_CANCEL_SCOPE",
                                DiagnosticSeverity::Error, child_pointer(pointer, "scope"),
                                "Program cancel currently supports only the run scope",
                                json{{"supported", "run"}});
            } else {
                lowered["scope"] = authored["scope"].get<std::string>();
            }
        }
        optional_string("reason");
    } else if (op == "emit" || op == "return") {
        if (is_root)
            allowed({"op", "name", "definition", "value"});
        else
            allowed({"op", "value"});
        if (!authored.contains("value"))
            add_required(diagnostics, pointer, "value");
        else
            lowered["value"] = detail::owned_json_copy(authored["value"]);
    } else {
        diagnostics.add(CompilePhase::Normalize, "P_PLAN_OPERATION", DiagnosticSeverity::Error,
                        child_pointer(pointer, "op"), "Program operation is not supported",
                        json{{"operation", op}});
    }
    operations.push_back(std::move(lowered));
    return operation_id;
}

void validate_sealed_plan_dispatch(const ProgramPlan& plan, DiagnosticAccumulator& diagnostics) {
    for (const auto& node : plan.nodes()) {
        const auto& dispatch = node.dispatch();
        if (dispatch.source_pointer.empty() || dispatch.source_pointer.front() != '/') {
            diagnostics.add(
                CompilePhase::Seal, "P_PLAN_SOURCE_POINTER", DiagnosticSeverity::Error,
                node.source_pointer(), "Sealed Program operation has an invalid source pointer",
                json{{"operation_id", node.id()}, {"source_pointer", dispatch.source_pointer}});
        }
        const auto require = [&](const std::string& referenced, std::string_view field) {
            if (plan.find(referenced)) return;
            diagnostics.add(CompilePhase::Seal, "P_PLAN_REFERENCE", DiagnosticSeverity::Error,
                            node.source_pointer(),
                            "Sealed Program operation has a dangling dispatch reference",
                            json{{"operation_id", node.id()},
                                 {"field", std::string(field)},
                                 {"referenced_operation_id", referenced}});
        };
        for (const auto& child : dispatch.children)
            require(child, "children");
        if (dispatch.then_id) require(*dispatch.then_id, "then");
        if (dispatch.else_id) require(*dispatch.else_id, "else");
        if (dispatch.body) require(*dispatch.body, "body");
        for (const auto& branch : dispatch.branches)
            require(branch, "branches");
    }
    std::unordered_set<std::string> awaited_bodies;
    awaited_bodies.reserve(plan.nodes().size());
    for (const auto& candidate : plan.nodes()) {
        if (candidate.operation() == ProgramOperationKind::Await && candidate.dispatch().body) {
            awaited_bodies.insert(*candidate.dispatch().body);
        }
    }
    for (const auto& node : plan.nodes()) {
        if (node.operation() != ProgramOperationKind::Spawn) continue;
        if (!awaited_bodies.contains(node.id())) {
            diagnostics.add(CompilePhase::Seal, "P_PLAN_SPAWN_SHAPE", DiagnosticSeverity::Error,
                            node.source_pointer(),
                            "Program spawn must be the direct body of await so its durable child "
                            "handle is joined",
                            json{{"operation_id", node.id()}});
        }
    }
}

OrchestrationPlanRecord lower_plan(const json& root,
                                   std::string_view root_name,
                                   std::uint32_t schema_version,
                                   DiagnosticAccumulator& diagnostics) {
    std::vector<json> operations;
    lower_operation(root, "root", "/root", root_name, schema_version, true, operations, diagnostics);
    bool has_core           = false;
    bool has_child_dispatch = false;
    for (const auto& operation : operations) {
        const auto op = operation.value("op", "");
        has_core = has_core || op == "call_core";
        has_child_dispatch = has_child_dispatch || op == "spawn" || op == "parallel_map" ||
                             op == "expand_task_graph";
    }
    if (!has_core && !has_child_dispatch) {
        diagnostics.add(
            CompilePhase::Normalize, "P_PLAN_CORE", DiagnosticSeverity::Error, "/root",
            "A Program plan must contain either call_core or an admitted bounded child dispatch",
            json::object());
    }
    json operation_array = json::array();
    for (auto& operation : operations)
        operation_array.push_back(std::move(operation));
    json plan          = json::object();
    plan["root"]       = "root";
    plan["operations"] = std::move(operation_array);
    return OrchestrationPlanRecord{1, std::move(plan)};
}

bool contains_operation(const json& value, std::string_view wanted, std::size_t depth = 0) {
    if (value.is_object() || value.is_array()) check_walk_depth(depth, "Program operation scan");
    if (value.is_object()) {
        if (value.contains("op") && value["op"].is_string() &&
            value["op"].get<std::string>() == wanted)
            return true;
        for (const auto& [key, child] : value.items()) {
            (void)key;
            if (contains_operation(child, wanted, depth + 1)) return true;
        }
    } else if (value.is_array()) {
        for (const auto& child : value)
            if (contains_operation(child, wanted, depth + 1)) return true;
    }
    return false;
}

void validate_budgets(const json&            document,
                      ParsedProgram&         output,
                      DiagnosticAccumulator& diagnostics,
                      bool                   has_javascript_control,
                      std::uint32_t          max_supported_child_depth) {
    constexpr std::string_view pointer = "/declared_budget_requirements";
    if (!document.contains("declared_budget_requirements")) {
        diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                        std::string(pointer), "Program requires all nine finite budget records",
                        json::object());
        return;
    }
    const auto& values = document["declared_budget_requirements"];
    if (!values.is_array()) {
        add_type(diagnostics, pointer, "array", values);
        return;
    }
    const bool has_child_dispatch =
        document.contains("root") &&
        (contains_operation(document["root"], "spawn") ||
         contains_operation(document["root"], "parallel_map") ||
         contains_operation(document["root"], "expand_task_graph"));
    const bool has_dynamic_expansion =
        document.contains("root") && contains_operation(document["root"], "expand_task_graph");
    std::map<std::string, std::size_t> seen;
    std::map<std::string, std::uint64_t> child_budget_maxima;
    for (std::size_t index = 0; index < values.size(); ++index) {
        const auto  item_pointer = child_pointer(pointer, std::to_string(index));
        const auto& value        = values[index];
        if (!value.is_object()) {
            add_type(diagnostics, item_pointer, "object", value);
            continue;
        }
        add_unknown_fields(diagnostics, value, item_pointer, {"resource", "minimum", "maximum"});
        bool valid = true;
        for (const auto field : {"resource", "minimum", "maximum"}) {
            if (!value.contains(field)) {
                diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID",
                                DiagnosticSeverity::Error, child_pointer(item_pointer, field),
                                "Budget record is missing a required field",
                                json{{"field", field}});
                valid = false;
            }
        }
        if (!valid) continue;
        if (!value["resource"].is_string()) {
            add_type(diagnostics, child_pointer(item_pointer, "resource"), "string",
                     value["resource"]);
            continue;
        }
        const auto resource = value["resource"].get<std::string>();
        const auto minimum  = unsigned_integer(value["minimum"]);
        const auto maximum  = unsigned_integer(value["maximum"]);
        if (!minimum)
            add_type(diagnostics, child_pointer(item_pointer, "minimum"), "uint64",
                     value["minimum"]);
        if (!maximum)
            add_type(diagnostics, child_pointer(item_pointer, "maximum"), "uint64",
                     value["maximum"]);
        if (!minimum || !maximum) continue;
        if (std::find(kBudgetResources.begin(), kBudgetResources.end(), resource) ==
            kBudgetResources.end()) {
            diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                            child_pointer(item_pointer, "resource"),
                            "Budget resource is not part of the closed Program resource set",
                            json{{"resource", resource}});
            continue;
        }
        if (!seen.emplace(resource, index).second) {
            diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                            child_pointer(item_pointer, "resource"),
                            "Budget resource occurs more than once", json{{"resource", resource}});
            continue;
        }
        if (*maximum < *minimum) {
            diagnostics.add(
                CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                item_pointer, "Budget maximum must be greater than or equal to minimum",
                json{{"resource", resource}, {"minimum", *minimum}, {"maximum", *maximum}});
            continue;
        }
        if (output.schema_version == PROGRAM_SCHEMA_VERSION_V1 &&
            resource == "max_program_operations" && (*minimum != 1 || *maximum != 1)) {
            diagnostics.add(CompilePhase::Schema, "P_BUDGET_V1", DiagnosticSeverity::Error,
                            item_pointer,
                            "Program schema version 1 fixes max_program_operations to exactly one",
                            json{{"minimum", *minimum}, {"maximum", *maximum}});
            continue;
        }
        bool structural_valid = true;
        if (resource == "max_program_operations" || resource == "max_concurrency" ||
            resource == "max_core_steps") {
            structural_valid = *minimum >= 1;
        } else if (resource == "max_dynamic_compiles") {
            structural_valid = has_dynamic_expansion
                                   ? *minimum >= 1
                                   : (has_javascript_control || (*minimum == 0 && *maximum == 0));
        } else if (resource == "max_child_depth" || resource == "max_total_children") {
            structural_valid = true;
            if (has_child_dispatch) structural_valid = *minimum >= 1;
        }
        if (!structural_valid) {
            diagnostics.add(
                CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                item_pointer, "Budget record violates the Program structural floor",
                json{{"resource", resource}, {"minimum", *minimum}, {"maximum", *maximum}});
            continue;
        }
        if (resource == "max_child_depth" && *maximum > max_supported_child_depth) {
            diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                            item_pointer, "Child depth exceeds the supported hard ceiling",
                            json{{"resource", resource},
                                 {"maximum", *maximum},
                                 {"hard_ceiling", max_supported_child_depth}});
            continue;
        }
        if (resource == "max_child_depth" || resource == "max_total_children")
            child_budget_maxima.emplace(resource, *maximum);
        output.budgets.push_back({resource, *minimum, *maximum});
        output.budget_pointers.emplace(resource, item_pointer);
    }
    const auto child_depth    = child_budget_maxima.find("max_child_depth");
    const auto total_children = child_budget_maxima.find("max_total_children");
    if (child_depth != child_budget_maxima.end() && total_children != child_budget_maxima.end() &&
        (child_depth->second == 0) != (total_children->second == 0)) {
        diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                        std::string(pointer),
                        "Child depth and total-child budgets must be enabled together",
                        json{{"max_child_depth", child_depth->second},
                             {"max_total_children", total_children->second}});
    }
    for (const auto resource : kBudgetResources) {
        if (!seen.contains(std::string(resource))) {
            diagnostics.add(CompilePhase::Normalize, "P_BUDGET_INVALID", DiagnosticSeverity::Error,
                            std::string(pointer), "Budget closure is missing a required resource",
                            json{{"resource", std::string(resource)}});
        }
    }
    std::sort(output.budgets.begin(), output.budgets.end(),
              [](const auto& lhs, const auto& rhs) { return lhs.resource < rhs.resource; });
}

void validate_static_budget_requirements(const ParsedProgram&                    parsed,
                                         const ProgramStaticBudgetRequirements& required,
                                         DiagnosticAccumulator&                  diagnostics) {
    const auto validate = [&](std::string_view resource, std::uint64_t minimum) {
        const auto found = std::find_if(
            parsed.budgets.begin(), parsed.budgets.end(), [&](const BudgetRequirement& budget) {
                return budget.resource == resource;
            });
        if (found == parsed.budgets.end()) return;
        if (found->maximum >= minimum) return;
        const auto pointer = parsed.budget_pointers.find(std::string(resource));
        diagnostics.add(
            CompilePhase::Normalize, "P_BUDGET_STATIC", DiagnosticSeverity::Error,
            pointer == parsed.budget_pointers.end()
                ? std::string("/declared_budget_requirements")
                : pointer->second + "/maximum",
            "Program declared budget cannot cover its finite static operation tree",
            json{{"resource", resource},
                 {"required_maximum", minimum},
                 {"declared_minimum", found->minimum},
                 {"declared_maximum", found->maximum}});
    };
    validate("max_program_operations", required.max_program_operations);
    validate("max_concurrency", required.max_concurrency);
    validate("max_core_steps", required.max_core_steps);
    validate("max_dynamic_compiles", required.max_dynamic_compiles);
    validate("max_child_depth", required.max_child_depth);
    validate("max_total_children", required.max_total_children);
}

ParsedProgram parse_program(const ProgramSource&   source,
                            const json&            document,
                            DiagnosticAccumulator& diagnostics,
                            bool                   has_javascript_control,
                            std::uint32_t          max_supported_child_depth) {
    ParsedProgram result;
    if (!document.is_object()) {
        add_type(diagnostics, "", "object", document);
        return result;
    }
    add_unknown_fields(diagnostics, document, "",
                       {"program_schema_version", "input_contract", "output_contract", "root",
                        "declared_budget_requirements"});
    validate_program_version(source, document, result, diagnostics);
    validate_contract(document, "input_contract", result.input_contract, diagnostics);
    validate_contract(document, "output_contract", result.output_contract, diagnostics);
    validate_root(document, result, diagnostics);
    validate_budgets(document, result, diagnostics, has_javascript_control,
                     max_supported_child_depth);
    return result;
}

json with_core_code(const json& witness, std::string_view core_code) {
    if (witness.is_object()) {
        json result         = detail::owned_json_copy(witness);
        result["core_code"] = std::string(core_code);
        return result;
    }
    return json{{"core_code", std::string(core_code)}, {"core_witness", witness}};
}

// In a JavaScript string "\b" is U+0008 and "\d" is "d", so a regular
// expression written as a plain string reaches its config silently changed.
// Tab, newline and carriage return are ordinary text; other C0 characters warn.
void add_control_character_warnings(const json&            value,
                                    const std::string&     pointer,
                                    DiagnosticAccumulator& diagnostics,
                                    std::size_t            depth = 0) {
    if (value.is_object()) {
        check_walk_depth(depth, "Program config string check");
        for (const auto& [key, child] : value.items())
            add_control_character_warnings(child, child_pointer(pointer, key), diagnostics,
                                           depth + 1);
        return;
    }
    if (value.is_array()) {
        check_walk_depth(depth, "Program config string check");
        std::size_t index = 0;
        for (const auto& child : value)
            add_control_character_warnings(child, pointer + "/" + std::to_string(index++),
                                           diagnostics, depth + 1);
        return;
    }
    if (!value.is_string()) return;
    std::vector<std::string> found;
    for (const unsigned char character : value.get<std::string>()) {
        if (character >= 0x20 || character == '\t' || character == '\n' || character == '\r')
            continue;
        char code[8];
        std::snprintf(code, sizeof(code), "U+%04X", static_cast<unsigned>(character));
        if (std::find(found.begin(), found.end(), code) == found.end()) found.emplace_back(code);
    }
    if (found.empty()) return;
    json characters = json::array();
    for (auto& code : found) characters.push_back(std::move(code));
    diagnostics.add_unsealed_warning(
        CompilePhase::Source, "P_JS_CONTROL_CHARACTER", pointer,
        "JavaScript config string contains a control character; write regular expressions as "
        "/.../.source or String.raw`...`",
        json{{"control_characters", std::move(characters)}});
}

std::string witness_string(const json& witness, std::string_view key) {
    const std::string owned(key);
    if (!witness.is_object() || !witness.contains(owned) || !witness[owned].is_string()) return {};
    return witness[owned].get<std::string>();
}

void add_core_parse_diagnostics(const graph::ParseReport& report,
                                const HelpContext&        context,
                                DiagnosticAccumulator&    diagnostics) {
    for (const auto& core : report.diagnostics) {
        auto       message = core.message;
        const auto tokens  = pointer_tokens(core.json_pointer);
        const auto field   = witness_string(core.witness, "field");
        if (core.code == "GC_UNKNOWN_FIELD" && context.javascript && !field.empty() && !tokens.empty()) {
            const std::vector<std::string> parent(tokens.begin(), tokens.end() - 1);
            message = builder_call(parent) + " has an unknown field '" + field + "'";
            if (parent.size() == 1 && parent[0] == "retry_policy" &&
                (field == "on_failure" || field == "on_exhausted"))
                message += "; route a node's failures with graph.retryPolicy(node, {on_failure: ...})";
        }
        auto& pending = diagnostics.add(CompilePhase::CoreParse, "P_CORE_" + core.code,
                                        DiagnosticSeverity::Error, core_pointer(core.json_pointer),
                                        std::move(message), with_core_code(core.witness, core.code));
        if (core.code == "GC_UNKNOWN_FIELD" && !field.empty() && !tokens.empty()) {
            const std::vector<std::string> parent(tokens.begin(), tokens.end() - 1);
            add_rename_help(pending.help, core_pointer(pointer_of(parent, parent.size())), field,
                            known_core_keys(parent, context.definition));
        } else if (core.code == "GC_REGISTRY_MISS") {
            const auto kind = registry_kind(witness_string(core.witness, "kind"));
            const auto name = witness_string(core.witness, "name");
            if (kind && !name.empty())
                add_registry_help(pending, context, *kind, name, core_pointer(core.json_pointer));
        } else if (core.code == "GC_NO_ENTRY") {
            const bool has_edges = context.definition.is_object() &&
                                   context.definition.contains("edges") &&
                                   context.definition["edges"].is_array();
            const json edge{{"from", "__start__"}, {"to", "<node>"}};
            pending.help.suggestions.push_back(
                {context.javascript ? "Add graph.entry(<node>) for the node that runs first"
                                    : "Add an edge from __start__ to the node that runs first",
                 {has_edges ? SuggestionEdit{"add", "/root/definition/edges/-", "", edge}
                            : SuggestionEdit{"add", "/root/definition/edges", "", json::array({edge})}},
                 SuggestionApplicability::Placeholder});
        }
    }
}

void add_roundtrip_diagnostics(const graph::RoundTripReport& report,
                               DiagnosticAccumulator&        diagnostics) {
    for (const auto& core : report.diagnostics) {
        diagnostics.add(CompilePhase::Seal, "P_CORE_ROUNDTRIP", DiagnosticSeverity::Error,
                        core_pointer(core.json_pointer), core.message,
                        with_core_code(core.witness, core.code));
    }
}

// The Core validator words its hints for the JSON definition. A JavaScript
// author writes the builder call instead; only returned copies are reworded,
// sealed text never changes (#370).
std::string authored_message(const graph::Diagnostic& core, bool javascript) {
    static constexpr std::string_view json_barrier = "\"barrier\": {\"wait_for\": [...]}";
    auto message = core.message;
    if (!javascript || core.code != "E9") return message;
    const auto found = message.find(json_barrier);
    if (found == std::string::npos || !core.witness.is_object() ||
        !core.witness.contains("node") || !core.witness["node"].is_string())
        return message;
    message.replace(found, json_barrier.size(),
                    "graph.barrier(" + core.witness["node"].dump() + ", [...])");
    return message;
}

// The node names of printed wait_for entries: names and {"any_of": [...]} slots.
std::vector<std::string> wait_for_names(const json& entries) {
    std::vector<std::string> names;
    if (!entries.is_array()) return names;
    for (const auto& entry : entries) {
        if (entry.is_string()) {
            names.push_back(entry.get<std::string>());
        } else if (entry.is_object() && entry.contains("any_of") && entry["any_of"].is_array()) {
            for (const auto& name : entry["any_of"])
                if (name.is_string()) names.push_back(name.get<std::string>());
        }
    }
    return names;
}

// X3 help for a soundness finding (returned copies only): where its witness
// trace chose routes, the joins and nodes it names, and the fixes the witness
// supports.
void add_soundness_help(PendingDiagnostic&           pending,
                        const graph::Diagnostic&     core,
                        const HelpContext&           context,
                        const DiagnosticAccumulator& diagnostics) {
    const auto& witness = core.witness;
    if (!witness.is_object()) return;
    const auto locate = [&](const std::string& core_pointer_text) {
        return diagnostics.help_coordinate(authored_core_pointer(context.definition, core_pointer_text));
    };
    const auto node_at = [&](const std::string& node) {
        return diagnostics.help_coordinate("/root/definition/nodes/" + escape_pointer_segment(node));
    };
    if (witness.contains("choices") && witness["choices"].is_array()) {
        for (const auto& choice : witness["choices"]) {
            const auto node  = witness_string(choice, "node");
            const auto route = witness_string(choice, "route");
            const auto at    = witness_string(choice, "pointer");
            if (node.empty() || at.empty()) continue;
            const auto what = route == "on_failure"    ? std::string("its failure edge")
                              : route == "visit_limit" ? std::string("its failure edge at the visit limit")
                                                       : "route '" + route + "'";
            pending.help.related.push_back({"'" + node + "' takes " + what + " here", locate(at)});
        }
    }
    if (core.code == "S1" && witness.contains("stalls_at")) {
        for (const auto& join : witness["stalls_at"]) {
            const auto name = join.get<std::string>();
            pending.help.related.push_back(
                {"'" + name + "' never fires after this point",
                 diagnostics.help_coordinate("/root/definition/nodes/" + escape_pointer_segment(name) +
                                             "/barrier")});
        }
    } else if (core.code == "S2" && witness.contains("suggested_wait_for")) {
        const auto barrier    = witness_string(witness, "barrier");
        const auto substitute = witness_string(witness, "substitute");
        const json suggested  = witness["suggested_wait_for"];
        pending.help.suggestions.push_back(
            {"Let '" + substitute + "' fill the missing slot: " +
                 (context.javascript ? "graph.barrier(" + json(barrier).dump() + ", " + suggested.dump() + ")"
                                     : "\"wait_for\": " + suggested.dump()),
             {{"replace",
               "/root/definition/nodes/" + escape_pointer_segment(barrier) + "/barrier/wait_for", "",
               suggested}},
             SuggestionApplicability::Maybe});
    } else if (core.code == "S3" && witness.contains("slots_never_filled")) {
        const auto barrier = witness_string(witness, "barrier");
        for (const auto& name : wait_for_names(witness["slots_never_filled"]))
            pending.help.related.push_back({"'" + name + "' never signals '" + barrier + "'", node_at(name)});
    } else if (core.code == "S4") {
        if (witness.contains("nodes") && witness["nodes"].is_array()) {
            for (const auto& name : witness["nodes"])
                pending.help.related.push_back({"'" + name.get<std::string>() + "' runs in the loop",
                                                node_at(name.get<std::string>())});
        }
        // A conditional node in the loop can route out of it.
        if (witness.contains("cycle") && witness["cycle"].is_array()) {
            for (const auto& choice : witness.contains("choices") ? witness["choices"] : json::array()) {
                const auto node  = witness_string(choice, "node");
                const auto route = witness_string(choice, "route");
                const auto at    = witness_string(choice, "pointer");
                if (route == "on_failure" || route == "visit_limit" ||
                    at.rfind("/conditional_edges/", 0) != 0)
                    continue;
                bool in_cycle = false;
                for (const auto& step : witness["cycle"])
                    in_cycle = in_cycle || (step["routes"].contains(node));
                if (!in_cycle) continue;
                pending.help.suggestions.push_back(
                    {"Give '" + node + "' a route that leaves the loop, for example to __end__",
                     {{"add", authored_core_pointer(context.definition, at + "/routes/<label>"), "",
                       json("__end__")}},
                     SuggestionApplicability::Placeholder});
                break;
            }
        }
    } else if (core.code == "S5") {
        const auto channel = witness_string(witness, "channel");
        if (witness.contains("writers") && witness["writers"].is_array()) {
            for (const auto& name : witness["writers"])
                pending.help.related.push_back(
                    {"'" + name.get<std::string>() + "' writes '" + channel + "'", node_at(name.get<std::string>())});
        }
        if (!channel.empty())
            pending.help.suggestions.push_back(
                {context.javascript ? "Give the channel an append reducer: graph.channel(" + json(channel).dump() +
                                          ", {reducer: \"append\"})"
                                    : "Give channel " + json(channel).dump() + " the \"append\" reducer",
                 {{"add", "/root/definition/channels/" + escape_pointer_segment(channel) + "/reducer", "",
                   json("append")}},
                 SuggestionApplicability::Maybe});
    }
}

// Help for a Core validator finding (returned copies only).
void add_validation_help(PendingDiagnostic&      pending,
                         const graph::Diagnostic& core,
                         const std::string&       pointer,
                         const HelpContext&       context,
                         const DiagnosticAccumulator& diagnostics) {
    const auto& witness = core.witness;
    if (core.code == "E3") {
        const auto unknown = witness_string(witness, "unknown");
        if (unknown.empty()) return;
        pending.cascade_key     = "node:" + unknown;
        pending.cascade_label   = "also references '" + unknown + "'";
        pending.help.candidates = diagnostic_name_candidates(unknown, context.nodes);
        if (pending.help.candidates.empty()) return;
        const auto&          best = pending.help.candidates.front();
        DiagnosticSuggestion rename{"Replace '" + unknown + "' with '" + best + "'", {},
                                    SuggestionApplicability::Maybe};
        for (auto& path : reference_paths(context.definition, unknown))
            rename.edits.push_back({"replace", std::move(path), "", json(best)});
        if (!rename.edits.empty()) pending.help.suggestions.push_back(std::move(rename));
    } else if (core.code == "E4") {
        const auto channel = witness_string(witness, "channel");
        if (channel.empty()) return;
        pending.cascade_key     = "channel:" + channel;
        pending.cascade_label   = "also uses '" + channel + "'";
        pending.help.candidates = diagnostic_name_candidates(channel, context.channels);
    } else if (core.code == "E8") {
        const auto member  = witness_string(witness, "waits_for");
        const auto barrier = witness_string(witness, "barrier");
        if (member.empty() && witness.is_object() && witness.contains("slot")) {
            for (const auto& alternative : witness["slot"]) {
                const auto name = alternative.get<std::string>();
                pending.help.related.push_back(
                    {"'" + name + "' has no edge or route into '" + barrier + "'",
                     diagnostics.help_coordinate("/root/definition/nodes/" +
                                                 escape_pointer_segment(name))});
            }
            return;
        }
        if (member.empty()) return;
        pending.help.related.push_back(
            {"'" + member + "' has no edge or route into '" + barrier + "'",
             diagnostics.help_coordinate("/root/definition/nodes/" + escape_pointer_segment(member))});
    } else if (core.code == "E9") {
        const auto node = witness_string(witness, "node");
        if (node.empty() || !witness.contains("sources")) return;
        const json sources = witness["sources"];
        std::string listed;
        for (const auto& source : sources) listed += (listed.empty() ? "" : ", ") + source.dump();
        pending.help.suggestions.push_back(
            {context.javascript
                 ? "Join the sources with graph.barrier(" + json(node).dump() + ", [" + listed +
                       "]) if both run"
                 : "Join the sources with \"barrier\": {\"wait_for\": [" + listed + "]} on " +
                       json(node).dump() + " if both run",
             {{"add", "/root/definition/nodes/" + escape_pointer_segment(node) + "/barrier", "",
               json{{"wait_for", sources}}}},
             SuggestionApplicability::Maybe});
    } else if (core.code == "E10") {
        if (witness.is_object() && witness.contains("uncovered") && witness["uncovered"].is_array()) {
            for (const auto& label : witness["uncovered"]) {
                const auto name = label.get<std::string>();
                pending.help.suggestions.push_back(
                    {"Route label '" + name + "' to a node or __end__",
                     {{"add", pointer + "/routes/" + escape_pointer_segment(name), "", json("<node>")}},
                     SuggestionApplicability::Placeholder});
            }
        }
        if (witness.is_object() && witness.contains("dead_keys") && witness["dead_keys"].is_array()) {
            for (const auto& key : witness["dead_keys"]) {
                const auto name = key.get<std::string>();
                pending.help.suggestions.push_back(
                    {"Remove route '" + name + "', which the condition never returns",
                     {{"remove", pointer + "/routes/" + escape_pointer_segment(name), "", nullptr}},
                     SuggestionApplicability::Maybe});
            }
        }
    } else if (core.code == "E15") {
        if (!witness.is_object() || !witness.contains("suggested_wait_for")) return;
        const auto barrier    = witness_string(witness, "barrier");
        const auto member     = witness_string(witness, "member");
        const auto substitute = witness_string(witness, "substitute");
        const json suggested  = witness["suggested_wait_for"];
        pending.help.suggestions.push_back(
            {"Let '" + substitute + "' stand in for '" + member + "': " +
                 (context.javascript ? "graph.barrier(" + json(barrier).dump() + ", " +
                                           suggested.dump() + ")"
                                     : "\"wait_for\": " + suggested.dump()),
             {{"replace",
               "/root/definition/nodes/" + escape_pointer_segment(barrier) + "/barrier/wait_for", "",
               suggested}},
             SuggestionApplicability::Maybe});
    } else if (core.code == "E13") {
        pending.help.suggestions.push_back(
            {"Remove the edge, or add its target as a route of the conditional edge",
             {{"remove", pointer, "", nullptr}},
             SuggestionApplicability::Maybe});
    } else if (core.code.size() == 2 && core.code[0] == 'S') {
        add_soundness_help(pending, core, context, diagnostics);
    } else if (core.code == "SOUNDNESS" && witness.is_object() && witness.contains("not_analyzable")) {
        for (const auto& entry : witness["not_analyzable"]) {
            const auto node = witness_string(entry, "node");
            pending.help.related.push_back(
                {"the node type of '" + node + "' declares Command.goto or Send",
                 diagnostics.help_coordinate("/root/definition/nodes/" + escape_pointer_segment(node))});
        }
    }
}

// A definition that uses any Program API v2 key seals no validator warnings:
// it has no earlier bundle id to keep, and the original rules do not know the
// new keys (#365 sealing rule (b)).
bool uses_v2_keys(const graph::TopologySpec& topology) {
    return !topology.metadata.is_null() || !topology.join_specs.empty() ||
           !topology.node_retry_policies.empty() || !topology.failure_edges.empty() ||
           !topology.failure_exits.empty();
}

// Errors and returned warnings follow the current rules. Sealed warnings come
// from the original rules, so a newer compiler never changes a bundle id.
void add_validation_diagnostics(const graph::ValidationReport& current,
                                const graph::ValidationReport& original,
                                bool                           seal_original_warnings,
                                const HelpContext&             context,
                                DiagnosticAccumulator&         diagnostics) {
    const auto& core_definition = context.definition;
    const bool  javascript      = context.javascript;
    for (const auto& core : current.diagnostics) {
        auto pointer = authored_core_pointer(core_definition, core.json_pointer);
        if (core.severity == "warning") {
            auto& pending = diagnostics.add_unsealed_warning(
                CompilePhase::CoreValidate, "P_CORE_" + core.code, pointer,
                authored_message(core, javascript), with_core_code(core.witness, core.code));
            add_validation_help(pending, core, pointer, context, diagnostics);
        } else if (core.severity == "note") {
            // The soundness summary (X3): returned only, like every current-rule note.
            auto& pending = diagnostics.add(CompilePhase::CoreValidate, "P_CORE_" + core.code,
                                            DiagnosticSeverity::Note, pointer, core.message,
                                            with_core_code(core.witness, core.code));
            pending.sealed = false;
            add_validation_help(pending, core, pointer, context, diagnostics);
        } else {
            auto& pending = diagnostics.add(CompilePhase::CoreValidate, "P_CORE_" + core.code,
                                            DiagnosticSeverity::Error, pointer, core.message,
                                            with_core_code(core.witness, core.code));
            add_validation_help(pending, core, pointer, context, diagnostics);
        }
    }
    for (const auto& core : original.diagnostics) {
        if (!seal_original_warnings || core.severity != "warning") continue;
        diagnostics.add_sealed_warning(CompilePhase::CoreValidate, "P_CORE_" + core.code,
                                       authored_core_pointer(core_definition, core.json_pointer),
                                       core.message, with_core_code(core.witness, core.code));
    }
}

struct DirectReference {
    ExecutableKind kind;
    std::string    name;
    std::string    pointer;
};

std::vector<DirectReference> direct_references(const graph::TopologySpec& topology,
                                               const json&                core_definition) {
    std::vector<DirectReference> references;
    for (const auto& [name, definition] : topology.node_defs) {
        references.push_back({ExecutableKind::Node, definition.at("type").get<std::string>(),
                              "/root/definition/nodes/" + escape_pointer_segment(name) + "/type"});
    }
    for (const auto& channel : topology.channel_defs) {
        references.push_back(
            {ExecutableKind::Reducer, channel.reducer_name,
             "/root/definition/channels/" + escape_pointer_segment(channel.name) + "/reducer"});
    }
    for (std::size_t index = 0; index < topology.conditional_edges.size(); ++index) {
        references.push_back(
            {ExecutableKind::Condition, topology.conditional_edges[index].condition,
             core_pointer(authored_conditional_pointer(core_definition, index) + "/condition")});
    }
    std::sort(references.begin(), references.end(), [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.kind, lhs.name, lhs.pointer) <
               std::tie(rhs.kind, rhs.name, rhs.pointer);
    });
    return references;
}

struct ClosureResult {
    std::vector<ExecutableIdentity> identities;
    CapabilityEffectClosure         closure;
    ExecutionGuarantee              execution_guarantee = ExecutionGuarantee::Strict;
};

ClosureResult resolve_closure(const RegistrySnapshot&    registry,
                              const graph::TopologySpec& topology,
                              const json&                core_definition,
                              DiagnosticAccumulator&     diagnostics) {
    struct Work {
        ExecutableIdentity                expected;
        std::string                       pointer;
        std::optional<ExecutableIdentity> required_by;
    };
    std::vector<Work> work;
    for (const auto& reference : direct_references(topology, core_definition)) {
        try {
            const auto& manifest = detail::RegistrySnapshotAccess::require_manifest(
                registry, reference.kind, reference.name);
            work.push_back({manifest.identity, reference.pointer, std::nullopt});
        } catch (const std::out_of_range&) {
            auto& pending = diagnostics.add(
                CompilePhase::Resolve, "P_REGISTRY_MISSING", DiagnosticSeverity::Error,
                reference.pointer,
                "Referenced executable is absent from the local RegistrySnapshot",
                json{{"kind", std::string(to_string(reference.kind))}, {"name", reference.name}});
            add_registry_help(pending, help_context(registry, core_definition, false),
                              reference.kind, reference.name, reference.pointer);
        }
    }
    for (const auto& [node_name, definition] : topology.node_defs) {
        const auto type    = definition.at("type").get<std::string>();
        const auto pointer = "/root/definition/nodes/" + escape_pointer_segment(node_name);
        const ExecutableManifest* node_manifest = nullptr;
        try {
            node_manifest = &detail::RegistrySnapshotAccess::require_manifest(
                registry, ExecutableKind::Node, type);
        } catch (const std::out_of_range&) {
            continue;
        }

        std::vector<ExecutableIdentity> requirements;
        try {
            requirements = detail::RegistrySnapshotAccess::resolve_node_requirements(registry, type,
                                                                                     definition);
        } catch (const std::exception& error) {
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_RESOLVER",
                            DiagnosticSeverity::Error, pointer,
                            "Node executable requirement resolution failed",
                            json{{"node_type", type}, {"exception", error.what()}});
            continue;
        } catch (...) {
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_RESOLVER",
                            DiagnosticSeverity::Error, pointer,
                            "Node executable requirement resolution failed",
                            json{{"node_type", type}, {"exception", "non-standard exception"}});
            continue;
        }
        std::sort(requirements.begin(), requirements.end(), identity_less);
        requirements.erase(std::unique(requirements.begin(), requirements.end()),
                           requirements.end());
        for (const auto& requirement : requirements) {
            if (requirement.kind != ExecutableKind::Provider &&
                requirement.kind != ExecutableKind::Tool &&
                requirement.kind != ExecutableKind::Imported) {
                diagnostics.add(
                    CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_KIND", DiagnosticSeverity::Error,
                    pointer, "Node config resolver returned an unsupported executable kind",
                    json{{"node_type", type}, {"requirement", identity_json(requirement)}});
                continue;
            }
            work.push_back({requirement, pointer, node_manifest->identity});
        }
    }
    for (std::size_t index = 0; index < topology.conditional_edges.size(); ++index) {
        const auto& edge = topology.conditional_edges[index];
        if (!edge.config.has_value()) continue;
        const auto pointer =
            core_pointer(authored_conditional_pointer(core_definition, index) + "/config");
        const ExecutableManifest* cond_manifest = nullptr;
        try {
            cond_manifest = &detail::RegistrySnapshotAccess::require_manifest(
                registry, ExecutableKind::Condition, edge.condition);
        } catch (const std::out_of_range&) {
            continue;
        }
        std::vector<ExecutableIdentity> requirements;
        try {
            requirements = detail::RegistrySnapshotAccess::resolve_condition_requirements(
                registry, edge.condition, *edge.config);
        } catch (const std::exception& error) {
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_RESOLVER",
                            DiagnosticSeverity::Error, pointer,
                            "Condition executable requirement resolution failed",
                            json{{"condition", edge.condition}, {"exception", error.what()}});
            continue;
        } catch (...) {
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_RESOLVER",
                            DiagnosticSeverity::Error, pointer,
                            "Condition executable requirement resolution failed",
                            json{{"condition", edge.condition},
                                 {"exception", "non-standard exception"}});
            continue;
        }
        std::sort(requirements.begin(), requirements.end(), identity_less);
        requirements.erase(std::unique(requirements.begin(), requirements.end()),
                           requirements.end());
        for (const auto& requirement : requirements) {
            if (requirement.kind != ExecutableKind::Provider &&
                requirement.kind != ExecutableKind::Tool &&
                requirement.kind != ExecutableKind::Imported) {
                diagnostics.add(
                    CompilePhase::Resolve, "P_REGISTRY_REQUIREMENT_KIND", DiagnosticSeverity::Error,
                    pointer, "Condition config resolver returned an unsupported executable kind",
                    json{{"condition", edge.condition},
                         {"requirement", identity_json(requirement)}});
                continue;
            }
            work.push_back({requirement, pointer, cond_manifest->identity});
        }
    }
    if (diagnostics.has_errors()) return {};
    std::map<std::pair<std::string, std::string>, ExecutableIdentity> visited;
    std::set<std::string>                                             capabilities;
    std::set<std::string>                                             effects;
    ExecutionGuarantee execution_guarantee = ExecutionGuarantee::Strict;
    for (std::size_t index = 0; index < work.size(); ++index) {
        const auto current = work[index];
        const auto key =
            std::pair{std::string(to_string(current.expected.kind)), current.expected.name};
        const auto previous = visited.find(key);
        if (previous != visited.end()) {
            if (previous->second != current.expected) {
                json witness{{"expected", identity_json(current.expected)},
                             {"resolved", identity_json(previous->second)}};
                if (current.required_by)
                    witness["required_by"] = identity_json(*current.required_by);
                diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_IDENTITY_MISMATCH",
                                DiagnosticSeverity::Error, current.pointer,
                                "Executable closure contains conflicting exact identities",
                                std::move(witness));
            }
            continue;
        }
        const ExecutableManifest* manifest = nullptr;
        try {
            manifest = &detail::RegistrySnapshotAccess::require_manifest(
                registry, current.expected.kind, current.expected.name);
        } catch (const std::out_of_range&) {
            json witness{{"expected", identity_json(current.expected)}};
            if (current.required_by) witness["required_by"] = identity_json(*current.required_by);
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_DEPENDENCY_MISSING",
                            DiagnosticSeverity::Error, current.pointer,
                            "Required executable dependency is absent from the RegistrySnapshot",
                            std::move(witness));
            continue;
        }
        if (manifest->identity != current.expected) {
            json witness{{"expected", identity_json(current.expected)},
                         {"resolved", identity_json(manifest->identity)}};
            if (current.required_by) witness["required_by"] = identity_json(*current.required_by);
            diagnostics.add(CompilePhase::Resolve, "P_REGISTRY_IDENTITY_MISMATCH",
                            DiagnosticSeverity::Error, current.pointer,
                            "Required executable dependency has a mismatched exact identity",
                            std::move(witness));
            continue;
        }
        visited.emplace(key, manifest->identity);
        capabilities.insert(manifest->required_capabilities.begin(),
                            manifest->required_capabilities.end());
        effects.insert(manifest->declared_effects.begin(), manifest->declared_effects.end());
        if (manifest->effect_mode == EffectMode::TrustedNative)
            capabilities.insert(std::string(TRUSTED_NATIVE_CAPABILITY));
        if (execution_guarantee_rank(manifest->execution_guarantee) <
            execution_guarantee_rank(execution_guarantee)) {
            execution_guarantee = manifest->execution_guarantee;
        }
        for (const auto& dependency : manifest->required_executables)
            work.push_back({dependency, "/root/definition", manifest->identity});
    }
    ClosureResult result;
    result.execution_guarantee = execution_guarantee;
    for (const auto& [key, identity] : visited) {
        (void)key;
        result.identities.push_back(identity);
    }
    std::sort(result.identities.begin(), result.identities.end(), identity_less);
    result.closure.capabilities.assign(capabilities.begin(), capabilities.end());
    result.closure.effects.assign(effects.begin(), effects.end());
    return result;
}

std::string import_merkle_root(const ProgramSource& source, DiagnosticAccumulator& diagnostics) {
    auto imports = source.imports();
    std::sort(imports.begin(), imports.end(), [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.source_id, lhs.content_identity) <
               std::tie(rhs.source_id, rhs.content_identity);
    });
    for (std::size_t index = 1; index < imports.size(); ++index) {
        if (imports[index - 1].source_id != imports[index].source_id) continue;
        diagnostics.add(CompilePhase::Normalize, "P_IMPORT_CONFLICT", DiagnosticSeverity::Error,
                        "/imports", "A Program import source_id must occur exactly once",
                        json{{"source_id", imports[index].source_id},
                             {"first_content_identity", imports[index - 1].content_identity},
                             {"second_content_identity", imports[index].content_identity}});
    }
    if (diagnostics.has_errors()) return {};
    if (imports.empty()) return detail::sha256_identity("program-import-empty/v1", "");
    std::vector<std::string> level;
    for (const auto& import_ref : imports) {
        const json leaf{{"source_id", import_ref.source_id},
                        {"content_identity", import_ref.content_identity}};
        level.push_back(
            detail::sha256_identity("program-import-leaf/v1", detail::canonical_json_bytes(leaf)));
    }
    while (level.size() > 1) {
        if (level.size() % 2 != 0) level.push_back(level.back());
        std::vector<std::string> next;
        for (std::size_t index = 0; index < level.size(); index += 2)
            next.push_back(
                detail::sha256_identity("program-import-node/v1", level[index] + level[index + 1]));
        level = std::move(next);
    }
    return level.front();
}

struct JavaScriptImportSite {
    std::string   specifier;
    std::size_t   byte_begin = 0;
    std::size_t   byte_end   = 0;
    std::uint32_t line       = 1;
    std::uint32_t column     = 1;
    bool          dynamic    = false;
};

bool javascript_identifier_start(unsigned char value) noexcept {
    return value == '_' || value == '$' || std::isalpha(value) != 0;
}

bool javascript_identifier_continue(unsigned char value) noexcept {
    return javascript_identifier_start(value) || std::isdigit(value) != 0;
}

void skip_javascript_space(std::string_view source, std::size_t& offset) {
    while (offset < source.size()) {
        if (std::isspace(static_cast<unsigned char>(source[offset])) != 0) {
            ++offset;
            continue;
        }
        if (offset + 1 < source.size() && source[offset] == '/' && source[offset + 1] == '/') {
            offset += 2;
            while (offset < source.size() && source[offset] != '\n') ++offset;
            continue;
        }
        if (offset + 1 < source.size() && source[offset] == '/' && source[offset + 1] == '*') {
            offset += 2;
            while (offset + 1 < source.size() &&
                   !(source[offset] == '*' && source[offset + 1] == '/'))
                ++offset;
            if (offset + 1 < source.size()) offset += 2;
            continue;
        }
        break;
    }
}

std::optional<std::pair<std::string, std::pair<std::size_t, std::size_t>>>
read_javascript_string(std::string_view source, std::size_t offset) {
    if (offset >= source.size() || (source[offset] != '\'' && source[offset] != '"'))
        return std::nullopt;
    const auto quote = source[offset++];
    const auto begin = offset - 1;
    std::string result;
    while (offset < source.size()) {
        const char value = source[offset++];
        if (value == quote) return std::make_pair(std::move(result), std::make_pair(begin, offset));
        if (value == '\\' && offset < source.size()) {
            // Import specifiers are intentionally restricted to simple
            // string literals. Escape sequences are decoded only for the
            // common one-byte forms needed by a module name.
            const char escaped = source[offset++];
            switch (escaped) {
                case 'n':
                    result.push_back('\n');
                    break;
                case 'r':
                    result.push_back('\r');
                    break;
                case 't':
                    result.push_back('\t');
                    break;
                default:
                    result.push_back(escaped);
                    break;
            }
            continue;
        }
        if (value == '\n' || value == '\r') return std::nullopt;
        result.push_back(value);
    }
    return std::nullopt;
}

std::vector<JavaScriptImportSite> javascript_import_sites(std::string_view source) {
    std::vector<JavaScriptImportSite> result;
    std::size_t                    offset = 0;
    while (offset < source.size()) {
        if (source[offset] == '/' && offset + 1 < source.size() && source[offset + 1] == '/') {
            skip_javascript_space(source, offset);
            continue;
        }
        if (source[offset] == '/' && offset + 1 < source.size() && source[offset + 1] == '*') {
            skip_javascript_space(source, offset);
            continue;
        }
        if (source[offset] == '\'' || source[offset] == '"' || source[offset] == '`') {
            const auto quote = source[offset++];
            while (offset < source.size()) {
                if (source[offset] == '\\') {
                    offset += std::min<std::size_t>(2, source.size() - offset);
                } else if (source[offset++] == quote) {
                    break;
                }
            }
            continue;
        }
        if (!javascript_identifier_start(static_cast<unsigned char>(source[offset]))) {
            ++offset;
            continue;
        }
        const auto word_begin = offset++;
        while (offset < source.size() &&
               javascript_identifier_continue(static_cast<unsigned char>(source[offset])))
            ++offset;
        const auto word = source.substr(word_begin, offset - word_begin);
        if (word != "import" && word != "export" && word != "require") continue;

        auto cursor = offset;
        skip_javascript_space(source, cursor);
        if (word == "require") {
            if (cursor >= source.size() || source[cursor] != '(') continue;
            ++cursor;
            skip_javascript_space(source, cursor);
            const auto parsed = read_javascript_string(source, cursor);
            if (!parsed) {
                result.push_back({{}, word_begin, cursor, 1, 1, true});
            } else {
                result.push_back({parsed->first, word_begin, parsed->second.second, 1, 1, true});
            }
            continue;
        }
        if (word == "import" && cursor < source.size() && source[cursor] == '(') {
            ++cursor;
            skip_javascript_space(source, cursor);
            const auto parsed = read_javascript_string(source, cursor);
            if (!parsed) {
                result.push_back({{}, word_begin, cursor, 1, 1, true});
            } else {
                result.push_back({parsed->first, word_begin, parsed->second.second, 1, 1, true});
            }
            continue;
        }

        // `import "x"`, `import {x} from "x"`, and `export ... from
        // "x"` all resolve through the same sealed allowlist. The bounded
        // scanner deliberately does not try to implement JavaScript syntax;
        // QuickJS remains authoritative for malformed source.
        const auto direct = read_javascript_string(source, cursor);
        if (direct) {
            result.push_back({direct->first, word_begin, direct->second.second, 1, 1, false});
            continue;
        }
        const auto statement_end = source.find(';', cursor);
        const auto end = statement_end == std::string_view::npos ? source.size() : statement_end;
        auto       from = source.find("from", cursor);
        if (from == std::string_view::npos || from >= end) continue;
        if (from > cursor && javascript_identifier_continue(static_cast<unsigned char>(source[from - 1])))
            continue;
        auto after_from = from + 4;
        if (after_from < source.size() &&
            javascript_identifier_continue(static_cast<unsigned char>(source[after_from])))
            continue;
        skip_javascript_space(source, after_from);
        const auto parsed = read_javascript_string(source, after_from);
        if (parsed)
            result.push_back({parsed->first, word_begin, parsed->second.second, 1, 1, false});
    }
    auto line_column = [&](std::size_t byte) {
        std::uint32_t line = 1;
        std::uint32_t col  = 1;
        for (std::size_t index = 0; index < byte && index < source.size(); ++index) {
            if (source[index] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return std::pair{line, col};
    };
    for (auto& site : result) {
        const auto [line, column] = line_column(site.byte_begin);
        site.line                 = line;
        site.column               = column;
    }
    return result;
}

SourceSpan javascript_span(std::string_view source, std::size_t begin, std::size_t end) {
    const auto line_column = [&](std::size_t byte) {
        std::uint32_t line = 1;
        std::uint32_t col  = 1;
        for (std::size_t index = 0; index < byte && index < source.size(); ++index) {
            if (source[index] == '\n') {
                ++line;
                col = 1;
            } else {
                ++col;
            }
        }
        return std::pair{line, col};
    };
    const auto [line_begin, column_begin] = line_column(begin);
    const auto [line_end, column_end]     = line_column(std::min(end, source.size()));
    return SourceSpan{begin, std::min(end, source.size()), line_begin, column_begin, line_end,
                      column_end};
}

void validate_sealed_javascript_imports(const ProgramSource&    source,
                                        const ModuleResolution* resolution,
                                        DiagnosticAccumulator&  diagnostics) {
    if (source.kind() != SourceKind::JavaScript) return;

    const auto document       = source.document();
    const auto script         = document.at("source").get<std::string>();
    const auto root_sites     = javascript_import_sites(script);
    const auto& sealed        = source.sealed_modules();
    const bool needs_closure  = !root_sites.empty() || !sealed.empty() || !source.imports().empty();
    if (!needs_closure) return;

    auto add = [&](std::string code,
                   std::string message,
                   json        witness,
                   std::optional<SourceSpan> span = std::nullopt) {
        diagnostics.add(CompilePhase::Resolve, std::move(code), DiagnosticSeverity::Error,
                        "/imports", std::move(message), std::move(witness), std::move(span));
    };
    auto add_dynamic = [&](const JavaScriptImportSite& site, std::string_view origin) {
        add("P_IMPORT_DYNAMIC", "Dynamic JavaScript module loading is forbidden",
            json{{"specifier", site.specifier}, {"origin", origin}},
            javascript_span(origin == source.source_id() ? script : std::string_view{},
                            site.byte_begin, site.byte_end));
    };

    if (!resolution) {
        for (const auto& site : root_sites) {
            if (site.dynamic) {
                add_dynamic(site, source.source_id());
            } else {
                add("P_IMPORT_UNRESOLVED",
                    "Executable JavaScript import is unavailable without a verified "
                    "receipt-bound module closure",
                    json{{"specifier", site.specifier},
                         {"receipt_bound_source_available", false}},
                    javascript_span(script, site.byte_begin, site.byte_end));
            }
        }
        if (root_sites.empty()) {
            add("P_IMPORT_UNRESOLVED",
                "Executable JavaScript imports require a verified receipt-bound module closure",
                json{{"import_count", source.imports().size()},
                     {"sealed_module_count", sealed.size()},
                     {"receipt_bound_source_available", false}});
        }
        return;
    }

    std::map<std::string, const SealedJavaScriptModule*, std::less<>> sealed_by_source;
    std::vector<ImportRef> sealed_imports;
    sealed_imports.reserve(sealed.size());
    for (const auto& module : sealed) {
        if (!sealed_by_source.emplace(module.source_id, &module).second) {
            add("P_IMPORT_UNRESOLVED", "JavaScript sealed module closure contains a duplicate source",
                json{{"source_id", module.source_id}});
        }
        sealed_imports.push_back({module.source_id, module.content_identity});

        const auto resolved = std::find_if(
            resolution->modules.begin(), resolution->modules.end(), [&](const auto& candidate) {
                return candidate.coordinate().qualified_name() == module.source_id &&
                       candidate.id() == module.content_identity;
            });
        if (resolved == resolution->modules.end()) {
            add("P_IMPORT_UNRESOLVED",
                "JavaScript sealed module is absent from the verified module closure",
                json{{"source_id", module.source_id},
                     {"content_identity", module.content_identity}});
        } else if (!resolved->pure_javascript_source().has_value() ||
                   *resolved->pure_javascript_source() != module.source_text) {
            add("P_IMPORT_UNRESOLVED",
                "JavaScript sealed module bytes do not match the verified pure module",
                json{{"source_id", module.source_id},
                     {"content_identity", module.content_identity},
                     {"has_pure_javascript_source",
                      resolved->pure_javascript_source().has_value()}});
        }
    }
    auto import_less = [](const ImportRef& lhs, const ImportRef& rhs) {
        return std::tie(lhs.source_id, lhs.content_identity) <
               std::tie(rhs.source_id, rhs.content_identity);
    };
    auto source_imports = source.imports();
    std::sort(source_imports.begin(), source_imports.end(), import_less);
    std::sort(sealed_imports.begin(), sealed_imports.end(), import_less);
    if (source_imports != sealed_imports) {
        add("P_IMPORT_UNRESOLVED",
            "JavaScript source imports must exactly match its sealed module closure",
            json{{"source_import_count", source_imports.size()},
                 {"sealed_module_count", sealed_imports.size()}});
    }

    std::set<std::string, std::less<>> reachable;
    std::function<void(std::string_view, std::string_view)> validate_script;
    validate_script = [&](std::string_view current_source, std::string_view origin) {
        for (const auto& site : javascript_import_sites(current_source)) {
            const auto span = javascript_span(current_source, site.byte_begin, site.byte_end);
            if (site.dynamic) {
                add("P_IMPORT_DYNAMIC", "Dynamic JavaScript module loading is forbidden",
                    json{{"specifier", site.specifier}, {"origin", origin}}, span);
                continue;
            }
            const auto found = sealed_by_source.find(site.specifier);
            if (found == sealed_by_source.end()) {
                add("P_IMPORT_UNRESOLVED",
                    "JavaScript import is not bound to an exact sealed module receipt",
                    json{{"specifier", site.specifier},
                         {"origin", origin},
                         {"receipt_bound_source_available", false}},
                    span);
                continue;
            }
            if (reachable.insert(found->first).second) {
                validate_script(found->second->source_text, found->first);
            }
        }
    };
    validate_script(script, source.source_id());
    for (const auto& module : sealed) {
        if (!reachable.contains(module.source_id)) {
            add("P_IMPORT_UNRESOLVED",
                "JavaScript sealed module closure contains an unreachable source",
                json{{"source_id", module.source_id}});
        }
    }
}

std::vector<SourceMapEntry> generated_source_map(const ProgramSource&   source,
                                                 DiagnosticAccumulator& diagnostics) {
    auto                  result = source.source_map();
    std::set<std::string> seen;
    for (const auto& entry : result) {
        if (!seen.insert(entry.generated_pointer).second) {
            diagnostics.add(CompilePhase::Schema, "P_SCHEMA_TYPE", DiagnosticSeverity::Error,
                            entry.generated_pointer,
                            "Source map contains a duplicate generated pointer",
                            json{{"generated_pointer", entry.generated_pointer}});
        }
    }
    for (const auto pointer : {"/root", "/root/definition", "/operations/0"}) {
        if (seen.contains(pointer)) continue;
        const auto authored_pointer =
            source.kind() == SourceKind::JavaScript ? std::string{} : std::string(pointer);
        result.push_back({pointer, {source.source_id(), authored_pointer, std::nullopt}});
        seen.insert(pointer);
    }
    return result;
}

json contract_json(const ContractRecord& contract) {
    return json{{"schema_version", contract.schema_version}, {"schema", contract.schema}};
}

std::string canonical_program_hash(const ParsedProgram&              parsed,
                                   const OrchestrationPlanRecord&    plan,
                                   const SealedCoreDefinition&       definition,
                                   const std::optional<std::string>& control_source_hash) {
    json budgets = json::array();
    for (const auto& budget : parsed.budgets)
        budgets.push_back(json{{"resource", budget.resource},
                               {"minimum", budget.minimum},
                               {"maximum", budget.maximum}});
    const json semantic{
        {"program_schema_version", parsed.schema_version},
        {"input_contract", contract_json(parsed.input_contract)},
        {"output_contract", contract_json(parsed.output_contract)},
        {"orchestration_plan", json{{"schema_version", plan.schema_version}, {"plan", plan.plan}}},
        {"sealed_core_definitions",
         json::array({json{{"name", definition.name},
                           {"definition_hash", definition.definition_hash},
                           {"definition", definition.definition}}})},
        {"declared_budget_requirements", std::move(budgets)}};
    if (control_source_hash) semantic["control_source_hash"] = *control_source_hash;
    return detail::sha256_identity("canonical-program/v1", detail::canonical_json_bytes(semantic));
}

}  // namespace

ProgramCompileError::ProgramCompileError(std::vector<Diagnostic> diagnostics)
    : std::runtime_error("Program compilation failed with " + std::to_string(diagnostics.size()) +
                         " diagnostic(s)"),
      diagnostics_(std::move(diagnostics)) {}

const std::vector<Diagnostic>& ProgramCompileError::diagnostics() const noexcept {
    return diagnostics_;
}

struct ProgramCompiler::Impl {
    RegistrySnapshot      registry;
    ProgramCompilerConfig config;

    JavaScriptRuntimeIdentity configured_javascript_runtime() const {
        return {config.quickjs_release,
                config.quickjs_archive_digest,
                config.quickjs_build_options,
                config.javascript_profile,
                config.javascript_profile_version,
                config.ng_api_version};
    }

    ProgramBundle compile(const ProgramSource&            source,
                           const ModuleResolution*         verified_resolution = nullptr,
                           const std::optional<ProgramBudgetBounds>& javascript_budget_bounds =
                               std::nullopt,
                           const ContractRecord*           input_contract      = nullptr,
                           const ContractRecord*           output_contract     = nullptr) const {
        DiagnosticAccumulator diagnostics(source);
        const auto max_supported_child_depth =
            validate_max_supported_child_depth(config.max_supported_child_depth);
        if (source.kind() == SourceKind::CanonicalJson) {
            diagnostics.add(
                CompilePhase::Source, "P_MIGRATION_PROGRAM_JSON", DiagnosticSeverity::Error, "",
                "Legacy Program JSON operation-tree authoring is no longer supported",
                json{{"source_kind", std::string(to_string(source.kind()))},
                     {"replacement", "javascript_or_trusted_cpp"}});
            diagnostics.throw_error();
        }
        const bool has_host_contracts = input_contract != nullptr || output_contract != nullptr;
        if ((javascript_budget_bounds || has_host_contracts) &&
            source.kind() != SourceKind::JavaScript)
            throw std::invalid_argument(
                "Host-owned JavaScript budget and contracts require a JavaScript ProgramSource");
        if ((input_contract == nullptr) != (output_contract == nullptr))
            throw std::invalid_argument(
                "Host-owned JavaScript input and output contracts must be supplied together");
        if (javascript_budget_bounds &&
            !budget_not_greater_than(javascript_budget_bounds->minimum,
                                     javascript_budget_bounds->maximum)) {
            throw std::invalid_argument(
                "JavaScript Program host-owned budget minimum exceeds its maximum");
        }
        try {
            if (source.kind() == SourceKind::JavaScript &&
                source.javascript_runtime_identity() != configured_javascript_runtime()) {
                diagnostics.add(
                    CompilePhase::Source, "P_JS_RUNTIME_IDENTITY", DiagnosticSeverity::Error, "",
                    "JavaScript source runtime/profile identity does not match the configured compiler",
                    json{{"source", json{{"quickjs_release",
                                            source.javascript_runtime_identity().quickjs_release},
                                           {"quickjs_archive_digest",
                                            source.javascript_runtime_identity().quickjs_archive_digest},
                                           {"quickjs_build_options",
                                            source.javascript_runtime_identity().quickjs_build_options},
                                           {"javascript_profile",
                                            source.javascript_runtime_identity().profile},
                                           {"javascript_profile_version",
                                            source.javascript_runtime_identity().profile_version},
                                           {"ng_api_version",
                                            source.javascript_runtime_identity().ng_api_version}}},
                         {"compiler", json{{"quickjs_release", config.quickjs_release},
                                            {"quickjs_archive_digest", config.quickjs_archive_digest},
                                            {"quickjs_build_options", config.quickjs_build_options},
                                            {"javascript_profile", config.javascript_profile},
                                            {"javascript_profile_version",
                                             config.javascript_profile_version},
                                            {"ng_api_version", config.ng_api_version}}}});
                diagnostics.throw_error();
            }
            validate_sealed_javascript_imports(source, verified_resolution, diagnostics);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            json                         document;
            std::optional<ProgramSource> control_source;
            try {
                if (source.kind() == SourceKind::JavaScript) {
                    // A host-declared budget also bounds compile-time evaluation. The
                    // deadline only stops evaluation; it never changes a sealed document.
                    auto limits = config.javascript;
                    if (javascript_budget_bounds) {
                        limits.max_wall_time_ms = std::min(
                            limits.max_wall_time_ms,
                            std::max<std::uint64_t>(
                                1, javascript_budget_bounds->maximum.wall_time_ms));
                    }
                    auto evaluation = detail::evaluate_javascript_source(source, limits);
                    document        = std::move(evaluation.document);
                    diagnostics.add_call_sites(std::move(evaluation.call_sites));
                    if (javascript_budget_bounds)
                        document["declared_budget_requirements"] =
                            budget_document(*javascript_budget_bounds);
                    if (input_contract) {
                        document["input_contract"]  = contract_json(*input_contract);
                        document["output_contract"] = contract_json(*output_contract);
                    }
                    if (evaluation.has_control_generator) control_source = source;
                } else {
                    document = source.document();
                }
            } catch (const detail::JavaScriptCompileError& error) {
                diagnostics.add(CompilePhase::Source, error.code(), DiagnosticSeverity::Error, "",
                                error.what(), error.witness(), error.source_span());
                diagnostics.throw_error();
            }
            auto parsed = parse_program(source, document, diagnostics, control_source.has_value(),
                                        max_supported_child_depth);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            if (source.kind() == SourceKind::JavaScript)
                add_control_character_warnings(parsed.core_definition, "/root/definition",
                                               diagnostics);
            std::optional<HelpContext> help;
            const auto ensure_help = [&]() -> const HelpContext& {
                if (!help) {
                    help.emplace(help_context(registry, parsed.core_definition,
                                              source.kind() == SourceKind::JavaScript));
                }
                return *help;
            };
            const auto parse_report = detail::RegistrySnapshotAccess::parse_local_report(
                registry, parsed.core_definition);
            if (!parse_report.diagnostics.empty()) {
                add_core_parse_diagnostics(parse_report, ensure_help(), diagnostics);
            }
            if (!parse_report.topology && !diagnostics.has_errors()) {
                diagnostics.add(CompilePhase::Seal, "P_COMPILER_INTERNAL",
                                DiagnosticSeverity::Error, "/root/definition",
                                "Core parser returned neither topology nor diagnostics",
                                json::object());
            }
            if (diagnostics.has_errors()) diagnostics.throw_error();
            const auto& topology = *parse_report.topology;
            if (topology.name != parsed.root_name) {
                diagnostics.add(
                    CompilePhase::Normalize, "P_ROOT_NAME", DiagnosticSeverity::Error,
                    "/root/definition/name",
                    "Normalized Core topology name differs from the Program root name",
                    json{{"root_name", parsed.root_name}, {"normalized_core_name", topology.name}});
                diagnostics.throw_error();
            }
            const auto roundtrip = detail::RegistrySnapshotAccess::verify_roundtrip_report(
                parsed.core_definition, topology);
            add_roundtrip_diagnostics(roundtrip, diagnostics);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            graph::ValidationOptions current_rules;
            current_rules.require_acyclic     = config.require_acyclic;
            current_rules.soundness_check     = config.soundness_check;
            current_rules.soundness_state_cap = config.soundness_state_cap;
            graph::ValidationOptions original_rules;
            original_rules.original_rules = true;
            const bool seal_original_warnings = !uses_v2_keys(topology);
            const auto current_validation =
                detail::RegistrySnapshotAccess::validate_local(registry, topology, current_rules);
            const auto original_validation =
                detail::RegistrySnapshotAccess::validate_local(registry, topology, original_rules);
            const bool need_validation_help =
                !current_validation.diagnostics.empty() ||
                (seal_original_warnings &&
                 std::any_of(original_validation.diagnostics.begin(),
                             original_validation.diagnostics.end(),
                             [](const graph::Diagnostic& entry) {
                                 return entry.severity == "warning";
                             }));
            if (need_validation_help) {
                add_validation_diagnostics(current_validation, original_validation,
                                           seal_original_warnings, ensure_help(), diagnostics);
            }
            if (config.echo_routes) {
                // X2: the routed successor table, returned only.
                json routes = json::object();
                for (const auto& [from, targets] : graph::GraphValidator::routed_successors(topology)) {
                    json listed = json::array();
                    for (const auto& target : targets) listed.push_back(target);
                    routes[from] = std::move(listed);
                }
                auto& note = diagnostics.add(
                    CompilePhase::CoreValidate, "P_CORE_ROUTES", DiagnosticSeverity::Note,
                    "/root/definition",
                    "Routed successors of each node, as the scheduler takes them",
                    json{{"routes", std::move(routes)}});
                note.sealed = false;
            }
            if (diagnostics.has_errors()) diagnostics.throw_error();
            auto closure = resolve_closure(registry, topology, parsed.core_definition, diagnostics);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            auto                 sealed_json = topology.to_json();
            std::vector<detail::WasmArtifactDiagnostic> wasm_diagnostics;
            auto sealed_wasm = detail::extract_and_validate_wasm_artifacts(
                sealed_json, config.wasm,
                detail::RegistrySnapshotAccess::find_wasm_limits(
                    registry, ExecutableKind::Node, CORE_WASM_NODE_NAME),
                detail::RegistrySnapshotAccess::find_wasm_limits(
                    registry, ExecutableKind::Condition, CORE_WASM_CONDITION_NAME),
                wasm_diagnostics, config.wasm_host,
                detail::RegistrySnapshotAccess::find_wasm_host_call_limits(
                    registry, ExecutableKind::Node, CORE_WASM_NODE_NAME),
                detail::RegistrySnapshotAccess::find_wasm_host_call_limits(
                    registry, ExecutableKind::Condition, CORE_WASM_CONDITION_NAME),
                detail::RegistrySnapshotAccess::wasm_host_pack_table(registry).get());
            for (const auto& wd : wasm_diagnostics) {
                diagnostics.add(CompilePhase::CoreValidate, wd.code, DiagnosticSeverity::Error,
                                wd.pointer, wd.message, wd.witness);
            }
            if (diagnostics.has_errors()) diagnostics.throw_error();
            SealedCoreDefinition sealed{parsed.root_name, sealed_core_definition_hash(sealed_json),
                                        std::move(sealed_json)};
            const auto compiled_plan = core_compiled_plan_identity(
                sealed, config.compiler_build_id, registry.fingerprint(), closure.identities);
            auto orchestration =
                lower_plan(document.at("root"), parsed.root_name, parsed.schema_version, diagnostics);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            try {
                // Seal the lowered graph through the same typed immutable projection consumed by
                // ProgramRuntime. This keeps malformed references/source pointers from becoming
                // a late scheduler failure while preserving the canonical JSON artifact.
                const auto typed_plan = ProgramPlan::from_json(orchestration.plan);
                validate_sealed_plan_dispatch(typed_plan, diagnostics);
                if (parsed.schema_version == PROGRAM_SCHEMA_VERSION_V2 ||
                    parsed.schema_version == PROGRAM_SCHEMA_VERSION_V3 ||
                    parsed.schema_version == PROGRAM_SCHEMA_VERSION_V4)
                    validate_static_budget_requirements(
                        parsed, derive_static_budget_requirements(typed_plan), diagnostics);
                if (diagnostics.has_errors()) diagnostics.throw_error();
            } catch (const ProgramCompileError&) {
                throw;
            } catch (const std::exception& error) {
                diagnostics.add(CompilePhase::Seal, "P_PLAN_TYPED", DiagnosticSeverity::Error,
                                "/root",
                                "Program plan could not be sealed as typed immutable nodes",
                                json{{"detail", error.what()}});
                diagnostics.throw_error();
            }
            const auto program_hash = canonical_program_hash(
                parsed, orchestration, sealed,
                control_source ? std::optional<std::string>{source.source_hash()} : std::nullopt);
            const auto merkle_root = import_merkle_root(source, diagnostics);
            auto       source_map  = generated_source_map(source, diagnostics);
            if (diagnostics.has_errors()) diagnostics.throw_error();
            ProgramBundleData data;
            data.source_kind                    = source.kind();
            data.source_hash                    = source.source_hash();
            data.control_source                 = control_source;
            data.canonical_program_hash         = program_hash;
            data.compiler_build_id              = config.compiler_build_id;
            data.program_schema_version         = parsed.schema_version;
            data.registry_snapshot_fingerprint  = registry.fingerprint();
            data.module_dependency_merkle_root  = merkle_root;
            if (source.kind() == SourceKind::JavaScript)
                data.javascript_runtime = configured_javascript_runtime();
            data.input_contract                 = std::move(parsed.input_contract);
            data.output_contract                = std::move(parsed.output_contract);
            data.orchestration_plan             = std::move(orchestration);
            data.sealed_core_definitions        = {std::move(sealed)};
            data.core_plan_identities           = {{parsed.root_name, compiled_plan}};
            data.capability_effect_closure      = std::move(closure.closure);
            data.execution_guarantee =
                control_source ? ExecutionGuarantee::Unmanaged : closure.execution_guarantee;
            data.executable_registry_identities = std::move(closure.identities);
            data.declared_budget_requirements   = std::move(parsed.budgets);
            data.source_map                     = std::move(source_map);
            // Sealed diagnostics keep their pre-call-site coordinates and the
            // original validation rules, and omit authoring lints, so a bundle id
            // depends only on the program. The returned copy carries JavaScript
            // builder call sites, the current rules and those lints; see
            // ProgramBundle::compile_diagnostics().
            auto warnings                       = diagnostics.release_warnings();
            data.diagnostics                    = std::move(warnings.sealed);
            data.sealed_wasm_artifacts          = std::move(sealed_wasm);
            return detail::ProgramBundleAccess::compiled(std::move(data),
                                                         std::move(warnings.returned));
        } catch (const ProgramCompileError&) {
            throw;
        } catch (...) {
            diagnostics.add(CompilePhase::Seal, "P_COMPILER_INTERNAL", DiagnosticSeverity::Error,
                            "", "Program compilation failed closed on an unexpected internal error",
                            json::object());
            diagnostics.throw_error();
        }
    }
};

ProgramCompiler::ProgramCompiler(RegistrySnapshot registry, ProgramCompilerConfig config)
    : impl_(std::make_unique<Impl>(Impl{std::move(registry), std::move(config)})) {
    if (impl_->config.compiler_build_id.empty())
        throw std::invalid_argument("Program compiler_build_id must not be empty");
    detail::validate_utf8(impl_->config.compiler_build_id);
    if (has_control_character(impl_->config.compiler_build_id))
        throw std::invalid_argument(
            "Program compiler_build_id must not contain control characters");
    (void)validate_max_supported_child_depth(impl_->config.max_supported_child_depth);
    const auto& javascript_runtime = impl_->config;
    if (javascript_runtime.quickjs_release.empty() ||
        javascript_runtime.quickjs_build_options.empty() ||
        javascript_runtime.javascript_profile.empty() ||
        javascript_runtime.javascript_profile_version == 0 ||
        javascript_runtime.ng_api_version == 0) {
        throw std::invalid_argument("JavaScript runtime identity must be complete");
    }
    detail::validate_utf8(javascript_runtime.quickjs_release);
    detail::validate_utf8(javascript_runtime.quickjs_build_options);
    detail::validate_utf8(javascript_runtime.javascript_profile);
    if (!detail::is_sha256_identity(javascript_runtime.quickjs_archive_digest))
        throw std::invalid_argument("JavaScript QuickJS archive digest must be sha256-pinned");
    const auto& limits = impl_->config.javascript;
    if (limits.memory_limit_bytes == 0 || limits.max_stack_bytes == 0 ||
        limits.max_interrupt_polls == 0 || limits.max_wall_time_ms == 0 ||
        limits.max_generated_document_bytes == 0) {
        throw std::invalid_argument("JavaScript compiler limits must be positive");
    }
    if (limits.max_stack_bytes > limits.memory_limit_bytes) {
        throw std::invalid_argument("JavaScript compiler stack limit exceeds memory limit");
    }
    if (limits.max_stack_bytes < JavaScriptCompileLimits::kMinStackBytes) {
        throw std::invalid_argument("JavaScript compiler stack limit is below the minimum of " +
                                    std::to_string(JavaScriptCompileLimits::kMinStackBytes) + " bytes");
    }
    validate_wasm_resource_limits(impl_->config.wasm);
    validate_wasm_host_call_limits(impl_->config.wasm_host);
}

ProgramCompiler::ProgramCompiler(ProgramCompiler&&) noexcept            = default;
ProgramCompiler& ProgramCompiler::operator=(ProgramCompiler&&) noexcept = default;
ProgramCompiler::~ProgramCompiler()                                     = default;

const std::string& ProgramCompiler::compiler_build_id() const noexcept {
    return impl_->config.compiler_build_id;
}

const std::string& ProgramCompiler::registry_snapshot_fingerprint() const noexcept {
    return impl_->registry.fingerprint();
}

ProgramBundle ProgramCompiler::compile(const ProgramSource& source) const {
    return impl_->compile(source, nullptr);
}

ProgramBundle ProgramCompiler::compile(const ProgramSource& source,
                                       const RunBudget&          javascript_budget) const {
    return impl_->compile(source, nullptr,
                          ProgramBudgetBounds{javascript_budget, javascript_budget});
}

ProgramBundle ProgramCompiler::compile(
    const ProgramSource& source, const ProgramBudgetBounds& javascript_budget_bounds) const {
    return impl_->compile(source, nullptr, javascript_budget_bounds);
}

ProgramBundle ProgramCompiler::compile(const ProgramSource&  source,
                                       const RunBudget&      javascript_budget,
                                       const ContractRecord& input_contract,
                                       const ContractRecord& output_contract) const {
    return impl_->compile(source, nullptr,
                          ProgramBudgetBounds{javascript_budget, javascript_budget},
                          &input_contract, &output_contract);
}

ProgramBundle ProgramCompiler::compile(const ProgramSource&    source,
                                       const ModuleResolution& resolution) const {
    auto fail = [&](std::string code, std::string message, json witness) -> ProgramBundle {
        Diagnostic diagnostic;
        diagnostic.phase    = CompilePhase::Resolve;
        diagnostic.code     = std::move(code);
        diagnostic.severity = DiagnosticSeverity::Error;
        diagnostic.primary  = {source.source_id(), "/imports", std::nullopt};
        diagnostic.message  = std::move(message);
        diagnostic.witness  = detail::owned_json_copy(witness);
        throw ProgramCompileError({std::move(diagnostic)});
    };
    try {
        validate_module_resolution(resolution);
    } catch (const std::exception& error) {
        return fail("P_IMPORT_UNRESOLVED",
                    "Program module resolution is not a complete pinned closure",
                    json{{"error", error.what()}});
    }

    auto       actual_imports   = source.imports();
    auto       resolved_imports = resolution.imports();
    const auto import_less      = [](const auto& lhs, const auto& rhs) {
        return std::tie(lhs.source_id, lhs.content_identity) <
               std::tie(rhs.source_id, rhs.content_identity);
    };
    std::sort(actual_imports.begin(), actual_imports.end(), import_less);
    std::sort(resolved_imports.begin(), resolved_imports.end(), import_less);
    if (actual_imports != resolved_imports)
        return fail("P_IMPORT_UNRESOLVED",
                    "Program imports must exactly match the resolved module receipts",
                    json{{"source_import_count", actual_imports.size()},
                         {"resolved_import_count", resolved_imports.size()}});

    auto compiled = impl_->compile(source, &resolution);
    if (compiled.module_dependency_merkle_root() != resolution.dependency_merkle_root())
        return fail("P_IMPORT_UNRESOLVED",
                    "Program module dependency root differs from the resolved closure",
                    json{{"source_root", compiled.module_dependency_merkle_root()},
                         {"resolved_root", resolution.dependency_merkle_root()}});

    ProgramBundleData data;
    data.source_kind                    = compiled.source_kind();
    data.source_hash                    = compiled.source_hash();
    data.canonical_program_hash         = compiled.canonical_program_hash();
    data.control_source                 = compiled.control_source();
    data.compiler_build_id              = compiled.compiler_build_id();
    data.program_schema_version         = compiled.program_schema_version();
    data.registry_snapshot_fingerprint  = compiled.registry_snapshot_fingerprint();
    data.module_dependency_merkle_root  = compiled.module_dependency_merkle_root();
    data.javascript_runtime             = compiled.javascript_runtime();
    data.module_coordinates             = resolution.coordinates();
    data.input_contract                 = compiled.input_contract();
    data.output_contract                = compiled.output_contract();
    data.orchestration_plan             = compiled.orchestration_plan();
    data.sealed_core_definitions        = compiled.sealed_core_definitions();
    data.core_plan_identities           = compiled.core_plan_identities();
    data.capability_effect_closure      = compiled.capability_effect_closure();
    data.execution_guarantee            = compiled.execution_guarantee();
    data.executable_registry_identities = compiled.executable_registry_identities();
    data.declared_budget_requirements   = compiled.declared_budget_requirements();
    data.source_map                     = compiled.source_map();
    data.diagnostics                    = compiled.diagnostics();
    data.sealed_wasm_artifacts          = compiled.sealed_wasm_artifacts();
    return ProgramBundle(std::move(data));
}

}  // namespace neograph::program

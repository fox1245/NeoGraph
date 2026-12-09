#pragma once

#include "../core/canonical_json.h"

#include <neograph/program/journal.h>
#include <neograph/program/result.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

namespace neograph::program::detail {

struct CanonicalJsonWriter {
    std::string out;
    std::size_t charge = 0;

    explicit CanonicalJsonWriter(std::size_t reserve_bytes = 512) {
        out.reserve(reserve_bytes);
    }

    void add_charge(std::size_t extra) {
        if (extra > neograph::detail::MAX_JSON_BYTES - charge) {
            throw neograph::detail::JsonLimitExceeded(
                neograph::detail::JsonLimit::Bytes,
                "Program JSON exceeds the 16 MiB materialized limit");
        }
        charge += extra;
    }

    // Structural tokens / fixed ASCII literal keys whose canonical representation has no escapes.
    void raw_lit(std::string_view text) {
        add_charge(text.size());
        out.append(text);
    }

    // Pre-validated ASCII-safe string (sha256 identity, enum identifier, or empty).
    void ascii_quoted(std::string_view text) {
        add_charge(2u);
        add_charge(text.size());
        out.push_back('"');
        out.append(text);
        out.push_back('"');
    }

    void open_object() { raw_lit("{"); }
    void close_object() { raw_lit("}"); }
    void open_array() { raw_lit("["); }
    void close_array() { raw_lit("]"); }
    void comma() { raw_lit(","); }

    void key(std::string_view ascii_key) {
        ascii_quoted(ascii_key);
        raw_lit(":");
    }

    void comma_key(std::string_view ascii_key) {
        raw_lit(",");
        key(ascii_key);
    }

    void ascii_str(std::string_view value) { ascii_quoted(value); }
    void boolean(bool value) { raw_lit(value ? "true" : "false"); }
    void null_val() { raw_lit("null"); }

    void u64(std::uint64_t value) {
        add_charge(neograph::detail::MATERIALIZED_NUMBER_BYTES);
        char       buf[32];
        const auto res = std::to_chars(buf, buf + sizeof(buf), value);
        out.append(buf, static_cast<std::size_t>(res.ptr - buf));
    }

    void i64(std::int64_t value) {
        add_charge(neograph::detail::MATERIALIZED_NUMBER_BYTES);
        char       buf[32];
        const auto res = std::to_chars(buf, buf + sizeof(buf), value);
        out.append(buf, static_cast<std::size_t>(res.ptr - buf));
    }

    void str(std::string_view value) {
        charge = neograph::detail::canonical_json_append_string(out, value, charge);
    }

    void subvalue(const json& value, std::size_t parent_depth) {
        charge = neograph::detail::canonical_json_append_subvalue(out, value, parent_depth, charge);
    }
};

struct MeasuredCanonicalJsonWriter : CanonicalJsonWriter {
    std::size_t open    = 0;
    std::size_t deepest = 0;

    explicit MeasuredCanonicalJsonWriter(std::size_t reserve_bytes = 512)
        : CanonicalJsonWriter(reserve_bytes) {}

    void push_container(char ch) {
        if (open >= neograph::detail::MAX_JSON_DEPTH) {
            throw neograph::detail::JsonLimitExceeded(
                neograph::detail::JsonLimit::Depth,
                "Program JSON exceeds the maximum nesting depth");
        }
        ++open;
        if (open > deepest) deepest = open;
        add_charge(1u);
        out.push_back(ch);
    }

    void pop_container(char ch) {
        if (open == 0) {
            throw neograph::detail::JsonLimitExceeded(
                neograph::detail::JsonLimit::Depth,
                "Program JSON exceeds the maximum nesting depth");
        }
        --open;
        add_charge(1u);
        out.push_back(ch);
    }

    void enter_leaf_at_open() {
        if (open + 1u > neograph::detail::MAX_JSON_DEPTH) {
            throw neograph::detail::JsonLimitExceeded(
                neograph::detail::JsonLimit::Depth,
                "Program JSON exceeds the maximum nesting depth");
        }
        if (open + 1u > deepest) deepest = open + 1u;
    }

    void open_object() { push_container('{'); }
    void close_object() { pop_container('}'); }
    void open_array() { push_container('['); }
    void close_array() { pop_container(']'); }
    void comma() {
        add_charge(1u);
        out.push_back(',');
    }

    void key(std::string_view ascii_key) {
        enter_leaf_at_open();
        ascii_quoted(ascii_key);
        add_charge(1u);
        out.push_back(':');
    }

    void comma_key(std::string_view ascii_key) {
        comma();
        key(ascii_key);
    }

    void ascii_str(std::string_view value) {
        enter_leaf_at_open();
        ascii_quoted(value);
    }

    void boolean(bool value) {
        enter_leaf_at_open();
        raw_lit(value ? "true" : "false");
    }

    void null_val() {
        enter_leaf_at_open();
        raw_lit("null");
    }

    void u64(std::uint64_t value) {
        enter_leaf_at_open();
        CanonicalJsonWriter::u64(value);
    }

    void i64(std::int64_t value) {
        enter_leaf_at_open();
        CanonicalJsonWriter::i64(value);
    }

    void str(std::string_view value) {
        enter_leaf_at_open();
        CanonicalJsonWriter::str(value);
    }

    void subvalue(const json& value) {
        const auto res = neograph::detail::canonical_json_append_subvalue_measured(
            out, value, open, charge);
        charge  = res.charge;
        deepest = std::max(deepest, open + res.deepest);
    }

    void splice_canonical(std::string_view canonical_bytes, neograph::detail::CanonicalTextMeasure m) {
        if (open >= neograph::detail::MAX_JSON_DEPTH || m.depth == 0 ||
            m.depth > neograph::detail::MAX_JSON_DEPTH - open) {
            throw neograph::detail::JsonLimitExceeded(
                neograph::detail::JsonLimit::Depth,
                "Program JSON exceeds the maximum nesting depth");
        }
        add_charge(m.charge);
        deepest = std::max(deepest, open + m.depth);
        out.append(canonical_bytes);
    }

    void splice_canonical_text(std::string_view canonical_bytes) {
        splice_canonical(canonical_bytes,
                         neograph::detail::canonical_json_text_measure_uncounted(canonical_bytes));
    }

    [[nodiscard]] neograph::detail::CanonicalTextMeasure measure() const noexcept {
        return neograph::detail::CanonicalTextMeasure{charge, deepest};
    }
};

template <class Writer>
inline void append_canonical_budget(Writer& w, const RunBudget& budget) {
    w.open_object();
    w.key("max_child_depth");
    w.u64(budget.max_child_depth);
    w.comma_key("max_concurrency");
    w.u64(budget.max_concurrency);
    w.comma_key("max_core_steps");
    w.u64(budget.max_core_steps);
    w.comma_key("max_dynamic_compiles");
    w.u64(budget.max_dynamic_compiles);
    if (budget.max_node_retries) {
        w.comma_key("max_node_retries");
        w.u64(*budget.max_node_retries);
    }
    w.comma_key("max_program_operations");
    w.u64(budget.max_program_operations);
    w.comma_key("max_total_children");
    w.u64(budget.max_total_children);
    w.comma_key("model_tokens");
    w.u64(budget.model_tokens);
    w.comma_key("monetary_microunits");
    w.u64(budget.monetary_microunits);
    w.comma_key("wall_time_ms");
    w.u64(budget.wall_time_ms);
    w.close_object();
}

template <class Writer>
inline void append_canonical_checkpoint(Writer& w, const CoreCheckpointIdentity& checkpoint) {
    w.open_object();
    w.key("checkpoint_id");
    w.str(checkpoint.checkpoint_id);
    w.comma_key("checkpoint_schema_version");
    w.u64(checkpoint.checkpoint_schema_version);
    w.comma_key("core_generation_id");
    w.str(checkpoint.core_generation_id);
    w.comma_key("core_name");
    w.str(checkpoint.core_name);
    w.comma_key("core_thread_id");
    w.str(checkpoint.core_thread_id);
    w.close_object();
}

inline void insert_canonical_id_member(std::string&     bytes,
                                       std::size_t      insert_pos,
                                       std::string_view sha256_id) {
    constexpr std::string_view kPrefix = ",\"id\":\"";
    char                       buf[128];
    if (kPrefix.size() + sha256_id.size() + 1u <= sizeof(buf)) {
        std::memcpy(buf, kPrefix.data(), kPrefix.size());
        std::memcpy(buf + kPrefix.size(), sha256_id.data(), sha256_id.size());
        buf[kPrefix.size() + sha256_id.size()] = '"';
        bytes.insert(insert_pos, buf, kPrefix.size() + sha256_id.size() + 1u);
        return;
    }
    std::string inserted;
    inserted.reserve(kPrefix.size() + sha256_id.size() + 1u);
    inserted.append(kPrefix);
    inserted.append(sha256_id);
    inserted.push_back('"');
    bytes.insert(insert_pos, inserted);
}

}  // namespace neograph::program::detail

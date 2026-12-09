#pragma once

// Format v3 write coordinator for JavaScript host transition stores under WASM contractVersion === 3.
// Validates against mixed v2 + v3 host snapshots, plans binary v3 writes + full read-set claims,
// coalesces concurrent queued writes into a single commitBatch bridge call, and commits post-commit
// ContextCache promotions strictly after host confirmation ("published").

#include "js_stores.h"

#include <neograph/program/transition_store.h>

#include <asio/awaitable.hpp>

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>

namespace neograph::wasm {

namespace detail {
class JsV3State;
}  // namespace detail

class JsV3Reads;

class JsV3Writes final {
public:
    JsV3Writes(std::shared_ptr<detail::JsV3State> state, std::shared_ptr<JsV3Reads> reads);
    ~JsV3Writes();
    JsV3Writes(const JsV3Writes&)            = delete;
    JsV3Writes& operator=(const JsV3Writes&) = delete;

    [[nodiscard]] asio::awaitable<program::ProgramChildRelationOutcome> insert_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
        program::ProgramChildRecord child);

    [[nodiscard]] asio::awaitable<program::ProgramChildRelationOutcome> update_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
        std::optional<std::uint64_t> expected_row_version, program::ProgramChildRecord next);

    [[nodiscard]] asio::awaitable<program::ProgramTransitionPublishResult> compare_publish(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication);

    [[nodiscard]] asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_execution(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication, std::optional<program::ProgramExecutionLease> expected_lease,
        std::optional<program::ProgramExecutionLease> next_lease);

    [[nodiscard]] asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_takeover(
        std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
        std::uint64_t expected_fence);

    [[nodiscard]] asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_takeover_execution(
        std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
        std::uint64_t expected_fence, program::ProgramExecutionLease expected_lease);

    [[nodiscard]] std::optional<JsV3ContextCacheStats> context_cache_stats() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace neograph::wasm

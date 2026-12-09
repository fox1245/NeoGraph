#pragma once

// Two in-memory transition stores given the same calls: one writes its typed maps and the v3 layout beside them, the
// other writes its typed maps only (InMemoryStoreShadowAccess::InternalOptions::write_binary_record_layout, set either way). Every write is made on both, in the
// same order, and the two answers are compared: the verdict, or the relation outcome, or the type of what was thrown and
// its typed code (the limit of a JsonLimitExceeded, the point of an injected fault, the code of a Program diagnostic).
// Every read is made on both too and compared by the canonical text of the values. The caller is answered by the store
// that writes both layouts, so a test written for the in-memory store asserts what it asserted before.
//
// A difference names the call and both answers. A refusal that only the v3 layout makes (a ShadowDisagreement) shows as
// a difference, because the store without the layout has no such refusal to make. Differences are reported as gtest
// failures, or only recorded (DifferentialReport::Record) for a test that has to see that one is found.
//
// The calls are serialized by the store's own mutex, so that concurrent writers reach both stores in the same order.

#include "../../src/program/memory_transition_store_shadow.h"
#include "canonical_json.h"

#include <neograph/program/diagnostic.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <typeinfo>
#include <utility>
#include <vector>

namespace neograph::program::test_support {

enum class DifferentialReport { Failure, Record };

/// The writes compared in this process by every differential store (a test runs in a process of its own under ctest).
inline std::atomic<std::size_t>& differential_writes_compared() {
    static std::atomic<std::size_t> count{0};
    return count;
}

/// Reports the writes compared in this process, as a test property and as a line of the test's output.
inline void report_differential_writes_compared() {
    const std::size_t count = differential_writes_compared().load();
    ::testing::Test::RecordProperty("differential_writes_compared", std::to_string(count));
    std::printf("differential writes compared: %zu\n", count);
}

namespace differential {

template <typename T>
std::string canon(const T& value) {
    return value.serialize_canonical();
}
inline std::string canon(const ProgramJavaScriptCommandJournalEntry& value) { return value.id(); }
inline std::string canon(const HookOutboxEntry& value) { return value.id(); }
inline std::string canon(const ProgramChildSynthesisRecord& value) { return value.id(); }
inline std::string canon(const ProgramContextPublication& value) { return value.epoch.id(); }
inline std::string canon(const ProgramRunPublicationHead& value) {
    return value.run_record.serialize_canonical() + "|" + value.journal_record.serialize_canonical();
}
inline std::string canon(const ProgramCommandPublicationHead& value) {
    return value.run_record.serialize_canonical() + "|" + value.journal_record.serialize_canonical() + "|" +
           (value.latest_command ? value.latest_command->id() : std::string("none"));
}

template <typename T>
std::string text(const std::optional<T>& value) {
    return value ? "some:" + canon(*value) : std::string("none");
}
template <typename T>
std::string text(const std::vector<T>& values) {
    std::string out = "n=" + std::to_string(values.size());
    for (const auto& value : values) out += "|" + canon(value);
    return out;
}
inline std::string text(ProgramTransitionPublishResult result) {
    return "verdict " + std::to_string(static_cast<int>(result));
}
inline std::string text(const ProgramChildRelationOutcome& outcome) {
    return "relation status " + std::to_string(static_cast<int>(outcome.status)) + " refusal " +
           std::to_string(static_cast<int>(outcome.refusal)) + " row " + text(outcome.relation) + " head " +
           text(outcome.head);
}

/// One store's answer to one call: the value, or what it threw. `compared` is what the other store's answer must equal;
/// `detail` is for the report only.
template <typename T>
struct Answer {
    std::optional<T>   value;
    std::exception_ptr error;
    std::string        compared;
    std::string        detail;
    bool               layout_refusal = false;
};

inline void describe_error(const std::exception_ptr& error, std::string& compared, std::string& detail,
                           bool& layout_refusal) {
    try {
        std::rethrow_exception(error);
    } catch (const neograph::program::detail::ShadowDisagreement& refusal) {
        layout_refusal = true;
        compared       = "a refusal of the v3 layout, failure " + std::to_string(static_cast<int>(refusal.failure()));
        if (refusal.refusal()) compared += " refusal " + std::to_string(static_cast<int>(*refusal.refusal()));
        if (refusal.record_error()) compared += " record error " + std::to_string(static_cast<int>(*refusal.record_error()));
        if (refusal.verdict()) compared += " verdict " + std::to_string(static_cast<int>(*refusal.verdict()));
        detail = refusal.what();
    } catch (const neograph::detail::JsonLimitExceeded& limit) {
        compared = "JsonLimitExceeded limit " + std::to_string(static_cast<int>(limit.limit()));
        detail   = limit.what();
    } catch (const ProgramTransitionInjectedFault& fault) {
        compared = "an injected fault at " + std::to_string(static_cast<int>(fault.point()));
        detail   = fault.what();
    } catch (const ProgramDiagnosticError& diagnostic) {
        compared = "ProgramDiagnosticError " + diagnostic.diagnostic().code;
        detail   = diagnostic.what();
    } catch (const std::exception& other) {
        compared = std::string("throws ") + typeid(other).name();
        detail   = other.what();
    } catch (...) {
        compared = "throws a non-standard exception";
    }
}

template <typename Call>
auto answer_of(Call&& call) {
    using T = std::decay_t<std::invoke_result_t<Call&>>;
    Answer<T> answer;
    try {
        answer.value.emplace(call());
        answer.compared = text(*answer.value);
    } catch (...) {
        answer.error = std::current_exception();
        describe_error(answer.error, answer.compared, answer.detail, answer.layout_refusal);
    }
    return answer;
}

}  // namespace differential

/// The two stores behind one ProgramTransitionStore. See the top of this file.
class DifferentialMemoryTransitionStore final : public SyncProgramTransitionStore {
    // The helpers the operations below call.
    static std::string publication_request(std::string_view call, std::string_view o, std::string_view expected,
                                           std::uint64_t fence, const ProgramTransitionPublication& publication) {
        return std::string(call) + " owner " + std::string(o) + " run " + std::string(publication.run_record.run_id()) +
               " expected head " + std::string(expected) + " fence " + std::to_string(fence) + " journal " +
               std::string(publication.journal_record.id);
    }

    // The caller holds `mutex_`.
    template <typename Answer>
    void note_difference(const std::string& call, const Answer& both, const Answer& maps) const {
        std::string entry = call + "\n  both layouts: " + both.compared;
        if (!both.detail.empty()) entry += " (" + both.detail + ")";
        entry += "\n  maps only:    " + maps.compared;
        if (!maps.detail.empty()) entry += " (" + maps.detail + ")";
        differences_.push_back(entry);
        if (report_ == DifferentialReport::Failure)
            ADD_FAILURE() << "the in-memory store without the v3 layout answered differently: " << entry;
    }

    template <typename Call>
    std::decay_t<std::invoke_result_t<Call&, InMemoryProgramTransitionStore&>> write(const std::string& request,
                                                                                     Call&&             call) {
        std::lock_guard lock(mutex_);
        auto both = differential::answer_of([&] { return call(both_layouts_); });
        auto maps = differential::answer_of([&] { return call(maps_only_); });
        ++writes_compared_;
        differential_writes_compared().fetch_add(1);
        if (both.layout_refusal) ++layout_refusals_;
        if (both.compared != maps.compared) note_difference(request, both, maps);
        if (both.error) std::rethrow_exception(both.error);
        return std::move(*both.value);
    }

    template <typename Call>
    std::decay_t<std::invoke_result_t<Call&, const InMemoryProgramTransitionStore&>> read(
        std::string_view what, std::string_view o, std::string_view subject, Call&& call) const {
        std::lock_guard lock(mutex_);
        auto both = differential::answer_of([&] { return call(std::as_const(both_layouts_)); });
        auto maps = differential::answer_of([&] { return call(std::as_const(maps_only_)); });
        if (both.compared != maps.compared)
            note_difference("read " + std::string(what) + " owner " + std::string(o) + " of " + std::string(subject), both,
                            maps);
        if (both.error) std::rethrow_exception(both.error);
        return std::move(*both.value);
    }

public:
    explicit DifferentialMemoryTransitionStore(DifferentialReport report = DifferentialReport::Failure)
        : report_(report) {}

    /// The store that writes both layouts, which answers the caller.
    InMemoryProgramTransitionStore& both_layouts() noexcept { return both_layouts_; }
    /// The store that writes its typed maps only.
    InMemoryProgramTransitionStore& maps_only() noexcept { return maps_only_; }

    /// The calls whose answers differed, each with both answers.
    [[nodiscard]] std::vector<std::string> differences() const {
        std::lock_guard lock(mutex_);
        return differences_;
    }
    [[nodiscard]] std::size_t writes_compared() const {
        std::lock_guard lock(mutex_);
        return writes_compared_;
    }
    /// The writes that the store writing both layouts refused with a refusal of the v3 layout.
    [[nodiscard]] std::size_t layout_refusals() const {
        std::lock_guard lock(mutex_);
        return layout_refusals_;
    }

    /// Arms the same fault on both stores. A point of the v3 write is reached by the store that writes both layouts only.
    void fail_next_publication_for_testing(ProgramTransitionFaultPoint point) {
        std::lock_guard lock(mutex_);
        both_layouts_.fail_next_publication_for_testing(point);
        maps_only_.fail_next_publication_for_testing(point);
    }

    // Reads.
    std::optional<ProgramRunPublicationHead> load_run_publication_head_sync(std::string_view o,
                                                                            std::string_view r) const override {
        return read("load_run_publication_head", o, r, [&](const auto& s) { return s.load_run_publication_head_sync(o, r); });
    }
    std::optional<ProgramCommandPublicationHead> load_command_publication_head_sync(std::string_view o,
                                                                                    std::string_view r) const override {
        return read("load_command_publication_head", o, r,
                    [&](const auto& s) { return s.load_command_publication_head_sync(o, r); });
    }
    std::optional<ProgramRunRecord> load_sync(std::string_view o, std::string_view r) const override {
        return read("load", o, r, [&](const auto& s) { return s.load_sync(o, r); });
    }
    std::optional<ProgramJournalRecord> latest_sync(std::string_view o, std::string_view r) const override {
        return read("latest", o, r, [&](const auto& s) { return s.latest_sync(o, r); });
    }
    std::vector<ProgramEvent> load_events_sync(std::string_view o, std::string_view r,
                                               std::uint64_t a = 0) const override {
        return read("load_events", o, r, [&](const auto& s) { return s.load_events_sync(o, r, a); });
    }
    std::vector<ProgramEffectOutboxEntry> load_effects_sync(std::string_view o, std::string_view r,
                                                            std::uint64_t a = 0) const override {
        return read("load_effects", o, r, [&](const auto& s) { return s.load_effects_sync(o, r, a); });
    }
    std::vector<ProgramJavaScriptCommandJournalEntry> load_javascript_commands_sync(std::string_view o,
                                                                                   std::string_view r,
                                                                                   std::uint64_t a = 0) const override {
        return read("load_javascript_commands", o, r, [&](const auto& s) { return s.load_javascript_commands_sync(o, r, a); });
    }
    std::vector<ProgramContextPublication> load_context_publications_sync(std::string_view o, std::string_view r,
                                                                          std::uint64_t a = 0) const override {
        return read("load_context_publications", o, r,
                    [&](const auto& s) { return s.load_context_publications_sync(o, r, a); });
    }
    std::vector<HookOutboxEntry> load_hook_outbox_entries_sync(std::string_view o, std::string_view r) const override {
        return read("load_hook_outbox_entries", o, r, [&](const auto& s) { return s.load_hook_outbox_entries_sync(o, r); });
    }
    std::vector<ProgramChildSynthesisRecord> load_child_syntheses_sync(std::string_view o,
                                                                       std::string_view r) const override {
        return read("load_child_syntheses", o, r, [&](const auto& s) { return s.load_child_syntheses_sync(o, r); });
    }
    std::optional<MigrationPlan> load_migration_plan_sync(std::string_view o, std::string_view r) const override {
        return read("load_migration_plan", o, r, [&](const auto& s) { return s.load_migration_plan_sync(o, r); });
    }
    std::optional<ProgramRunLineage> load_lineage_sync(std::string_view o, std::string_view l) const override {
        return read("load_lineage", o, l, [&](const auto& s) { return s.load_lineage_sync(o, l); });
    }
    std::optional<ProgramRunLineage> load_run_lineage_sync(std::string_view o, std::string_view r) const override {
        return read("load_run_lineage", o, r, [&](const auto& s) { return s.load_run_lineage_sync(o, r); });
    }
    std::optional<ProgramRunLineage> load_lineage_head_sync(std::string_view o, std::string_view l,
                                                            std::string_view h) const override {
        return read("load_lineage_head", o, l, [&](const auto& s) { return s.load_lineage_head_sync(o, l, h); });
    }
    std::optional<ProgramRunGeneration> load_generation_sync(std::string_view o, std::string_view l,
                                                             std::uint64_t g) const override {
        return read("load_generation", o, l, [&](const auto& s) { return s.load_generation_sync(o, l, g); });
    }
    std::optional<ProgramTransitionPublication> load_generation_initial_publication_sync(std::string_view o,
                                                                                         std::string_view l,
                                                                                         std::uint64_t g) const override {
        return read("load_generation_initial_publication", o, l,
                    [&](const auto& s) { return s.load_generation_initial_publication_sync(o, l, g); });
    }
    std::optional<GraphMigrationCapsule> load_graph_migration_capsule_sync(std::string_view o, std::string_view r,
                                                                           std::string_view h) const override {
        return read("load_graph_migration_capsule", o, r,
                    [&](const auto& s) { return s.load_graph_migration_capsule_sync(o, r, h); });
    }
    std::optional<ProgramExecutionLease> load_execution_lease_sync(std::string_view o, std::string_view r) const override {
        return read("load_execution_lease", o, r, [&](const auto& s) { return s.load_execution_lease_sync(o, r); });
    }
    std::optional<ProgramChildRelationHead> load_child_relation_head_sync(std::string_view o,
                                                                          std::string_view p) const override {
        return read("load_child_relation_head", o, p, [&](const auto& s) { return s.load_child_relation_head_sync(o, p); });
    }
    std::optional<ProgramChildRelation> load_child_relation_sync(std::string_view o, std::string_view p,
                                                                 std::string_view c) const override {
        return read("load_child_relation", o, p, [&](const auto& s) { return s.load_child_relation_sync(o, p, c); });
    }
    std::vector<ProgramChildRelation> load_child_relations_sync(std::string_view o, std::string_view p,
                                                                bool open_only) const override {
        return read("load_child_relations", o, p, [&](const auto& s) { return s.load_child_relations_sync(o, p, open_only); });
    }

    // Writes.
    ProgramChildRelationOutcome insert_child_relation_sync(std::string_view o, std::string_view p, std::uint64_t fence,
                                                           ProgramChildRecord child) override {
        const std::string request = "insert_child_relation owner " + std::string(o) + " parent " + std::string(p) +
                                    " child " + std::string(child.child_run_id) + " parent fence " +
                                    std::to_string(fence);
        return write(request, [&](auto& s) { return s.insert_child_relation_sync(o, p, fence, child); });
    }
    ProgramChildRelationOutcome update_child_relation_sync(std::string_view o, std::string_view p, std::uint64_t fence,
                                                           std::optional<std::uint64_t> row_version,
                                                           ProgramChildRecord next) override {
        const std::string request = "update_child_relation owner " + std::string(o) + " parent " + std::string(p) +
                                    " child " + std::string(next.child_run_id) + " parent fence " +
                                    std::to_string(fence);
        return write(request, [&](auto& s) { return s.update_child_relation_sync(o, p, fence, row_version, next); });
    }
    ProgramTransitionPublishResult compare_publish_sync(std::string_view o, std::string_view expected,
                                                        std::uint64_t fence,
                                                        ProgramTransitionPublication publication) override {
        return write(publication_request("compare_publish", o, expected, fence, publication),
                     [&](auto& s) { return s.compare_publish_sync(o, expected, fence, publication); });
    }
    ProgramTransitionPublishResult compare_publish_execution_sync(std::string_view o, std::string_view expected,
                                                                  std::uint64_t                        fence,
                                                                  ProgramTransitionPublication         publication,
                                                                  std::optional<ProgramExecutionLease> expected_lease,
                                                                  std::optional<ProgramExecutionLease> next_lease) override {
        return write(publication_request("compare_publish_execution", o, expected, fence, publication), [&](auto& s) {
            return s.compare_publish_execution_sync(o, expected, fence, publication, expected_lease, next_lease);
        });
    }
    ProgramTransitionPublishResult compare_publish_graph_safe_point_sync(std::string_view o, std::string_view expected,
                                                                         std::uint64_t                        fence,
                                                                         ProgramTransitionPublication         publication,
                                                                         const ProgramGraphSafePointEvidence& evidence,
                                                                         const GraphMigrationCapsule&         capsule,
                                                                         const ProgramExecutionLease& lease) override {
        return write(publication_request("compare_publish_graph_safe_point", o, expected, fence, publication) +
                         " capsule " + std::string(capsule.id()),
                     [&](auto& s) {
                         return s.compare_publish_graph_safe_point_sync(o, expected, fence, publication, evidence,
                                                                        capsule, lease);
                     });
    }
    ProgramTransitionPublishResult compare_publish_takeover_sync(std::string_view o, std::string_view r,
                                                                 std::string_view expected, std::uint64_t fence) override {
        const std::string request = "compare_publish_takeover owner " + std::string(o) + " run " + std::string(r) +
                                    " expected head " + std::string(expected) + " fence " + std::to_string(fence);
        return write(request, [&](auto& s) { return s.compare_publish_takeover_sync(o, r, expected, fence); });
    }
    ProgramTransitionPublishResult compare_publish_takeover_execution_sync(std::string_view o, std::string_view r,
                                                                           std::string_view      expected,
                                                                           std::uint64_t         fence,
                                                                           ProgramExecutionLease lease) override {
        const std::string request = "compare_publish_takeover_execution owner " + std::string(o) + " run " +
                                    std::string(r) + " expected head " + std::string(expected) + " fence " +
                                    std::to_string(fence) + " lease " + std::string(lease.id());
        return write(request,
                     [&](auto& s) { return s.compare_publish_takeover_execution_sync(o, r, expected, fence, lease); });
    }

private:
    const DifferentialReport       report_;
    mutable std::mutex             mutex_;
    InMemoryProgramTransitionStore both_layouts_{neograph::program::detail::InMemoryStoreShadowAccess::make_store(
        neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions{true})};
    InMemoryProgramTransitionStore maps_only_{neograph::program::detail::InMemoryStoreShadowAccess::make_store(
        neograph::program::detail::InMemoryStoreShadowAccess::InternalOptions{false})};
    mutable std::vector<std::string> differences_;
    std::size_t                    writes_compared_ = 0;
    std::size_t                    layout_refusals_ = 0;
};

}  // namespace neograph::program::test_support

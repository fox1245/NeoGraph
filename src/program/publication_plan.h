#pragma once

/**
 * @file publication_plan.h
 * @brief The rows a publication locks, named from the typed fields of its request.
 *
 * Store independent. A store that reads in ordered groups takes the locks of one group in the order of its ORDER BY
 * and the groups in the order of the members below: lineage heads, run heads, relation heads, relation rows. That is
 * the single lock order of a publication; a read the plan does not cover is a late lock.
 */

#include "transition_validator.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::detail::transition {

enum class LockMode : std::uint8_t { Share, Update };

struct StreamLock {
    std::string id;
    LockMode    mode = LockMode::Share;
    bool        operator==(const StreamLock&) const = default;
};

struct PublicationLockPlan {
    /// Group 1: lineage heads. Every vector is sorted ascending and free of duplicates.
    std::vector<std::string> lineage_ids;
    /// Group 2: run heads (each with its execution lease and lineage association).
    std::vector<std::string> run_ids;
    /// Group 3a: relation heads, by the logical id of the parent.
    std::vector<std::string> relation_parent_ids;
    /// Group 3b: relation rows, by parent and child.
    std::vector<std::pair<std::string, std::string>> relation_rows;

    /// Slice 11 typed per-stream lock modes, sorted ascending by id (`Share + Update -> Update`).
    std::vector<StreamLock>                         lineage_locks;
    std::vector<StreamLock>                         run_locks;
    std::vector<StreamLock>                         relation_locks;
    /// Generation `(lineage_id, generation_ordinal)` whose owning run must be locked `Share` in Group 2 after Group 1.
    std::vector<std::pair<std::string, std::uint64_t>> generation_runs;
    bool                                               needs_active_generation_runs = false;
    bool                                               needs_source_logical_run     = false;
    bool                                               needs_lineage_resolution     = false;
};

namespace plan_detail {

template <typename T>
void sort_unique(std::vector<T>& values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
}

inline void sort_merge_locks(std::vector<StreamLock>& locks) {
    std::sort(locks.begin(), locks.end(), [](const StreamLock& a, const StreamLock& b) {
        if (a.id != b.id) return a.id < b.id;
        return static_cast<std::uint8_t>(a.mode) > static_cast<std::uint8_t>(b.mode);
    });
    std::vector<StreamLock> merged;
    merged.reserve(locks.size());
    for (auto& lock : locks) {
        if (lock.id.empty()) continue;
        if (!merged.empty() && merged.back().id == lock.id) {
            if (lock.mode == LockMode::Update) merged.back().mode = LockMode::Update;
        } else {
            merged.push_back(std::move(lock));
        }
    }
    locks = std::move(merged);
}

inline void add_lock(std::vector<StreamLock>& locks, std::string_view id, LockMode mode) {
    if (!id.empty()) locks.push_back(StreamLock{std::string(id), mode});
}

inline void add_id_and_lock(std::vector<std::string>& ids, std::vector<StreamLock>& locks, std::string_view id,
                            LockMode mode) {
    if (id.empty()) return;
    ids.emplace_back(id);
    locks.push_back(StreamLock{std::string(id), mode});
}

}  // namespace plan_detail

/**
 * The rows the validator reads for `request` under a lock, from the typed parts of the publication only: its own run
 * and lineage, the fork and replay source lineages, and the parent and child that a relation part names.
 */
inline PublicationLockPlan plan_publication_locks(const TransitionRequest& request) {
    const auto&            publication = request.publication;
    const std::string_view owner       = request.owner_scope;
    PublicationLockPlan    plan;

    if (publication.run_lineage) {
        plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks, publication.run_lineage->lineage_id(),
                                     LockMode::Update);
        if (publication.run_generation) {
            plan.needs_active_generation_runs = true;
            if (publication.run_generation->generation() > 1 ||
                publication.run_generation->graph_migration_receipt().has_value() ||
                publication.run_generation->runtime_state_transfer_receipt().has_value() ||
                publication.migration_plan.has_value()) {
                plan.needs_source_logical_run = true;
            }
        }
    }
    if (publication.fork_source_lineage) {
        plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks,
                                     publication.fork_source_lineage->lineage_id(), LockMode::Update);
        plan.needs_active_generation_runs = true;
    }
    if (publication.recorded_replay_source_lineage) {
        plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks,
                                     publication.recorded_replay_source_lineage->lineage_id(), LockMode::Update);
    }

    plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks, publication.run_record.run_id(), LockMode::Update);
    if (publication.recorded_replay_source) {
        plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks, publication.recorded_replay_source->run_id,
                                     LockMode::Share);
    }
    plan_detail::add_id_and_lock(plan.relation_parent_ids, plan.relation_locks,
                                 publication.run_record.logical_run_id(),
                                 is_final(publication.run_record.continuation().state) ? LockMode::Update
                                                                                      : LockMode::Share);
    if (publication.run_record.run_id() != publication.run_record.logical_run_id()) {
        plan_detail::add_id_and_lock(plan.relation_parent_ids, plan.relation_locks, publication.run_record.run_id(),
                                     LockMode::Share);
    }

    if (publication.child_relations) {
        if (const auto& spawn = publication.child_relations->spawn) {
            const std::string parent_lineage = program_run_lineage_id(owner, spawn->parent_run_id);
            plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks, parent_lineage, LockMode::Share);
            plan.needs_active_generation_runs = true;
            plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks, spawn->parent_run_id, LockMode::Share);
            plan_detail::add_id_and_lock(plan.relation_parent_ids, plan.relation_locks, spawn->parent_run_id,
                                         LockMode::Update);
            plan.relation_rows.emplace_back(spawn->parent_run_id, spawn->child.child_run_id);
        }
        if (const auto& completion = publication.child_relations->completion) {
            const std::string parent_lineage = program_run_lineage_id(owner, completion->parent_run_id);
            plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks, parent_lineage, LockMode::Share);
            plan.needs_active_generation_runs = true;
            if (completion->child.terminal_generation != 0) {
                const std::string child_lineage = program_run_lineage_id(owner, completion->child.child_run_id);
                plan_detail::add_id_and_lock(plan.lineage_ids, plan.lineage_locks, child_lineage, LockMode::Share);
                plan.generation_runs.emplace_back(child_lineage, completion->child.terminal_generation);
            }
            plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks, completion->parent_run_id, LockMode::Share);
            plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks, completion->child.child_run_id, LockMode::Share);
            if (completion->child.terminal_result) {
                plan_detail::add_id_and_lock(plan.run_ids, plan.run_locks,
                                             completion->child.terminal_result->run_id(), LockMode::Share);
            }
            plan_detail::add_id_and_lock(plan.relation_parent_ids, plan.relation_locks, completion->parent_run_id,
                                         LockMode::Update);
            plan.relation_rows.emplace_back(completion->parent_run_id, completion->child.child_run_id);
        }
    }

    plan_detail::sort_unique(plan.lineage_ids);
    plan_detail::sort_unique(plan.run_ids);
    plan_detail::sort_unique(plan.relation_parent_ids);
    plan_detail::sort_unique(plan.relation_rows);
    plan_detail::sort_merge_locks(plan.lineage_locks);
    plan_detail::sort_merge_locks(plan.run_locks);
    plan_detail::sort_merge_locks(plan.relation_locks);
    plan_detail::sort_unique(plan.generation_runs);
    return plan;
}

inline PublicationLockPlan plan_relation_locks(std::string_view owner_scope, std::string_view parent_run_id,
                                               std::string_view child_run_id, std::uint64_t terminal_generation,
                                               std::string_view writer_run_id = {}) {
    PublicationLockPlan plan;
    const std::string   parent_lineage = program_run_lineage_id(owner_scope, parent_run_id);
    plan.lineage_ids.push_back(parent_lineage);
    plan_detail::add_lock(plan.lineage_locks, parent_lineage, LockMode::Share);
    plan.needs_active_generation_runs = true;
    if (!child_run_id.empty() && terminal_generation != 0) {
        const std::string child_lineage = program_run_lineage_id(owner_scope, child_run_id);
        plan.lineage_ids.push_back(child_lineage);
        plan_detail::add_lock(plan.lineage_locks, child_lineage, LockMode::Share);
        plan.generation_runs.emplace_back(child_lineage, terminal_generation);
    }
    if (!parent_run_id.empty()) {
        plan.run_ids.emplace_back(parent_run_id);
        plan_detail::add_lock(plan.run_locks, parent_run_id, LockMode::Share);
        plan.relation_parent_ids.emplace_back(parent_run_id);
        plan_detail::add_lock(plan.relation_locks, parent_run_id, LockMode::Update);
    }
    if (!child_run_id.empty()) {
        plan.run_ids.emplace_back(child_run_id);
        plan_detail::add_lock(plan.run_locks, child_run_id, LockMode::Share);
    }
    if (!writer_run_id.empty()) {
        plan.run_ids.emplace_back(writer_run_id);
        plan_detail::add_lock(plan.run_locks, writer_run_id, LockMode::Share);
    }
    plan_detail::sort_unique(plan.lineage_ids);
    plan_detail::sort_unique(plan.run_ids);
    plan_detail::sort_unique(plan.relation_parent_ids);
    plan_detail::sort_merge_locks(plan.lineage_locks);
    plan_detail::sort_merge_locks(plan.run_locks);
    plan_detail::sort_merge_locks(plan.relation_locks);
    plan_detail::sort_unique(plan.generation_runs);
    return plan;
}

inline PublicationLockPlan plan_takeover_locks(std::string_view run_id) {
    PublicationLockPlan plan;
    plan.needs_lineage_resolution = true;
    if (!run_id.empty()) {
        plan.run_ids.emplace_back(run_id);
        plan_detail::add_lock(plan.run_locks, run_id, LockMode::Update);
    }
    return plan;
}

}  // namespace neograph::program::detail::transition

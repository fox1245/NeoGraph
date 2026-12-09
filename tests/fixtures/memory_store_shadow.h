#pragma once

// The comparison of the two layouts of the in-memory transition store (the typed maps, which answer, and the v3 layout it
// writes beside them), and the check that runs it after every write.
//
// The comparison returns what differs as a list of texts and asserts nothing, so a test can require that a mis-staged
// write is found. Each read of the store's public loads and of the validator's reads is made on both layouts and compared
// by the canonical text of the values; a read that throws on either side is a difference. Subjects (runs, lineages,
// relation parents, children) are named by the caller from typed values, never taken from the stores' joined keys.
//
// The default check (default_shadow_observer) reports every difference as a gtest failure and counts the checks it ran. It
// runs on a store that writes the v3 layout: one built with the option, or any store of a run that declares the check
// (memory_store_shadow_env.cpp).

#include "memory_transition_store_shadow.h"
#include "memory_v3_reads.h"
#include "transition_validator.h"

#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace neograph::program::test_support {

using Differences = std::vector<std::string>;

// ---------------------------------------------------------------------------------------------------------------------
// The text of typed values, so that two values are compared by their canonical form.
// ---------------------------------------------------------------------------------------------------------------------

template <typename T>
std::string canon(const T& value) {
    return value.serialize_canonical();
}
inline std::string canon(const std::string& value) { return value; }
inline std::string canon(const ProgramJavaScriptCommandJournalEntry& value) { return value.id(); }
inline std::string canon(const HookOutboxEntry& value) { return value.id(); }
inline std::string canon(const ProgramChildSynthesisRecord& value) { return value.id(); }
inline std::string canon(const ProgramContextPublication& value) { return value.epoch.id(); }

template <typename T>
std::string text(const std::optional<T>& value) {
    return value ? "some:" + canon(*value) : std::string("none");
}
template <typename T>
std::string text(const std::vector<T>& values) {
    std::string out = "n=" + std::to_string(values.size());
    for (const auto& value : values) {
        out += '|';
        out += canon(value);
    }
    return out;
}

/// Collects differences. `context` is put in front of each.
class Diff {
public:
    explicit Diff(Differences& out) : out_(out) {}
    void set_context(std::string context) { context_ = std::move(context); }

    template <typename A, typename B>
    void same(const A& today, const B& v3, const std::string& what) {
        const std::string x = text(today);
        const std::string y = text(v3);
        if (x != y) out_.push_back(context_ + what + "\n  today: " + x.substr(0, 300) + "\n  v3:    " + y.substr(0, 300));
    }
    void check(bool ok, const std::string& what) {
        if (!ok) out_.push_back(context_ + what);
    }
    /// Runs `body`; a throw is a difference.
    template <typename F>
    void guarded(const std::string& what, F&& body) {
        try {
            body();
        } catch (const std::exception& error) {
            out_.push_back(context_ + what + " threw: " + error.what());
        } catch (...) {
            out_.push_back(context_ + what + " threw a non-standard exception");
        }
    }

private:
    Differences& out_;
    std::string  context_;
};

// ---------------------------------------------------------------------------------------------------------------------
// What to compare.
// ---------------------------------------------------------------------------------------------------------------------

struct ShadowSubjects {
    std::string                                  owner;
    std::set<std::string>                        runs;      // read as runs and as relation parents
    std::set<std::string>                        lineages;
    std::map<std::string, std::set<std::string>> lineage_heads;
    std::set<std::string>                        children;  // child ids whose rows are read under every parent in `runs`
    std::set<std::string>                        effect_ids;
    std::vector<std::pair<std::string, std::uint64_t>> generations;  // read when the reads are not full
    std::set<std::pair<std::string, std::string>>      capsules;     // (source run id, lineage head id), read when not full
    /// The `after` sequences the histories are read at. Empty: derived for each run from its own newest entries.
    std::vector<std::uint64_t> afters;
    /// Also read ids that nothing wrote, to see that both layouts answer absent.
    bool unknown_ids = true;
    /// Read everything. When false (the check every store of a test binary runs after each write), a run is read through its
    /// head (the publication head, the lease, the current run) and the newest events, effects and commands, and the
    /// lineages, relation sets, generations, capsules and effect ids the write names are read; a decode of a stored segment
    /// is the cost, so the reads that only repeat another read of the same segment are left to the full comparison. When
    /// true: every history of a run is read from its start (and the folds over the whole run stream). When false, the events, the
    /// effects and the commands are read from their newest entries, which is what one write can have changed, and a fold
    /// (syntheses, contexts, hooks) is read from the start only when the write carries entries of it.
    bool full_histories = true;
    bool tail_events    = false;
    bool tail_effects   = false;
    bool tail_commands  = false;
    bool full_syntheses = false;
    bool full_contexts  = false;
    bool full_hooks     = false;
    /// The canonical bytes of each run's last published publication, when the caller tracks them; the v3 head must answer
    /// them for the journal id that is the head.
    const std::map<std::string, std::string, std::less<>>* last_bytes = nullptr;
};

inline ShadowSubjects subjects_of(const detail::ShadowWrite& write, bool full_histories) {
    ShadowSubjects subjects;
    subjects.owner        = write.owner;
    subjects.runs         = std::set<std::string>(write.runs.begin(), write.runs.end());
    subjects.lineages     = std::set<std::string>(write.lineages.begin(), write.lineages.end());
    subjects.children     = std::set<std::string>(write.children.begin(), write.children.end());
    subjects.effect_ids   = std::set<std::string>(write.effect_ids.begin(), write.effect_ids.end());
    for (const auto& [lineage, head] : write.lineage_heads) subjects.lineage_heads[lineage].insert(head);
    subjects.generations     = write.generations;
    subjects.capsules        = std::set<std::pair<std::string, std::string>>(write.capsules.begin(), write.capsules.end());
    subjects.unknown_ids     = false;
    subjects.full_histories  = full_histories;
    subjects.tail_events     = write.carries_events;
    subjects.tail_effects    = write.carries_effects;
    subjects.tail_commands   = write.carries_commands;
    subjects.full_syntheses  = write.carries_syntheses;
    subjects.full_contexts   = write.carries_context;
    subjects.full_hooks      = write.carries_hooks;
    return subjects;
}

// What the store's public loads say, as the validator's reads. The oracle for MemoryV3Reads.
class StoreReads final : public detail::transition::TransitionReads {
public:
    StoreReads(const InMemoryProgramTransitionStore& store, std::string owner) : store_(store), owner_(std::move(owner)) {}
    std::optional<GraphMigrationCapsule> graph_migration_capsule(std::string_view run_id, std::string_view head) override {
        return store_.load_graph_migration_capsule_sync(owner_, run_id, head);
    }
    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        for (const auto& entry : store_.load_effects_sync(owner_, run_id, 0)) {
            if (entry.effect().effect_id() == effect_id) return true;
        }
        return false;
    }
    detail::transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>> command_log(std::string_view run_id) override {
        return detail::transition::Borrowed<std::vector<ProgramJavaScriptCommandJournalEntry>>(
            store_.load_javascript_commands_sync(owner_, run_id, 0));
    }
    std::optional<ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        const auto head = store_.load_command_publication_head_sync(owner_, run_id);
        if (!head) return std::nullopt;
        return head->latest_command;
    }
    std::optional<ProgramRunRecord> run_record(std::string_view run_id, Lock) override { return store_.load_sync(owner_, run_id); }
    std::optional<ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock) override {
        return store_.load_lineage_sync(owner_, lineage_id);
    }
    std::optional<ProgramRunGeneration> generation(std::string_view lineage_id, std::uint64_t ordinal) override {
        return store_.load_generation_sync(owner_, lineage_id, ordinal);
    }
    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto lineage = store_.load_run_lineage_sync(owner_, run_id);
        if (!lineage) return std::nullopt;
        return lineage->lineage_id();
    }
    detail::transition::Borrowed<std::vector<ProgramContextPublication>> context_history(std::string_view run_id) override {
        return detail::transition::Borrowed<std::vector<ProgramContextPublication>>(
            store_.load_context_publications_sync(owner_, run_id, 0));
    }
    detail::transition::Borrowed<std::vector<ProgramChildSynthesisRecord>> synthesis_heads(std::string_view run_id) override {
        return detail::transition::Borrowed<std::vector<ProgramChildSynthesisRecord>>(store_.load_child_syntheses_sync(owner_, run_id));
    }
    detail::transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view run_id, const ProgramRunRecord&) override {
        return detail::transition::Borrowed<std::vector<HookOutboxEntry>>(store_.load_hook_outbox_entries_sync(owner_, run_id));
    }
    std::optional<ProgramJournalRecord> journal_record(std::string_view run_id, Lock) override {
        return store_.latest_sync(owner_, run_id);
    }
    std::optional<ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock) override {
        return store_.load_child_relation_head_sync(owner_, parent_run_id);
    }
    std::optional<ProgramChildRelation> relation_row(std::string_view parent_run_id, std::string_view child_run_id, Lock) override {
        return store_.load_child_relation_sync(owner_, parent_run_id, child_run_id);
    }

private:
    const InMemoryProgramTransitionStore& store_;
    std::string                           owner_;
};

// ---------------------------------------------------------------------------------------------------------------------
// The comparisons.
// ---------------------------------------------------------------------------------------------------------------------

/// The `after` sequences to read a run's histories at: the fixed ones, or 0, 1 and the newest entry's sequence and the one
/// below it, for the events, the effects and the commands.
inline std::vector<std::uint64_t> afters_for(const InMemoryProgramTransitionStore& today, const ShadowSubjects& subjects,
                                             const std::string& run_id) {
    if (!subjects.afters.empty()) return subjects.afters;
    std::set<std::uint64_t> out;
    if (subjects.full_histories) out = {0, 1};
    const auto add = [&](std::uint64_t newest) {
        out.insert(newest);
        if (newest > 0) out.insert(newest - 1);
    };
    if (subjects.full_histories || subjects.tail_events) {
        const auto events = today.load_events_sync(subjects.owner, run_id, 0);
        if (!events.empty()) add(events.back().sequence);
    }
    if (subjects.full_histories || subjects.tail_effects) {
        const auto effects = today.load_effects_sync(subjects.owner, run_id, 0);
        if (!effects.empty()) add(effects.back().sequence());
    }
    if (subjects.full_histories || subjects.tail_commands) {
        const auto commands = today.load_javascript_commands_sync(subjects.owner, run_id, 0);
        if (!commands.empty()) add(commands.back().sequence());
    }
    return std::vector<std::uint64_t>(out.begin(), out.end());
}

inline void compare_public_reads(const InMemoryProgramTransitionStore& today, const detail::memory_v3::MemoryV3Storage& storage,
                                 const ShadowSubjects& subjects, Differences& found) {
    using detail::memory_v3::MemoryV3Reader;
    Diff                diff(found);
    MemoryV3Reader      reader(storage);
    const std::string&  o = subjects.owner;
    std::set<std::string> run_ids = subjects.runs;
    if (subjects.unknown_ids) {
        run_ids.insert("no-such-run");
        run_ids.insert("");
    }
    std::set<std::string> kids = subjects.children;
    kids.insert(subjects.runs.begin(), subjects.runs.end());
    if (subjects.unknown_ids) kids.insert("no-such-child");
    for (const std::string& r : run_ids) {
        diff.set_context("run '" + r + "': ");
        diff.guarded("public reads of the run", [&] {
            if (subjects.full_histories) {
                diff.same(today.load_sync(o, r), reader.run(o, r), "load");
                diff.same(today.latest_sync(o, r), reader.latest(o, r), "latest");
            }
            {
                const auto x = today.load_run_publication_head_sync(o, r);
                const auto y = reader.run_publication_head(o, r);
                diff.check(x.has_value() == y.has_value(), "run publication head presence");
                if (x && y) {
                    diff.same(std::optional<ProgramRunRecord>(x->run_record), std::optional<ProgramRunRecord>(y->run_record),
                              "run publication head run");
                    diff.same(std::optional<ProgramJournalRecord>(x->journal_record),
                              std::optional<ProgramJournalRecord>(y->journal_record), "run publication head journal");
                }
            }
            if (subjects.full_histories) {
                const auto x = today.load_command_publication_head_sync(o, r);
                const auto y = reader.command_publication_head(o, r);
                diff.check(x.has_value() == y.has_value(), "command publication head presence");
                if (x && y) {
                    diff.same(std::optional<ProgramRunRecord>(x->run_record), std::optional<ProgramRunRecord>(y->run_record),
                              "command head run");
                    diff.same(x->latest_command, y->latest_command, "command head latest command");
                }
            }
            for (const std::uint64_t after : afters_for(today, subjects, r)) {
                const std::string at = " after " + std::to_string(after);
                if (subjects.full_histories || subjects.tail_events) {
                    diff.same(today.load_events_sync(o, r, after), reader.events(o, r, after), "events" + at);
                }
                if (subjects.full_histories || subjects.tail_effects) {
                    diff.same(today.load_effects_sync(o, r, after), reader.effects(o, r, after), "effects" + at);
                }
                if (subjects.full_histories || subjects.tail_commands) {
                    diff.same(today.load_javascript_commands_sync(o, r, after), reader.javascript_commands(o, r, after),
                              "commands" + at);
                }
                if (subjects.full_histories) {
                    diff.same(today.load_context_publications_sync(o, r, after), reader.context_publications(o, r, after),
                              "contexts" + at);
                }
            }
            if (subjects.full_histories || subjects.full_syntheses) {
                diff.same(today.load_child_syntheses_sync(o, r), reader.child_syntheses(o, r), "syntheses");
            }
            if (subjects.full_histories || subjects.full_hooks) {
                diff.same(today.load_hook_outbox_entries_sync(o, r), reader.hook_outbox_entries(o, r), "hooks");
            }
            if (!subjects.full_histories && subjects.full_contexts) {
                diff.same(today.load_context_publications_sync(o, r, 0), reader.context_publications(o, r, 0), "contexts");
            }
            if (subjects.full_histories) {
                diff.same(today.load_migration_plan_sync(o, r), reader.migration_plan(o, r), "migration plan");
                diff.same(today.load_run_lineage_sync(o, r), reader.run_lineage(o, r), "run lineage");
            }
            diff.same(today.load_execution_lease_sync(o, r), reader.execution_lease(o, r), "execution lease");
            diff.same(today.load_child_relation_head_sync(o, r), reader.child_relation_head(o, r), "relation head");
            diff.same(today.load_child_relations_sync(o, r, false), reader.child_relations(o, r, false), "relation rows");
            diff.same(today.load_child_relations_sync(o, r, true), reader.child_relations(o, r, true), "open relation rows");
            for (const std::string& c : kids) {
                diff.same(today.load_child_relation_sync(o, r, c), reader.child_relation(o, r, c), "relation row of " + c);
            }

            // The run head the validator takes.
            const auto latest = today.latest_sync(o, r);
            const auto at_head = subjects.full_histories ? reader.current_run(o, r, latest ? latest->id : std::string("none"), true)
                                                         : std::nullopt;
            if (subjects.full_histories) diff.check(at_head.has_value() == latest.has_value(), "current run presence");
            if (at_head && latest) {
                if (subjects.last_bytes) {
                    const auto found_bytes = subjects.last_bytes->find(r);
                    diff.check(at_head->last_publication_bytes ==
                                   (found_bytes == subjects.last_bytes->end() ? std::string() : found_bytes->second),
                               "the head's publication bytes");
                }
                diff.same(today.load_execution_lease_sync(o, r), at_head->lease, "current run lease");
                diff.same(today.load_migration_plan_sync(o, r), at_head->migration_plan, "current run migration plan");
                diff.same(today.load_sync(o, r), std::optional<ProgramRunRecord>(at_head->run_record), "current run record");
                diff.same(latest, std::optional<ProgramJournalRecord>(at_head->journal_record), "current run journal");
            }
            if (subjects.full_histories) {
                const auto elsewhere = reader.current_run(o, r, "not-the-head", true);
                diff.check(elsewhere.has_value() == latest.has_value(), "current run presence for another journal id");
                if (elsewhere) diff.check(elsewhere->last_publication_bytes.empty(), "bytes for a journal id that is not the head");
            }
        });
    }
    std::set<std::string> lineage_ids = subjects.lineages;
    if (subjects.unknown_ids) lineage_ids.insert("no-such-lineage");
    for (const std::string& l : lineage_ids) {
        diff.set_context("lineage '" + l + "': ");
        diff.guarded("public reads of the lineage", [&] {
            diff.same(today.load_lineage_sync(o, l), reader.lineage(o, l), "lineage");
            std::set<std::string> heads;
            const auto            known = subjects.lineage_heads.find(l);
            if (known != subjects.lineage_heads.end()) heads = known->second;
            if (subjects.unknown_ids) heads.insert("sha256:not-a-head");
            for (const std::string& h : heads) diff.same(today.load_lineage_head_sync(o, l, h), reader.lineage_head(o, l, h), "lineage head " + h);
            std::set<std::uint64_t> generations;
            if (subjects.full_histories) {
                for (std::uint64_t g = 0; g <= 4; ++g) generations.insert(g);
            } else {
                for (const auto& [lineage, g] : subjects.generations) {
                    if (lineage == l) generations.insert(g);
                }
            }
            for (const std::uint64_t g : generations) {
                diff.same(today.load_generation_sync(o, l, g), reader.generation(o, l, g), "generation " + std::to_string(g));
                diff.same(today.load_generation_initial_publication_sync(o, l, g), reader.generation_initial_publication(o, l, g),
                          "generation initial publication " + std::to_string(g));
            }
        });
    }
    if (!subjects.full_histories) {
        for (const auto& [run, head] : subjects.capsules) {
            diff.set_context("capsule of '" + run + "': ");
            diff.guarded("the capsule", [&] {
                diff.same(today.load_graph_migration_capsule_sync(o, run, head), reader.graph_migration_capsule(o, run, head), "capsule");
            });
        }
    }
    diff.set_context("");
    if (subjects.unknown_ids) {
        diff.check(!reader.run("other-owner", "run-1").has_value(), "a run of another owner reads as absent");
        diff.check(reader.events("other-owner", "run-1", 0).empty(), "the events of a run of another owner read as empty");
    }
}

// Every method of the validator's reads against the adapter over the store's loads.
inline void compare_validator_reads(const InMemoryProgramTransitionStore& today, const detail::memory_v3::MemoryV3Storage& storage,
                                    const ShadowSubjects& subjects, Differences& found) {
    using detail::memory_v3::MemoryV3Reads;
    using Lock = detail::transition::TransitionReads::Lock;
    Diff          diff(found);
    MemoryV3Reads v(storage, subjects.owner);
    StoreReads    s(today, subjects.owner);
    std::set<std::string> run_ids = subjects.runs;
    if (subjects.unknown_ids) run_ids.insert("no-such-run");
    std::set<std::string> kids = subjects.children;
    kids.insert(subjects.runs.begin(), subjects.runs.end());
    if (subjects.unknown_ids) kids.insert("no-such-child");
    std::set<std::string> effect_ids = subjects.effect_ids;
    if (subjects.unknown_ids) effect_ids.insert("effect-never-published");
    for (const std::string& r : run_ids) {
        diff.set_context("validator reads of run '" + r + "': ");
        diff.guarded("validator reads of the run", [&] {
            if (subjects.full_histories) {
                diff.same(s.run_record(r, Lock::None), v.run_record(r, Lock::None), "run_record");
                diff.same(s.journal_record(r, Lock::None), v.journal_record(r, Lock::None), "journal_record");
                diff.same(s.latest_command(r), v.latest_command(r), "latest_command");
                diff.same(s.run_lineage_id(r), v.run_lineage_id(r), "run_lineage_id");
            }
            if (subjects.full_histories) diff.same(s.command_log(r).get(), v.command_log(r).get(), "command_log");
            if (subjects.full_histories || subjects.full_contexts) {
                diff.same(s.context_history(r).get(), v.context_history(r).get(), "context_history");
                diff.check(v.context_history_is_intact(v.context_history(r).get()), "context_history_is_intact");
            }
            if (subjects.full_histories || subjects.full_syntheses) {
                diff.same(s.synthesis_heads(r).get(), v.synthesis_heads(r).get(), "synthesis_heads");
            }
            if (subjects.full_histories || subjects.full_hooks) {
                const auto record = today.load_sync(subjects.owner, r);
                if (record) diff.same(s.hook_heads(r, *record).get(), v.hook_heads(r, *record).get(), "hook_heads");
            }
            for (const std::string& e : effect_ids) {
                diff.check(s.effect_id_published(r, e) == v.effect_id_published(r, e), "effect_id_published " + e);
            }
            diff.same(s.relation_head(r, Lock::None), v.relation_head(r, Lock::None), "relation_head");
            for (const std::string& c : kids) {
                diff.same(s.relation_row(r, c, Lock::None), v.relation_row(r, c, Lock::None), "relation_row " + c);
            }
            if (subjects.full_histories) {
                for (const auto& [lineage, heads] : subjects.lineage_heads) {
                    (void)lineage;
                    for (const std::string& h : heads) {
                        diff.same(s.graph_migration_capsule(r, h), v.graph_migration_capsule(r, h), "graph_migration_capsule");
                    }
                }
            }
        });
    }
    std::set<std::string> lineage_ids = subjects.lineages;
    if (subjects.unknown_ids) lineage_ids.insert("no-such-lineage");
    for (const std::string& l : lineage_ids) {
        diff.set_context("validator reads of lineage '" + l + "': ");
        diff.guarded("validator reads of the lineage", [&] {
            diff.same(s.lineage_head(l, Lock::None), v.lineage_head(l, Lock::None), "lineage_head");
            if (subjects.full_histories) {
                for (std::uint64_t g = 0; g <= 4; ++g) diff.same(s.generation(l, g), v.generation(l, g), "generation " + std::to_string(g));
            }
        });
    }
}

/// The columns of the v3 refs against the typed values they stand for: a run ref's sequence, fence, head id, lease id and
/// lease segment, and latest-command column; a relation ref's epoch and head id; a lineage ref's head id.
inline void compare_columns(const InMemoryProgramTransitionStore& today, const detail::memory_v3::MemoryV3Storage& storage,
                            const ShadowSubjects& subjects, Differences& found) {
    using detail::memory_v3::RelationSubject;
    Diff                diff(found);
    const auto&         layout = storage.layout();
    const std::string&  o      = subjects.owner;
    const auto          owner_ordinal = layout.find_owner(o);
    for (const std::string& r : subjects.runs) {
        diff.set_context("columns of run '" + r + "': ");
        diff.guarded("the ref columns of the run", [&] {
            const auto run    = today.load_sync(o, r);
            const auto latest = today.latest_sync(o, r);
            const std::optional<std::uint64_t> run_ordinal = owner_ordinal ? layout.find_run(*owner_ordinal, r) : std::nullopt;
            const auto ref = run_ordinal ? layout.run_ref(*run_ordinal) : std::nullopt;
            diff.check(run.has_value() == ref.has_value(), "the run ref exists exactly when the run does");
            if (run && ref && latest) {
                diff.check(ref->fence == run->continuation().fence, "the ref's fence is the run's");
                diff.check(ref->head_id == latest->id, "the ref's head id is the journal head");
                diff.check(ref->sequence == latest->sequence, "the ref's sequence is the journal's");
                const auto lease = today.load_execution_lease_sync(o, r);
                diff.check(ref->lease_id == (lease ? std::optional<std::string>(lease->id()) : std::nullopt),
                           "the ref's lease id is the typed lease's");
                diff.check(ref->lease_id.has_value() == ref->lease_segment_sequence.has_value(),
                           "the lease columns are set together");
                if (ref->lease_segment_sequence) {
                    diff.check(*ref->lease_segment_sequence >= 1 && *ref->lease_segment_sequence <= ref->sequence,
                               "the lease segment is a segment of the run");
                }
                const auto commands = today.load_javascript_commands_sync(o, r, 0);
                diff.check(ref->latest_command_sequence.has_value() == !commands.empty(),
                           "the latest-command column is set exactly when the run has a command");
                if (ref->latest_command_sequence) diff.check(*ref->latest_command_sequence <= ref->sequence, "the command segment is a segment of the run");
            }
            const auto head = today.load_child_relation_head_sync(o, r);
            const auto relation_ref = run_ordinal ? layout.relation_ref(RelationSubject{*run_ordinal}) : std::nullopt;
            diff.check(head.has_value() == relation_ref.has_value(), "the relation ref exists exactly when the relation head does");
            if (head && relation_ref) {
                diff.check(relation_ref->sequence == head->epoch(), "the relation ref's sequence is the head's epoch");
                diff.check(relation_ref->head_id == head->id(), "the relation ref's head id is the head's");
            }
        });
    }
    for (const std::string& l : subjects.lineages) {
        diff.set_context("columns of lineage '" + l + "': ");
        diff.guarded("the ref columns of the lineage", [&] {
            const auto head = today.load_lineage_sync(o, l);
            const std::optional<std::uint64_t> ordinal = owner_ordinal ? layout.find_lineage(*owner_ordinal, l) : std::nullopt;
            const auto ref = ordinal ? layout.lineage_ref(*ordinal) : std::nullopt;
            diff.check(head.has_value() == ref.has_value(), "the lineage ref exists exactly when the lineage does");
            if (head && ref) diff.check(ref->head_id == head->id(), "the lineage ref's head id is the head's");
        });
    }
}

inline Differences compare_subjects(const InMemoryProgramTransitionStore& today, const detail::memory_v3::MemoryV3Storage& storage,
                                    const ShadowSubjects& subjects) {
    Differences found;
    compare_public_reads(today, storage, subjects, found);
    compare_validator_reads(today, storage, subjects, found);
    compare_columns(today, storage, subjects, found);
    return found;
}

inline const char* kind_name(detail::ShadowWrite::Kind kind) {
    switch (kind) {
    case detail::ShadowWrite::Kind::Publication: return "publication";
    case detail::ShadowWrite::Kind::Takeover: return "takeover";
    case detail::ShadowWrite::Kind::RelationInsert: return "relation insert";
    case detail::ShadowWrite::Kind::RelationUpdate: return "relation update";
    }
    return "write";
}

/// What differs between the two layouts for the subjects of one write.
inline Differences compare_after_write(const InMemoryProgramTransitionStore& today, const detail::memory_v3::MemoryV3Storage& storage,
                                       const detail::ShadowWrite& write, bool full_histories = true) {
    Differences found = compare_subjects(today, storage, subjects_of(write, full_histories));
    for (auto& entry : found) entry = std::string("after a ") + kind_name(write.kind) + (write.threw ? " that threw: " : ": ") + entry;
    return found;
}

/// The public reads of the subjects as one text: what a store holds, as a caller can see it.
inline std::string fingerprint(const InMemoryProgramTransitionStore& store, const ShadowSubjects& subjects) {
    const std::string& o = subjects.owner;
    std::string        out;
    for (const std::string& r : subjects.runs) {
        out += "|" + r + ":" + text(store.load_sync(o, r)) + text(store.latest_sync(o, r)) + text(store.load_events_sync(o, r, 0)) +
               text(store.load_effects_sync(o, r, 0)) + text(store.load_javascript_commands_sync(o, r, 0)) +
               text(store.load_execution_lease_sync(o, r)) + text(store.load_child_relation_head_sync(o, r)) +
               text(store.load_child_relations_sync(o, r, false)) + text(store.load_run_lineage_sync(o, r));
    }
    for (const std::string& l : subjects.lineages) out += "|lineage " + l + ":" + text(store.load_lineage_sync(o, l));
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// The default check.
// ---------------------------------------------------------------------------------------------------------------------

struct ShadowStats {
    std::atomic<std::size_t> checks{0};
    std::atomic<std::size_t> differences{0};
};
inline ShadowStats& shadow_stats() {
    static ShadowStats stats;
    return stats;
}

/// What the writes a check saw carried and how they ended, counted from the typed fields of ShadowWrite and its answer. Every
/// counter named `<shape>` counts the writes that carried the shape, whatever their answer; `<shape>.published` counts those
/// whose answer is Published. One instance per process (shadow_counters()).
class ShadowCounters {
public:
    void note(const detail::ShadowWrite& write) {
        using Kind = detail::ShadowWrite::Kind;
        std::vector<std::string> shapes;
        switch (write.kind) {
        case Kind::Publication: shapes.emplace_back("kind.publication"); break;
        case Kind::Takeover: shapes.emplace_back("kind.takeover"); break;
        case Kind::RelationInsert: shapes.emplace_back("kind.relation_insert"); break;
        case Kind::RelationUpdate: shapes.emplace_back("kind.relation_update"); break;
        }
        std::string answer = "answer.threw";
        bool        published = false;
        if (write.publish_result) {
            switch (*write.publish_result) {
            case ProgramTransitionPublishResult::Published: answer = "answer.published"; published = true; break;
            case ProgramTransitionPublishResult::AlreadyPresent: answer = "answer.already_present"; break;
            case ProgramTransitionPublishResult::Conflict: answer = "answer.conflict"; break;
            case ProgramTransitionPublishResult::Stale: answer = "answer.stale"; break;
            case ProgramTransitionPublishResult::Unknown: answer = "answer.unknown"; break;
            case ProgramTransitionPublishResult::Collected: answer = "answer.collected"; break;
            case ProgramTransitionPublishResult::RetryableConflict: answer = "answer.retryable_conflict"; break;
            }
        } else if (write.relation_status) {
            switch (*write.relation_status) {
            case ProgramChildRelationStatus::Applied: answer = "answer.relation_applied"; published = true; break;
            case ProgramChildRelationStatus::AlreadyPresent: answer = "answer.relation_already_present"; break;
            case ProgramChildRelationStatus::Refused: answer = "answer.relation_refused"; break;
            }
        } else if (!write.threw) {
            answer = "answer.none";
        }
        std::lock_guard lock(mutex_);
        ++counts_[answer];
        for (const std::string& shape : shapes) ++counts_[shape];
        const auto count_shape = [&](const std::string& shape) {
            ++counts_["shape." + shape];
            if (published) ++counts_["shape." + shape + ".published"];
        };
        if (write.kind == Kind::Publication) {
            if (!write.capsules.empty()) count_shape("capsule");
            for (const auto& generation : write.generations) {
                count_shape(generation.second == 1 ? "generation_first" : "generation_successor");
            }
            if (write.has_fork_source) count_shape("fork_source_lineage");
            if (write.has_replay_source) count_shape("replay_source_lineage");
            if (write.carries_syntheses) count_shape("synthesis_records");
            if (write.ends_the_run && write.has_run_lineage) count_shape("terminal_publication_of_a_lineage_run");
            if (write.has_run_lineage) count_shape("run_lineage_head");
            if (!write.expected_lease_id && write.next_lease_id) count_shape("lease_taken");
            if (write.expected_lease_id && write.next_lease_id) {
                count_shape(*write.expected_lease_id == *write.next_lease_id ? "lease_kept" : "lease_replaced");
            }
            if (write.expected_lease_id && !write.next_lease_id) count_shape("lease_released");
        }
    }
    [[nodiscard]] std::map<std::string, std::size_t> snapshot() const {
        std::lock_guard lock(mutex_);
        return counts_;
    }

private:
    mutable std::mutex                 mutex_;
    std::map<std::string, std::size_t> counts_;
};
inline ShadowCounters& shadow_counters() {
    static ShadowCounters counters;
    return counters;
}

/// A check that reports every difference as a gtest failure, counts itself and the writes it saw. `full_histories` is the
/// depth of the comparison (see ShadowSubjects). It never throws.
inline detail::ShadowObserver default_shadow_observer(bool full_histories = false) {
    return [full_histories](const InMemoryProgramTransitionStore& store, const detail::memory_v3::MemoryV3Storage& storage,
                            const detail::ShadowWrite& write) noexcept {
        Differences found;
        try {
            found = compare_after_write(store, storage, write, full_histories);
        } catch (const std::exception& error) {
            found.push_back(std::string("the comparison threw: ") + error.what());
        } catch (...) {
            found.push_back("the comparison threw a non-standard exception");
        }
        try {
            shadow_counters().note(write);
        } catch (...) {
        }
        shadow_stats().checks.fetch_add(1);
        shadow_stats().differences.fetch_add(found.size());
        for (const std::string& entry : found) ADD_FAILURE() << "memory store shadow check: " << entry;
    };
}

}  // namespace neograph::program::test_support

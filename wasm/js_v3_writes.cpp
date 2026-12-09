#include "js_v3_writes.h"

#include "js_v3_internal.h"
#include "js_v3_reads.h"

#include <neograph/json.h>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neograph::wasm {
namespace {

using namespace detail;

inline constexpr std::size_t kMaxCommitRetries = 128;

// ---------------------------------------------------------------------------------------------------------------------
// Demand-driven v2 prefetch cache (used during mixed v2 -> v3 write validation & seeding).
// ---------------------------------------------------------------------------------------------------------------------

enum class V2DemandKind : std::uint8_t {
    RunPubHead,
    Lease,
    MigrationPlan,
    Lineage,
    RunLineage,
    Generation,
    Contexts,
    Syntheses,
    Hooks,
    Commands,
    Effects,
    Capsule,
    RelationHead,
    RelationRow,
};

struct V2DemandKey {
    V2DemandKind  kind = V2DemandKind::RunPubHead;
    std::string   s1;
    std::string   s2;
    std::uint64_t u1 = 0;

    auto operator<=>(const V2DemandKey&) const = default;
};

class V2PrefetchCache final {
public:
    explicit V2PrefetchCache(std::string owner) : owner_(std::move(owner)) {}

    [[nodiscard]] bool has_pending() const noexcept { return !pending_.empty(); }

    void clear_pending() noexcept {
        pending_.clear();
        pending_seen_.clear();
    }

    void reset_all() noexcept {
        run_pub_head_.clear();
        lease_.clear();
        migration_plan_.clear();
        lineage_.clear();
        run_lineage_.clear();
        generations_.clear();
        contexts_.clear();
        syntheses_.clear();
        hooks_.clear();
        commands_.clear();
        effects_.clear();
        capsule_.clear();
        rel_head_.clear();
        rel_row_.clear();
        clear_pending();
    }

    [[nodiscard]] const std::optional<program::ProgramRunPublicationHead>& run_pub_head(std::string_view run_id) {
        const auto it = run_pub_head_.find(run_id);
        if (it != run_pub_head_.end()) return it->second;
        demand(V2DemandKind::RunPubHead, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramExecutionLease>& lease(std::string_view run_id) {
        const auto it = lease_.find(run_id);
        if (it != lease_.end()) return it->second;
        demand(V2DemandKind::Lease, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::MigrationPlan>& migration_plan(std::string_view run_id) {
        const auto it = migration_plan_.find(run_id);
        if (it != migration_plan_.end()) return it->second;
        demand(V2DemandKind::MigrationPlan, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramRunLineage>& lineage(std::string_view lineage_id) {
        const auto it = lineage_.find(lineage_id);
        if (it != lineage_.end()) return it->second;
        demand(V2DemandKind::Lineage, std::string(lineage_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramRunLineage>& run_lineage(std::string_view run_id) {
        const auto it = run_lineage_.find(run_id);
        if (it != run_lineage_.end()) return it->second;
        demand(V2DemandKind::RunLineage, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramRunGeneration>& generation(std::string_view lineage_id,
                                                                                 std::uint64_t    ordinal) {
        const auto key = std::make_pair(std::string(lineage_id), ordinal);
        const auto it  = generations_.find(key);
        if (it != generations_.end()) return it->second;
        demand(V2DemandKind::Generation, std::string(lineage_id), {}, ordinal);
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::vector<program::ProgramContextPublication>& contexts(std::string_view run_id) {
        const auto it = contexts_.find(run_id);
        if (it != contexts_.end()) return it->second;
        demand(V2DemandKind::Contexts, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::vector<program::ProgramChildSynthesisRecord>& syntheses(std::string_view run_id) {
        const auto it = syntheses_.find(run_id);
        if (it != syntheses_.end()) return it->second;
        demand(V2DemandKind::Syntheses, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::vector<HookOutboxEntry>& hooks(std::string_view run_id) {
        const auto it = hooks_.find(run_id);
        if (it != hooks_.end()) return it->second;
        demand(V2DemandKind::Hooks, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::vector<program::ProgramJavaScriptCommandJournalEntry>& commands(std::string_view run_id) {
        const auto it = commands_.find(run_id);
        if (it != commands_.end()) return it->second;
        demand(V2DemandKind::Commands, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::vector<program::ProgramEffectOutboxEntry>& effects(std::string_view run_id) {
        const auto it = effects_.find(run_id);
        if (it != effects_.end()) return it->second;
        demand(V2DemandKind::Effects, std::string(run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::GraphMigrationCapsule>& capsule(std::string_view run_id,
                                                                               std::string_view head_id) {
        const auto key = std::make_pair(std::string(run_id), std::string(head_id));
        const auto it  = capsule_.find(key);
        if (it != capsule_.end()) return it->second;
        demand(V2DemandKind::Capsule, std::string(run_id), std::string(head_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramChildRelationHead>& relation_head(
        std::string_view parent_run_id) {
        const auto it = rel_head_.find(parent_run_id);
        if (it != rel_head_.end()) return it->second;
        demand(V2DemandKind::RelationHead, std::string(parent_run_id));
        throw NeedAsyncFetch{};
    }

    [[nodiscard]] const std::optional<program::ProgramChildRelation>& relation_row(std::string_view parent_run_id,
                                                                                     std::string_view child_run_id) {
        const auto key = std::make_pair(std::string(parent_run_id), std::string(child_run_id));
        const auto it  = rel_row_.find(key);
        if (it != rel_row_.end()) return it->second;
        demand(V2DemandKind::RelationRow, std::string(parent_run_id), std::string(child_run_id));
        throw NeedAsyncFetch{};
    }

    asio::awaitable<void> fulfill(const JsV2Fallback& v2) {
        pending_seen_.clear();
        auto items = std::exchange(pending_, {});
        for (const auto& q : items) {
            switch (q.kind) {
            case V2DemandKind::RunPubHead: {
                auto head = co_await v2.load_run_publication_head(owner_, q.s1);
                run_pub_head_.insert_or_assign(q.s1, std::move(head));
                break;
            }
            case V2DemandKind::Lease: {
                auto val = co_await v2.load_execution_lease(owner_, q.s1);
                lease_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::MigrationPlan: {
                auto val = co_await v2.load_migration_plan(owner_, q.s1);
                migration_plan_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Lineage: {
                auto val = co_await v2.load_lineage(owner_, q.s1);
                lineage_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::RunLineage: {
                auto val = co_await v2.load_run_lineage(owner_, q.s1);
                run_lineage_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Generation: {
                auto val = co_await v2.load_generation(owner_, q.s1, q.u1);
                generations_.insert_or_assign(std::make_pair(q.s1, q.u1), std::move(val));
                break;
            }
            case V2DemandKind::Contexts: {
                auto val = co_await v2.load_context_publications(owner_, q.s1, 0);
                contexts_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Syntheses: {
                auto val = co_await v2.load_child_syntheses(owner_, q.s1);
                syntheses_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Hooks: {
                auto val = co_await v2.load_hook_outbox_entries(owner_, q.s1);
                hooks_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Commands: {
                auto val = co_await v2.load_javascript_commands(owner_, q.s1, 0);
                commands_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Effects: {
                auto val = co_await v2.load_effects(owner_, q.s1, 0);
                effects_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::Capsule: {
                auto val = co_await v2.load_graph_migration_capsule(owner_, q.s1, q.s2);
                capsule_.insert_or_assign(std::make_pair(q.s1, q.s2), std::move(val));
                break;
            }
            case V2DemandKind::RelationHead: {
                auto val = co_await v2.load_child_relation_head(owner_, q.s1);
                rel_head_.insert_or_assign(q.s1, std::move(val));
                break;
            }
            case V2DemandKind::RelationRow: {
                auto val = co_await v2.load_child_relation(owner_, q.s1, q.s2);
                rel_row_.insert_or_assign(std::make_pair(q.s1, q.s2), std::move(val));
                break;
            }
            }
        }
    }

private:
    void demand(V2DemandKind kind, std::string s1, std::string s2 = {}, std::uint64_t u1 = 0) {
        V2DemandKey k{kind, std::move(s1), std::move(s2), u1};
        if (pending_seen_.insert(k).second) pending_.push_back(std::move(k));
    }

    std::string owner_;

    std::map<std::string, std::optional<program::ProgramRunPublicationHead>, std::less<>>     run_pub_head_;
    std::map<std::string, std::optional<program::ProgramExecutionLease>, std::less<>>         lease_;
    std::map<std::string, std::optional<program::MigrationPlan>, std::less<>>                 migration_plan_;
    std::map<std::string, std::optional<program::ProgramRunLineage>, std::less<>>             lineage_;
    std::map<std::string, std::optional<program::ProgramRunLineage>, std::less<>>             run_lineage_;
    std::map<std::pair<std::string, std::uint64_t>, std::optional<program::ProgramRunGeneration>> generations_;
    std::map<std::string, std::vector<program::ProgramContextPublication>, std::less<>>       contexts_;
    std::map<std::string, std::vector<program::ProgramChildSynthesisRecord>, std::less<>>     syntheses_;
    std::map<std::string, std::vector<HookOutboxEntry>, std::less<>>                          hooks_;
    std::map<std::string, std::vector<program::ProgramJavaScriptCommandJournalEntry>, std::less<>> commands_;
    std::map<std::string, std::vector<program::ProgramEffectOutboxEntry>, std::less<>>        effects_;
    std::map<std::pair<std::string, std::string>, std::optional<program::GraphMigrationCapsule>> capsule_;
    std::map<std::string, std::optional<program::ProgramChildRelationHead>, std::less<>>      rel_head_;
    std::map<std::pair<std::string, std::string>, std::optional<program::ProgramChildRelation>> rel_row_;

    std::vector<V2DemandKey> pending_;
    std::set<V2DemandKey>    pending_seen_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Full read-set claim tracker submitted with CommitBatchReq so the JS host detects concurrent mutations.
// ---------------------------------------------------------------------------------------------------------------------

struct RunClaim {
    bool                             checked_v3              = false;
    std::optional<memory_v3::RefTuple> v3_ref;
    bool                             checked_v2              = false;
    bool                             v2_exists               = false;
    std::string                      v2_journal_head;
    std::uint64_t                    v2_fence                = 0;
    std::optional<std::uint64_t>     writer_fence;
    bool                             checked_run_lineage     = false;
    std::optional<std::string>       expected_run_lineage_id;
};

struct LineageClaim {
    bool                             checked_v3 = false;
    std::optional<memory_v3::RefTuple> v3_ref;
    bool                             checked_v2 = false;
    bool                             v2_exists  = false;
    std::string                      v2_head_id;
};

struct RelationClaim {
    bool                             checked_v3 = false;
    std::optional<memory_v3::RefTuple> v3_ref;
    bool                             checked_v2 = false;
    bool                             v2_exists  = false;
    std::uint64_t                    v2_epoch   = 0;
};

struct ClaimSet {
    std::map<std::string, RunClaim, std::less<>>      runs;
    std::map<std::string, LineageClaim, std::less<>>  lineages;
    std::map<std::string, RelationClaim, std::less<>> relations;

    void clear() noexcept {
        runs.clear();
        lineages.clear();
        relations.clear();
    }
};

// ---------------------------------------------------------------------------------------------------------------------
// Mixed v2 + v3 TransitionReads that populates ClaimSet on every read.
// ---------------------------------------------------------------------------------------------------------------------

class JsV3MixedReads final : public transition::TransitionReads {
public:
    JsV3MixedReads(const JsV3State& state, const LoadedProfiles& loaded, const JsV3LayoutSnapshot& snapshot,
                   std::string_view owner_scope, V2PrefetchCache& v2_cache, ClaimSet& claims)
        : state_(state),
          loaded_(loaded),
          owner_(owner_scope),
          snapshot_(snapshot),
          v2_cache_(v2_cache),
          claims_(claims),
          v3_reads_(state.read_codec_env(loaded), snapshot, owner_scope) {}

    [[nodiscard]] StreamLayout route_run_stream(std::string_view run_id) {
        if (owner_.empty() || run_id.empty()) return StreamLayout::Absent;
        if (!snapshot_.has_cached_owner(owner_)) snapshot_.demand_find_owner(owner_);
        if (state_.has_v2_data && !snapshot_.has_cached_v2_run(owner_, run_id)) {
            snapshot_.demand_has_v2_run(owner_, run_id);
        }
        if (snapshot_.has_pending_demand()) throw NeedAsyncFetch{};
        const bool                       has_v2 = state_.has_v2_data ? snapshot_.has_v2_run(owner_, run_id) : false;
        std::optional<memory_v3::RunRef> ref;
        if (const auto owner_ord = snapshot_.find_owner(owner_)) {
            if (const auto run_ord = snapshot_.find_run(*owner_ord, run_id)) {
                ref = snapshot_.run_ref(*run_ord);
            }
        }
        const StreamLayout layout =
            choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "run", run_id);

        auto& claim      = claims_.runs[std::string(run_id)];
        claim.checked_v3 = true;
        claim.v3_ref     = ref ? std::optional<memory_v3::RefTuple>(
                                     memory_v3::RefTuple{ref->sequence, ref->fence, ref->head_id})
                               : std::nullopt;
        if (state_.has_v2_data) {
            claim.checked_v2 = true;
            claim.v2_exists  = has_v2;
            if (has_v2) {
                const auto& head = v2_cache_.run_pub_head(run_id);
                if (head) {
                    claim.v2_journal_head = head->journal_record.id;
                    claim.v2_fence        = head->run_record.continuation().fence;
                }
            }
        }
        return layout;
    }

    [[nodiscard]] StreamLayout route_lineage_stream(std::string_view lineage_id) {
        if (owner_.empty() || lineage_id.empty()) return StreamLayout::Absent;
        if (!snapshot_.has_cached_owner(owner_)) snapshot_.demand_find_owner(owner_);
        if (state_.has_v2_data && !snapshot_.has_cached_v2_lineage(owner_, lineage_id)) {
            snapshot_.demand_has_v2_lineage(owner_, lineage_id);
        }
        if (snapshot_.has_pending_demand()) throw NeedAsyncFetch{};
        const bool                           has_v2 =
            state_.has_v2_data ? snapshot_.has_v2_lineage(owner_, lineage_id) : false;
        std::optional<memory_v3::LineageRef> ref;
        if (const auto owner_ord = snapshot_.find_owner(owner_)) {
            if (const auto lin_ord = snapshot_.find_lineage(*owner_ord, lineage_id)) {
                ref = snapshot_.lineage_ref(*lin_ord);
            }
        }
        const StreamLayout layout =
            choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "lineage", lineage_id);

        auto& claim      = claims_.lineages[std::string(lineage_id)];
        claim.checked_v3 = true;
        claim.v3_ref     = ref ? std::optional<memory_v3::RefTuple>(memory_v3::RefTuple{ref->sequence, 0, ref->head_id})
                               : std::nullopt;
        if (state_.has_v2_data) {
            claim.checked_v2 = true;
            claim.v2_exists  = has_v2;
            if (has_v2) {
                const auto& lin = v2_cache_.lineage(lineage_id);
                if (lin) claim.v2_head_id = lin->id();
            }
        }
        return layout;
    }

    [[nodiscard]] StreamLayout route_relation_stream(std::string_view parent_run_id) {
        if (owner_.empty() || parent_run_id.empty()) return StreamLayout::Absent;
        if (!snapshot_.has_cached_owner(owner_)) snapshot_.demand_find_owner(owner_);
        if (state_.has_v2_data && !snapshot_.has_cached_v2_relation(owner_, parent_run_id)) {
            snapshot_.demand_has_v2_relation(owner_, parent_run_id);
        }
        if (snapshot_.has_pending_demand()) throw NeedAsyncFetch{};
        const bool                            has_v2 =
            state_.has_v2_data ? snapshot_.has_v2_relation(owner_, parent_run_id) : false;
        std::optional<memory_v3::RelationRef> ref;
        if (const auto owner_ord = snapshot_.find_owner(owner_)) {
            if (const auto parent_ord = snapshot_.find_run(*owner_ord, parent_run_id)) {
                ref = snapshot_.relation_ref(memory_v3::RelationSubject{*parent_ord});
            }
        }
        const StreamLayout layout =
            choose_layout(has_v2, ref.has_value(), ref ? ref->from_v2 : false, "relation", parent_run_id);

        auto& claim      = claims_.relations[std::string(parent_run_id)];
        claim.checked_v3 = true;
        claim.v3_ref     = ref ? std::optional<memory_v3::RefTuple>(memory_v3::RefTuple{ref->sequence, 0, ref->head_id})
                               : std::nullopt;
        if (state_.has_v2_data) {
            claim.checked_v2 = true;
            claim.v2_exists  = has_v2;
            if (has_v2) {
                const auto& rel = v2_cache_.relation_head(parent_run_id);
                if (rel) claim.v2_epoch = rel->epoch();
            }
        }
        return layout;
    }

    void record_writer_fence(std::string_view run_id, std::uint64_t expected_fence) {
        claims_.runs[std::string(run_id)].writer_fence = expected_fence;
    }

    std::optional<program::GraphMigrationCapsule> graph_migration_capsule(
        std::string_view run_id, std::string_view lineage_head_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent || lineage_head_id.empty()) return std::nullopt;
        if (layout == StreamLayout::V2) return v2_cache_.capsule(run_id, lineage_head_id);
        if (auto found = v3_reads_.graph_migration_capsule(run_id, lineage_head_id)) return found;
        return layout == StreamLayout::V3Seeded ? v2_cache_.capsule(run_id, lineage_head_id)
                                                : std::optional<program::GraphMigrationCapsule>{};
    }

    bool effect_id_published(std::string_view run_id, std::string_view effect_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return false;
        if (layout == StreamLayout::V2) {
            return effect_id_in_v2(run_id, effect_id);
        }
        if (v3_reads_.effect_id_published(run_id, effect_id)) return true;
        return layout == StreamLayout::V3Seeded ? effect_id_in_v2(run_id, effect_id) : false;
    }

    transition::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>> command_log(
        std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) {
            return transition::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(empty_commands_);
        }
        if (layout == StreamLayout::V2) {
            return transition::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(
                v2_cache_.commands(run_id));
        }
        if (layout == StreamLayout::V3Seeded) {
            return transition::Borrowed<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(
                ensure_seeded_histories(run_id).commands);
        }
        return v3_reads_.command_log(run_id);
    }

    std::optional<program::ProgramJavaScriptCommandJournalEntry> latest_command(std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) {
            const auto& cmds = v2_cache_.commands(run_id);
            if (cmds.empty()) return std::nullopt;
            return cmds.back();
        }
        if (auto found = v3_reads_.latest_command(run_id)) return found;
        if (layout == StreamLayout::V3Seeded) {
            const auto& cmds = v2_cache_.commands(run_id);
            if (!cmds.empty()) return cmds.back();
        }
        return std::nullopt;
    }

    std::optional<program::ProgramRunRecord> run_record(std::string_view run_id, Lock lock) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) {
            const auto& h = v2_cache_.run_pub_head(run_id);
            return h ? std::optional<program::ProgramRunRecord>(h->run_record) : std::nullopt;
        }
        return v3_reads_.run_record(run_id, lock);
    }

    std::optional<program::ProgramRunLineage> lineage_head(std::string_view lineage_id, Lock lock) override {
        const auto layout = route_lineage_stream(lineage_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) return v2_cache_.lineage(lineage_id);
        return v3_reads_.lineage_head(lineage_id, lock);
    }

    std::optional<program::ProgramRunGeneration> generation(std::string_view lineage_id,
                                                            std::uint64_t    ordinal) override {
        const auto layout = route_lineage_stream(lineage_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) return v2_cache_.generation(lineage_id, ordinal);
        auto loaded = v3_reads_.generation(lineage_id, ordinal);
        if (!loaded && layout == StreamLayout::V3Seeded) return v2_cache_.generation(lineage_id, ordinal);
        return loaded;
    }

    std::optional<std::string> run_lineage_id(std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        auto       record_claim = [&](const std::optional<std::string>& val) {
            auto& claim                    = claims_.runs[std::string(run_id)];
            claim.checked_run_lineage      = true;
            claim.expected_run_lineage_id  = val;
            return val;
        };
        if (layout == StreamLayout::Absent) return record_claim(std::nullopt);
        if (layout == StreamLayout::V3 || layout == StreamLayout::V3Seeded) {
            if (const auto owner_ord = snapshot_.find_owner(owner_)) {
                if (const auto run_ord = snapshot_.find_run(*owner_ord, run_id)) {
                    if (const auto lin_ord = snapshot_.run_lineage(*run_ord)) {
                        const auto lin_id = snapshot_.lineage_id_by_ordinal(*lin_ord);
                        if (lin_id) {
                            (void)route_lineage_stream(*lin_id);
                            return record_claim(lin_id);
                        }
                        return record_claim(v3_reads_.run_lineage_id(run_id));
                    }
                }
            }
            if (layout == StreamLayout::V3) return record_claim(std::nullopt);
        }
        const auto& lin = v2_cache_.run_lineage(run_id);
        if (lin) {
            const std::string id = lin->lineage_id();
            (void)route_lineage_stream(id);
            return record_claim(id);
        }
        return record_claim(std::nullopt);
    }

    transition::Borrowed<std::vector<program::ProgramContextPublication>> context_history(
        std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) {
            return transition::Borrowed<std::vector<program::ProgramContextPublication>>(empty_contexts_);
        }
        if (layout == StreamLayout::V2) {
            return transition::Borrowed<std::vector<program::ProgramContextPublication>>(v2_cache_.contexts(run_id));
        }
        if (layout == StreamLayout::V3Seeded) {
            return transition::Borrowed<std::vector<program::ProgramContextPublication>>(
                ensure_seeded_histories(run_id).contexts);
        }
        return v3_reads_.context_history(run_id);
    }

    transition::TransitionReads::LatestContextPublication latest_context_publication(
        std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return {true, std::nullopt};
        if (layout == StreamLayout::V2) {
            const auto& hist = v2_cache_.contexts(run_id);
            if (!transition::context_chain_is_intact(hist)) return {false, std::nullopt};
            if (hist.empty()) return {true, std::nullopt};
            return {true, hist.back()};
        }
        if (layout == StreamLayout::V3Seeded) {
            const auto& seeded = ensure_seeded_histories(run_id);
            if (!seeded.context_intact) return {false, std::nullopt};
            if (seeded.contexts.empty()) return {true, std::nullopt};
            return {true, seeded.contexts.back()};
        }
        return v3_reads_.latest_context_publication(run_id);
    }

    bool context_history_is_intact(const std::vector<program::ProgramContextPublication>& history) override {
        return transition::context_chain_is_intact(history);
    }

    transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>> synthesis_heads(
        std::string_view run_id) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) {
            return transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>(empty_syntheses_);
        }
        if (layout == StreamLayout::V2) {
            return transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>(v2_cache_.syntheses(run_id));
        }
        if (layout == StreamLayout::V3Seeded) {
            return transition::Borrowed<std::vector<program::ProgramChildSynthesisRecord>>(
                ensure_seeded_histories(run_id).syntheses);
        }
        return v3_reads_.synthesis_heads(run_id);
    }

    transition::Borrowed<std::vector<HookOutboxEntry>> hook_heads(std::string_view               run_id,
                                                                  const program::ProgramRunRecord& run) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) {
            return transition::Borrowed<std::vector<HookOutboxEntry>>(empty_hooks_);
        }
        if (layout == StreamLayout::V2) {
            transition::HookHeadFold fold;
            for (const auto& entry : v2_cache_.hooks(run_id)) fold.append(entry);
            auto heads = std::move(fold).heads();
            for (const auto& entry : heads) program::validate_program_hook_outbox_entry(entry, run);
            return transition::Borrowed<std::vector<HookOutboxEntry>>(std::move(heads));
        }
        if (layout == StreamLayout::V3Seeded) {
            const auto& histories = ensure_seeded_histories(run_id);
            if (!histories.invalid_hook_invocations.empty()) {
                throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
            }
            for (const auto& entry : histories.hooks) program::validate_program_hook_outbox_entry(entry, run);
            return transition::Borrowed<std::vector<HookOutboxEntry>>(histories.hooks);
        }
        const auto entries = v3_reads_.hook_heads(run_id, run);
        if (!program::is_valid_program_hook_history_append({}, entries.get(), run)) {
            throw std::invalid_argument("Stored Program hook outbox history is corrupt");
        }
        return entries;
    }

    std::optional<HookOutboxEntry> hook_head_for_invocation(std::string_view               run_id,
                                                            std::string_view               invocation_id,
                                                            const program::ProgramRunRecord& run) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) {
            transition::HookHeadFold fold;
            for (const auto& entry : v2_cache_.hooks(run_id)) fold.append(entry);
            for (const auto& entry : std::move(fold).heads()) {
                if (entry.data().invocation.id() == invocation_id) {
                    program::validate_program_hook_outbox_entry(entry, run);
                    return entry;
                }
            }
            return std::nullopt;
        }
        if (layout == StreamLayout::V3Seeded) {
            const auto& histories = ensure_seeded_histories(run_id);
            if (histories.invalid_hook_invocations.contains(invocation_id)) {
                throw std::invalid_argument("Stored v3 hook outbox transition is corrupt");
            }
            for (const auto& entry : histories.hooks) {
                if (entry.data().invocation.id() == invocation_id) {
                    program::validate_program_hook_outbox_entry(entry, run);
                    return entry;
                }
            }
            return std::nullopt;
        }
        auto entry = v3_reads_.hook_head_for_invocation(run_id, invocation_id, run);
        if (entry) program::validate_program_hook_outbox_entry(*entry, run);
        return entry;
    }

    std::optional<program::ProgramJournalRecord> journal_record(std::string_view run_id, Lock lock) override {
        const auto layout = route_run_stream(run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) {
            const auto& h = v2_cache_.run_pub_head(run_id);
            return h ? std::optional<program::ProgramJournalRecord>(h->journal_record) : std::nullopt;
        }
        return v3_reads_.journal_record(run_id, lock);
    }

    std::optional<program::ProgramChildRelationHead> relation_head(std::string_view parent_run_id, Lock lock) override {
        const auto layout = route_relation_stream(parent_run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) return v2_cache_.relation_head(parent_run_id);
        return v3_reads_.relation_head(parent_run_id, lock);
    }

    std::optional<program::ProgramChildRelation> relation_row(std::string_view parent_run_id,
                                                              std::string_view child_run_id, Lock lock) override {
        const auto layout = route_relation_stream(parent_run_id);
        if (layout == StreamLayout::Absent) return std::nullopt;
        if (layout == StreamLayout::V2) return v2_cache_.relation_row(parent_run_id, child_run_id);
        auto loaded = v3_reads_.relation_row(parent_run_id, child_run_id, lock);
        if (!loaded && layout == StreamLayout::V3Seeded) return v2_cache_.relation_row(parent_run_id, child_run_id);
        return loaded;
    }

private:
    struct SeededHistories {
        std::vector<program::ProgramContextPublication>            contexts;
        std::vector<program::ProgramChildSynthesisRecord>          syntheses;
        std::vector<HookOutboxEntry>                               hooks;
        std::vector<program::ProgramJavaScriptCommandJournalEntry> commands;
        bool                                                       context_intact = false;
        std::set<std::string, std::less<>>                         invalid_hook_invocations;
    };

    [[nodiscard]] bool effect_id_in_v2(std::string_view run_id, std::string_view effect_id) {
        for (const auto& entry : v2_cache_.effects(run_id)) {
            if (entry.effect().effect_id() == effect_id) return true;
        }
        return false;
    }

    [[nodiscard]] const SeededHistories& ensure_seeded_histories(std::string_view run_id) {
        if (const auto it = seeded_histories_.find(run_id); it != seeded_histories_.end()) return it->second;
        const auto& v2_head = v2_cache_.run_pub_head(run_id);
        if (!v2_head) {
            throw memory_v3::StoredSegmentCorrupt(
                memory_v3::CorruptReason::NoTableRow, "seeded v3 run is missing its v2 head record");
        }
        const auto& v2_contexts = v2_cache_.contexts(run_id);
        if (!transition::context_chain_is_intact(v2_contexts)) {
            throw std::invalid_argument("Stored Program context history is not contiguous");
        }
        const auto& v2_syntheses = v2_cache_.syntheses(run_id);
        const auto& v2_hooks     = v2_cache_.hooks(run_id);
        const auto& v2_commands  = v2_cache_.commands(run_id);

        SeededHistories candidate;
        candidate.contexts  = v2_contexts;
        candidate.syntheses = v2_syntheses;
        candidate.commands  = v2_commands;
        transition::HookHeadFold fold;
        for (const auto& entry : v2_hooks) fold.append(entry);

        const memory_v3::V3Reader reader(v3_reads_env(), snapshot_);
        const auto head_run = reader.splice_seeded_histories(
            owner_, run_id, v2_head->journal_record, true, candidate.contexts, candidate.syntheses, fold,
            candidate.commands, candidate.invalid_hook_invocations);
        if (!head_run) {
            throw memory_v3::StoredSegmentCorrupt(
                memory_v3::CorruptReason::NoTableRow, "seeded v3 run has no head segment");
        }
        candidate.hooks          = std::move(fold).heads();
        candidate.context_intact = transition::context_chain_is_intact(candidate.contexts);
        return seeded_histories_.emplace(std::string(run_id), std::move(candidate)).first->second;
    }

    [[nodiscard]] memory_v3::V3CodecEnv v3_reads_env() const noexcept {
        return state_.read_codec_env(loaded_);
    }

    const JsV3State&          state_;
    const LoadedProfiles&     loaded_;
    std::string               owner_;
    const JsV3LayoutSnapshot& snapshot_;
    V2PrefetchCache&          v2_cache_;
    ClaimSet&                 claims_;
    memory_v3::V3Reads        v3_reads_;

    std::map<std::string, SeededHistories, std::less<>>         seeded_histories_;
    std::vector<program::ProgramContextPublication>             empty_contexts_;
    std::vector<program::ProgramChildSynthesisRecord>           empty_syntheses_;
    std::vector<HookOutboxEntry>                                empty_hooks_;
    std::vector<program::ProgramJavaScriptCommandJournalEntry>  empty_commands_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Provisional V3OrdinalStage mapping existing real host ordinals and allocating symbolic ordinals for missing entities.
// ---------------------------------------------------------------------------------------------------------------------

class JsV3ProvisionalStage final : public memory_v3::V3OrdinalStage {
public:
    explicit JsV3ProvisionalStage(const JsV3LayoutSnapshot& snapshot) : snapshot_(snapshot) {}

    std::uint64_t owner_ordinal(std::string_view owner_scope) override {
        if (const auto it = owner_ords_.find(owner_scope); it != owner_ords_.end()) return it->second;
        if (const auto existing = snapshot_.find_owner(owner_scope)) {
            owner_ords_.emplace(std::string(owner_scope), *existing);
            owner_names_.emplace(*existing, std::string(owner_scope));
            return *existing;
        }
        const std::uint64_t sym = allocate_symbolic();
        owner_ords_.emplace(std::string(owner_scope), sym);
        owner_names_.emplace(sym, std::string(owner_scope));
        new_owners_.push_back(OwnerSymbol{sym, std::string(owner_scope)});
        return sym;
    }

    std::uint64_t run_ordinal(std::uint64_t owner, std::string_view run_id) override {
        const auto key = std::make_pair(owner, std::string(run_id));
        if (const auto it = run_ords_.find(key); it != run_ords_.end()) return it->second;
        if (!is_symbolic_ordinal(owner)) {
            if (const auto existing = snapshot_.find_run(owner, run_id)) {
                run_ords_.emplace(key, *existing);
                snapshot_.register_stream_cache_key(
                    record_v3::StreamKind::Run, *existing, make_logical_key('R', owner, run_id));
                return *existing;
            }
        }
        const std::uint64_t sym = allocate_symbolic();
        run_ords_.emplace(key, sym);
        new_runs_.push_back(RunSymbol{sym, owner, std::string(run_id)});
        snapshot_.register_stream_cache_key(
            record_v3::StreamKind::Run, sym, make_logical_key('R', owner, run_id));
        return sym;
    }

    std::uint64_t lineage_ordinal(std::uint64_t owner, std::string_view lineage_id) override {
        const auto key = std::make_pair(owner, std::string(lineage_id));
        if (const auto it = lineage_ords_.find(key); it != lineage_ords_.end()) return it->second;
        if (!is_symbolic_ordinal(owner)) {
            if (const auto existing = snapshot_.find_lineage(owner, lineage_id)) {
                lineage_ords_.emplace(key, *existing);
                snapshot_.register_stream_cache_key(
                    record_v3::StreamKind::Lineage, *existing, make_logical_key('L', owner, lineage_id));
                return *existing;
            }
        }
        const std::uint64_t sym = allocate_symbolic();
        lineage_ords_.emplace(key, sym);
        new_lineages_.push_back(LineageSymbol{sym, owner, std::string(lineage_id)});
        snapshot_.register_stream_cache_key(
            record_v3::StreamKind::Lineage, sym, make_logical_key('L', owner, lineage_id));
        return sym;
    }

    memory_v3::RelationSubject relation_subject(std::uint64_t owner, std::string_view run_id,
                                                std::optional<std::string_view> logical_run_id) override {
        const std::string_view effective = logical_run_id ? *logical_run_id : run_id;
        const std::uint64_t    ord       = run_ordinal(owner, effective);
        snapshot_.register_stream_cache_key(
            record_v3::StreamKind::Relation, ord, make_logical_key('P', owner, effective));
        return memory_v3::RelationSubject{ord};
    }

    struct OwnerSymbol {
        std::uint64_t sym = 0;
        std::string   owner_scope;
    };
    struct RunSymbol {
        std::uint64_t sym   = 0;
        std::uint64_t owner = 0;
        std::string   run_id;
    };
    struct LineageSymbol {
        std::uint64_t sym   = 0;
        std::uint64_t owner = 0;
        std::string   lineage_id;
    };

    [[nodiscard]] json symbols_json() const {
        json owners = json::array();
        for (const auto& s : new_owners_) {
            owners.push_back(json{{"sym", s.sym}, {"owner_scope", s.owner_scope}});
        }
        json runs = json::array();
        for (const auto& s : new_runs_) {
            runs.push_back(json{{"sym", s.sym}, {"owner", s.owner}, {"run_id", s.run_id}});
        }
        json lineages = json::array();
        for (const auto& s : new_lineages_) {
            lineages.push_back(json{{"sym", s.sym}, {"owner", s.owner}, {"lineage_id", s.lineage_id}});
        }
        return json{{"owners", std::move(owners)}, {"runs", std::move(runs)}, {"lineages", std::move(lineages)}};
    }

private:
    [[nodiscard]] std::uint64_t allocate_symbolic() noexcept { return kSymbolicOrdinalBase + next_seq_++; }

    [[nodiscard]] std::string make_logical_key(char tag, std::uint64_t owner, std::string_view id) const {
        std::string owner_str;
        if (const auto it = owner_names_.find(owner); it != owner_names_.end()) {
            owner_str = it->second;
        } else {
            owner_str = "#" + std::to_string(owner);
        }
        std::string out;
        out.reserve(2 + owner_str.size() + 1 + id.size());
        out.push_back(tag);
        out.push_back(':');
        out.append(owner_str);
        out.push_back('\0');
        out.append(id);
        return out;
    }

    const JsV3LayoutSnapshot&                            snapshot_;
    std::uint64_t                                        next_seq_ = 1;
    std::map<std::string, std::uint64_t, std::less<>>    owner_ords_;
    std::map<std::uint64_t, std::string>                 owner_names_;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t> run_ords_;
    std::map<std::pair<std::uint64_t, std::string>, std::uint64_t> lineage_ords_;
    std::vector<OwnerSymbol>                             new_owners_;
    std::vector<RunSymbol>                               new_runs_;
    std::vector<LineageSymbol>                           new_lineages_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Wire serialization helpers for CommitBatchReq.
// ---------------------------------------------------------------------------------------------------------------------

[[nodiscard]] json ref_tuple_json(const std::optional<memory_v3::RefTuple>& ref) {
    if (!ref) return nullptr;
    return json{{"sequence", ref->sequence},
                {"fence", ref->fence ? std::to_string(*ref->fence) : std::string("0")},
                {"head_id", ref->head_id}};
}

[[nodiscard]] json claims_json(const ClaimSet& claims) {
    json runs = json::array();
    for (const auto& [run_id, c] : claims.runs) {
        runs.push_back(json{
            {"run_id", run_id},
            {"checked_v3", c.checked_v3},
            {"v3_ref", ref_tuple_json(c.v3_ref)},
            {"checked_v2", c.checked_v2},
            {"v2_exists", c.v2_exists},
            {"v2_journal_head", c.v2_journal_head},
            {"v2_fence", std::to_string(c.v2_fence)},
            {"writer_fence", c.writer_fence ? json(std::to_string(*c.writer_fence)) : json(nullptr)},
            {"checked_run_lineage", c.checked_run_lineage},
            {"expected_run_lineage_id",
             c.expected_run_lineage_id ? json(*c.expected_run_lineage_id) : json(nullptr)},
        });
    }
    json lineages = json::array();
    for (const auto& [lin_id, c] : claims.lineages) {
        lineages.push_back(json{
            {"lineage_id", lin_id},
            {"checked_v3", c.checked_v3},
            {"v3_ref", ref_tuple_json(c.v3_ref)},
            {"checked_v2", c.checked_v2},
            {"v2_exists", c.v2_exists},
            {"v2_head_id", c.v2_head_id},
        });
    }
    json relations = json::array();
    for (const auto& [parent_id, c] : claims.relations) {
        relations.push_back(json{
            {"parent_run_id", parent_id},
            {"checked_v3", c.checked_v3},
            {"v3_ref", ref_tuple_json(c.v3_ref)},
            {"checked_v2", c.checked_v2},
            {"v2_exists", c.v2_exists},
            {"v2_epoch", c.v2_epoch},
        });
    }
    return json{{"runs", std::move(runs)}, {"lineages", std::move(lineages)}, {"relations", std::move(relations)}};
}

[[nodiscard]] json profile_row_json(const v3_wire::WireProfileRow& row) {
    return json{
        {"profile_id", row.profile_id},
        {"container_version", row.profile.container_version},
        {"field_table_version", row.profile.field_table_version},
        {"codec_id", row.profile.codec_id},
        {"dictionary_id", row.profile.dictionary_id ? json(*row.profile.dictionary_id) : json(nullptr)},
        {"window_log", row.profile.window_log ? json(*row.profile.window_log) : json(nullptr)},
        {"level", row.profile.level ? json(*row.profile.level) : json(nullptr)},
        {"restart_frame_k", row.profile.restart_frame_k ? json(*row.profile.restart_frame_k) : json(nullptr)},
    };
}

[[nodiscard]] bool same_codec_profile(const record_v3::CodecProfile& a, const record_v3::CodecProfile& b) {
    return a.container_version == b.container_version &&
           a.field_table_version == b.field_table_version &&
           a.codec_id == b.codec_id &&
           a.dictionary_id == b.dictionary_id &&
           a.window_log == b.window_log &&
           a.level == b.level &&
           a.restart_frame_k == b.restart_frame_k;
}

[[nodiscard]] bool same_profile_row(const v3_wire::WireProfileRow& a, const v3_wire::WireProfileRow& b) {
    return a.profile_id == b.profile_id && same_codec_profile(a.profile, b.profile);
}

[[nodiscard]] bool same_profile_table(const LoadedProfiles& a, const LoadedProfiles& b) {
    const auto& pa = a.profiles.profiles();
    const auto& pb = b.profiles.profiles();
    if (pa.size() != pb.size()) return false;
    for (std::size_t i = 0; i < pa.size(); ++i) {
        if (!same_codec_profile(pa[i], pb[i])) return false;
    }
    return true;
}

struct SerializedMember {
    json                                                        member_json;
    std::vector<std::string>                                    blobs;
    std::optional<v3_wire::WireProfileRow>                      new_profile;
    std::shared_ptr<const LoadedProfiles>                       profiles_snapshot;
    std::vector<std::shared_ptr<const memory_v3::CommitAction>> promote_actions;
};

[[nodiscard]] SerializedMember serialize_member_plan(
    std::string_view                             owner_scope,
    const JsV3ProvisionalStage&                  stage,
    const ClaimSet&                              claims,
    memory_v3::WritePlan                         plan,
    std::optional<v3_wire::WireProfileRow>       new_profile,
    std::shared_ptr<const LoadedProfiles>        profiles_snapshot,
    bool                                         seed_run_from_v2             = false,
    bool                                         seed_own_lineage_from_v2     = false,
    bool                                         seed_source_lineage_from_v2  = false,
    bool                                         seed_parent_relation_from_v2 = false,
    bool                                         seed_own_relation_from_v2    = false,
    bool                                         own_relation_read_is_v2      = false) {
    SerializedMember out;
    out.new_profile       = std::move(new_profile);
    out.profiles_snapshot = std::move(profiles_snapshot);

    auto push_blob = [&](std::string bytes) -> std::size_t {
        const std::size_t idx = out.blobs.size();
        out.blobs.push_back(std::move(bytes));
        return idx;
    };

    json segments = json::array();
    for (auto& seg : plan.segments) {
        if (seg.stream_promote != nullptr) out.promote_actions.push_back(std::move(seg.stream_promote));
        const std::size_t header_idx = push_blob(std::move(seg.segment.header));
        const std::size_t body_idx   = push_blob(std::move(seg.segment.body));
        json              peers      = json::array();
        for (const auto& peer : seg.columns.peers) {
            peers.push_back(
                json::array({static_cast<std::uint32_t>(v3_wire::wire_stream_kind(peer.kind)), peer.subject,
                             peer.sequence}));
        }
        segments.push_back(json{
            {"kind", static_cast<std::uint8_t>(v3_wire::wire_stream_kind(seg.key.kind))},
            {"subject", seg.key.subject},
            {"sequence", seg.key.sequence},
            {"header_blob", header_idx},
            {"body_blob", body_idx},
            {"peers", std::move(peers)},
            {"child_run_ordinal",
             seg.columns.child_run_ordinal ? json(*seg.columns.child_run_ordinal) : json(nullptr)},
            {"generation_ordinal",
             seg.columns.generation_ordinal ? json(*seg.columns.generation_ordinal) : json(nullptr)},
        });
    }

    auto serialize_digest_rows = [&](const std::vector<memory_v3::PlannedDigestRow>& rows) {
        json arr = json::array();
        for (const auto& r : rows) {
            const std::size_t d_idx = push_blob(r.digest);
            arr.push_back(json{
                {"owner", r.owner},
                {"run", r.run},
                {"digest_blob", d_idx},
                {"sequence", r.run_segment_sequence},
            });
        }
        return arr;
    };

    json gen_rows = json::array();
    for (const auto& r : plan.generation_rows) {
        gen_rows.push_back(json{
            {"owner", r.owner},
            {"lineage", r.lineage},
            {"generation", r.generation},
            {"lineage_seq", r.locator.lineage_segment_sequence},
            {"run", r.locator.run_ordinal},
            {"run_seq", r.locator.run_segment_sequence},
        });
    }

    json child_rows = json::array();
    for (const auto& r : plan.child_rows) {
        child_rows.push_back(json{
            {"owner", r.owner},
            {"parent", r.parent.ordinal},
            {"child_run", r.child_run},
            {"sequence", r.relation_segment_sequence},
        });
    }

    json run_lineages = json::array();
    for (const auto& [run_ord, lin_ord] : plan.run_lineages) {
        run_lineages.push_back(json::array({run_ord, lin_ord}));
    }

    json run_moves = json::array();
    for (const auto& m : plan.run_moves) {
        run_moves.push_back(json{
            {"run", m.run},
            {"expected", ref_tuple_json(m.expected)},
            {"next",
             json{
                 {"sequence", m.next.sequence},
                 {"fence", std::to_string(m.next.fence)},
                 {"head_id", m.next.head_id},
                 {"lease_id", m.next.lease_id ? json(*m.next.lease_id) : json(nullptr)},
                 {"lease_segment_sequence",
                  m.next.lease_segment_sequence ? json(*m.next.lease_segment_sequence) : json(nullptr)},
                 {"latest_command_sequence",
                  m.next.latest_command_sequence ? json(*m.next.latest_command_sequence) : json(nullptr)},
                 {"from_v2", m.next.from_v2},
             }},
        });
    }

    json lineage_moves = json::array();
    for (const auto& m : plan.lineage_moves) {
        lineage_moves.push_back(json{
            {"lineage", m.lineage},
            {"expected", ref_tuple_json(m.expected)},
            {"next", json{{"sequence", m.next.sequence}, {"head_id", m.next.head_id}, {"from_v2", m.next.from_v2}}},
        });
    }

    json relation_moves = json::array();
    for (const auto& m : plan.relation_moves) {
        relation_moves.push_back(json{
            {"parent", m.subject.ordinal},
            {"expected", ref_tuple_json(m.expected)},
            {"next", json{{"sequence", m.next.sequence}, {"head_id", m.next.head_id}, {"from_v2", m.next.from_v2}}},
        });
    }

    json read_refs = json::array();
    for (const auto& rr : plan.read_refs) {
        read_refs.push_back(json{
            {"kind", static_cast<std::uint8_t>(v3_wire::wire_stream_kind(rr.kind))},
            {"subject", rr.subject},
            {"expected", ref_tuple_json(rr.expected)},
        });
    }

    json shared_blobs_json = json::array();
    {
        std::map<memory_v3::SharedBlobKey, const memory_v3::SharedBlobRow*> deduped;
        for (const auto& blob : plan.shared_blobs) {
            if (blob.owner_ordinal == 0 || blob.digest.size() != 32 || blob.codec != 0 || blob.raw_bytes_len == 0 ||
                !blob.body || blob.body->size() != blob.raw_bytes_len) {
                throw std::invalid_argument("WASM v3 shared_blob row violates schema constraints");
            }
            const auto [it, inserted] = deduped.emplace(memory_v3::SharedBlobKey{blob.owner_ordinal, blob.digest}, &blob);
            if (!inserted) {
                const memory_v3::SharedBlobRow* prev = it->second;
                if (prev->codec != blob.codec || prev->raw_bytes_len != blob.raw_bytes_len ||
                    prev->max_rel_depth != blob.max_rel_depth || *prev->body != *blob.body) {
                    throw std::invalid_argument("WASM v3 conflicting duplicate shared_blob row in plan");
                }
            }
        }
        for (const auto& [bkey, blob] : deduped) {
            (void)bkey;
            const std::size_t d_idx = push_blob(blob->digest);
            const std::size_t b_idx = push_blob(*blob->body);
            shared_blobs_json.push_back(json{
                {"owner", blob->owner_ordinal},
                {"digest_blob", d_idx},
                {"codec", blob->codec},
                {"raw_bytes_len", blob->raw_bytes_len},
                {"max_rel_depth", blob->max_rel_depth},
                {"body_blob", b_idx},
            });
        }
    }

    json segment_blob_edges_json = json::array();
    {
        using EdgeSortKey =
            std::tuple<std::uint64_t, std::string, std::uint8_t, std::uint64_t, std::uint64_t>;
        std::set<EdgeSortKey> seen;
        for (const auto& edge : plan.segment_blob_edges) {
            if (edge.owner_ordinal == 0 || edge.src_stream_kind == record_v3::StreamKind::CoreThread ||
                edge.src_subject_ordinal == 0 || edge.src_sequence == 0 || edge.blob_digest.size() != 32) {
                throw std::invalid_argument("WASM v3 segment_blob_edge violates schema constraints");
            }
            seen.emplace(edge.owner_ordinal, edge.blob_digest, v3_wire::wire_stream_kind(edge.src_stream_kind),
                         edge.src_subject_ordinal, edge.src_sequence);
        }
        for (const auto& [owner, digest, kind_code, subj, seq] : seen) {
            const std::size_t d_idx = push_blob(digest);
            segment_blob_edges_json.push_back(json{
                {"owner", owner},
                {"kind", static_cast<std::uint32_t>(kind_code)},
                {"subject", subj},
                {"sequence", seq},
                {"digest_blob", d_idx},
            });
        }
    }

    out.member_json = json{
        {"owner_scope", std::string(owner_scope)},
        {"seed_run_from_v2", seed_run_from_v2},
        {"seed_own_lineage_from_v2", seed_own_lineage_from_v2},
        {"seed_source_lineage_from_v2", seed_source_lineage_from_v2},
        {"seed_parent_relation_from_v2", seed_parent_relation_from_v2},
        {"seed_own_relation_from_v2", seed_own_relation_from_v2},
        {"own_relation_read_is_v2", own_relation_read_is_v2},
        {"symbols", stage.symbols_json()},
        {"claims", claims_json(claims)},
        {"run_lineages", std::move(run_lineages)},
        {"segments", std::move(segments)},
        {"effect_rows", serialize_digest_rows(plan.effect_rows)},
        {"capsule_rows", serialize_digest_rows(plan.capsule_rows)},
        {"synthesis_rows", serialize_digest_rows(plan.synthesis_rows)},
        {"generation_rows", std::move(gen_rows)},
        {"child_rows", std::move(child_rows)},
        {"run_moves", std::move(run_moves)},
        {"lineage_moves", std::move(lineage_moves)},
        {"relation_moves", std::move(relation_moves)},
        {"read_refs", std::move(read_refs)},
    };
    if (!shared_blobs_json.empty()) {
        out.member_json["shared_blobs"] = std::move(shared_blobs_json);
    }
    if (!segment_blob_edges_json.empty()) {
        out.member_json["segment_blob_edges"] = std::move(segment_blob_edges_json);
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// Single-thread WASM batch commit coordinator: coalesces concurrent commits into 1 commitBatch call,
// survives individual caller cancellation without orphaning peers, and invokes StreamWriteHandle promotions
// strictly when the host answers "published".
// ---------------------------------------------------------------------------------------------------------------------

enum class HostCommitVerdict : std::uint8_t {
    Published,
    Conflict,
    Stale,
    OrdinalRetry,
    Collected,
    RetryableConflict,
};

[[nodiscard]] HostCommitVerdict parse_host_verdict(std::string_view status) {
    if (status == "published") return HostCommitVerdict::Published;
    if (status == "conflict") return HostCommitVerdict::Conflict;
    if (status == "stale") return HostCommitVerdict::Stale;
    if (status == "ordinal_retry") return HostCommitVerdict::OrdinalRetry;
    if (status == "collected") return HostCommitVerdict::Collected;
    if (status == "retryable_conflict") return HostCommitVerdict::RetryableConflict;
    throw std::invalid_argument("unknown WASM commitBatch verdict: " + std::string(status));
}

class BatchCommitCoordinator final : public std::enable_shared_from_this<BatchCommitCoordinator> {
public:
    explicit BatchCommitCoordinator(std::shared_ptr<JsV3State> state) : state_(std::move(state)) {}

    asio::awaitable<HostCommitVerdict> submit(SerializedMember member) {
        const auto ex    = co_await asio::this_coro::executor;
        auto       entry = std::make_shared<PendingCommit>(ex, std::move(member));
        queue_.push_back(entry);

        if (!flushing_) {
            flushing_ = true;
            asio::co_spawn(
                ex,
                [self = shared_from_this()]() -> asio::awaitable<void> { co_await self->flush_loop(); },
                asio::detached);
        }

        struct CancelGuard {
            std::shared_ptr<PendingCommit> entry;
            ~CancelGuard() {
                if (entry) {
                    entry->wait = nullptr;
                    entry->cancelled = true;
                }
            }
        } cancel_guard{entry};

        while (!entry->settled) {
            asio::error_code ec;
            co_await entry->timer.async_wait(asio::redirect_error(asio::use_awaitable, ec));
            if (!entry->settled && ec == asio::error::operation_aborted) {
                throw asio::system_error(asio::error::operation_aborted);
            }
        }

        cancel_guard.entry.reset();
        entry->wait = nullptr;
        if (entry->error) std::rethrow_exception(entry->error);
        co_return entry->verdict;
    }

private:
    struct PendingCommit {
        PendingCommit(const asio::any_io_executor& ex, SerializedMember m)
            : member(std::move(m)), timer(ex, asio::steady_timer::time_point::max()), wait(&timer) {}

        SerializedMember    member;
        asio::steady_timer  timer;
        asio::steady_timer* wait      = nullptr;
        bool                cancelled = false;
        bool                settled   = false;
        HostCommitVerdict   verdict   = HostCommitVerdict::Conflict;
        std::exception_ptr  error;
    };

    asio::awaitable<void> flush_loop() {
        auto self = shared_from_this();
        struct ResetFlushing {
            BatchCommitCoordinator* self_ptr = nullptr;
            ~ResetFlushing() {
                if (self_ptr != nullptr) self_ptr->flushing_ = false;
            }
        } guard{this};

        const auto ex = co_await asio::this_coro::executor;
        // Yield once on the single-thread executor so any other ready coroutines in the same turn queue before flush.
        co_await asio::post(ex, asio::use_awaitable);

        while (!queue_.empty()) {
            std::vector<std::shared_ptr<PendingCommit>> batch;
            batch.reserve(queue_.size());
            while (!queue_.empty()) {
                auto entry = std::move(queue_.front());
                queue_.pop_front();
                if (entry->cancelled) {
                    entry->settled = true;
                    continue;
                }
                batch.push_back(std::move(entry));
            }
            if (batch.empty()) continue;

            std::vector<std::shared_ptr<PendingCommit>> active_batch;
            active_batch.reserve(batch.size());
            std::optional<v3_wire::WireProfileRow> batch_new_profile;
            for (auto& entry : batch) {
                if (entry->member.new_profile.has_value()) {
                    const auto& row = *entry->member.new_profile;
                    if (!entry->member.profiles_snapshot || !state_->loaded_profiles ||
                        !same_profile_table(*entry->member.profiles_snapshot, *state_->loaded_profiles) ||
                        (batch_new_profile.has_value() && !same_profile_row(*batch_new_profile, row))) {
                        entry->member.promote_actions.clear();
                        entry->verdict = HostCommitVerdict::OrdinalRetry;
                        entry->settled = true;
                        if (entry->wait && !entry->cancelled) entry->wait->cancel();
                        continue;
                    }
                    if (!batch_new_profile.has_value()) {
                        batch_new_profile = row;
                    }
                }
                active_batch.push_back(std::move(entry));
            }
            if (active_batch.empty()) continue;

            std::vector<std::uint8_t> req_bytes;
            const bool                sent_new_profile = batch_new_profile.has_value();
            try {
                json                     members_json  = json::array();
                json                     profiles_json = json::array();
                std::vector<std::string> concatenated_blobs;

                if (batch_new_profile.has_value()) {
                    profiles_json.push_back(profile_row_json(*batch_new_profile));
                }

                for (auto& entry : active_batch) {
                    const std::size_t blob_offset = concatenated_blobs.size();
                    for (auto& b : entry->member.blobs) concatenated_blobs.push_back(std::move(b));

                    auto& m = entry->member.member_json;
                    if (blob_offset != 0) {
                        const std::size_t seg_count = m["segments"].size();
                        for (std::size_t si = 0; si < seg_count; ++si) {
                            m["segments"][si]["header_blob"] =
                                m["segments"][si]["header_blob"].get<std::size_t>() + blob_offset;
                            m["segments"][si]["body_blob"] =
                                m["segments"][si]["body_blob"].get<std::size_t>() + blob_offset;
                        }
                        for (auto* rows_key : {"effect_rows", "capsule_rows", "synthesis_rows"}) {
                            const std::size_t row_count = m[rows_key].size();
                            for (std::size_t ri = 0; ri < row_count; ++ri) {
                                m[rows_key][ri]["digest_blob"] =
                                    m[rows_key][ri]["digest_blob"].get<std::size_t>() + blob_offset;
                            }
                        }
                        if (m.contains("shared_blobs")) {
                            const std::size_t blob_count = m["shared_blobs"].size();
                            for (std::size_t bi = 0; bi < blob_count; ++bi) {
                                m["shared_blobs"][bi]["digest_blob"] =
                                    m["shared_blobs"][bi]["digest_blob"].get<std::size_t>() + blob_offset;
                                m["shared_blobs"][bi]["body_blob"] =
                                    m["shared_blobs"][bi]["body_blob"].get<std::size_t>() + blob_offset;
                            }
                        }
                        if (m.contains("segment_blob_edges")) {
                            const std::size_t edge_count = m["segment_blob_edges"].size();
                            for (std::size_t ei = 0; ei < edge_count; ++ei) {
                                m["segment_blob_edges"][ei]["digest_blob"] =
                                    m["segment_blob_edges"][ei]["digest_blob"].get<std::size_t>() + blob_offset;
                            }
                        }
                    }
                    members_json.push_back(std::move(m));
                }

                const std::string metadata = json{
                    {"profiles", std::move(profiles_json)},
                    {"members", std::move(members_json)},
                }
                                                 .dump();
                std::vector<std::string_view> blob_views;
                blob_views.reserve(concatenated_blobs.size());
                for (const auto& b : concatenated_blobs) blob_views.emplace_back(b);
                req_bytes = v3_wire::encode_commit_batch_request(metadata, blob_views);
            } catch (...) {
                const auto err = std::current_exception();
                for (auto& entry : active_batch) {
                    entry->error   = err;
                    entry->settled = true;
                    if (entry->wait && !entry->cancelled) entry->wait->cancel();
                }
                continue;
            }

            try {
                const auto res_bytes = co_await state_->binary_call("commitBatch", req_bytes, true);
                const auto res_str   = v3_wire::decode_commit_batch_response(res_bytes);
                const auto parsed    = json::parse(res_str);
                if (!parsed.is_object() || !parsed.contains("results") || !parsed.at("results").is_array()) {
                    throw std::invalid_argument("commitBatch response missing results array");
                }
                const auto& results = parsed.at("results");
                if (results.size() != active_batch.size()) {
                    throw std::invalid_argument("commitBatch results count mismatch");
                }

                std::vector<HostCommitVerdict> verdicts;
                verdicts.reserve(active_batch.size());
                for (std::size_t i = 0; i < active_batch.size(); ++i) {
                    const auto& item   = results.at(i);
                    const auto  status = item.at("status").get<std::string>();
                    verdicts.push_back(parse_host_verdict(status));
                }

                bool any_published     = false;
                bool any_ordinal_retry = false;
                bool any_blob_reset    = false;
                for (std::size_t i = 0; i < active_batch.size(); ++i) {
                    active_batch[i]->verdict = verdicts[i];
                    if (verdicts[i] == HostCommitVerdict::Published) {
                        any_published = true;
                        for (const auto& act : active_batch[i]->member.promote_actions) {
                            if (act) act->run();
                        }
                    } else if (verdicts[i] == HostCommitVerdict::OrdinalRetry) {
                        any_ordinal_retry = true;
                    } else if (verdicts[i] == HostCommitVerdict::Collected ||
                               verdicts[i] == HostCommitVerdict::RetryableConflict) {
                        any_blob_reset = true;
                    }
                    active_batch[i]->member.promote_actions.clear();
                }
                if (any_blob_reset) {
                    const auto base_env = memory_v3::make_v3_codec_env(state_->base_codec);
                    if (base_env.shared_blob_cache) base_env.shared_blob_cache->clear();
                }
                if (sent_new_profile && (any_published || any_ordinal_retry)) {
                    // Invalidate cached profiles so the next read/retry picks up newly added host profiles.
                    state_->loaded_profiles.reset();
                }
                for (auto& entry : active_batch) {
                    entry->settled = true;
                    if (entry->wait && !entry->cancelled) entry->wait->cancel();
                }
            } catch (...) {
                const auto err = std::current_exception();
                for (auto& entry : active_batch) {
                    entry->member.promote_actions.clear();
                    entry->error   = err;
                    entry->settled = true;
                    if (entry->wait && !entry->cancelled) entry->wait->cancel();
                }
            }
        }
    }

    std::shared_ptr<JsV3State>            state_;
    std::deque<std::shared_ptr<PendingCommit>> queue_;
    bool                                  flushing_ = false;
};

asio::awaitable<void> sync_write_codec_if_refreshed(
    JsV3State& state, const std::shared_ptr<const LoadedProfiles>& profiles,
    std::shared_ptr<const LoadedProfiles>& codec_profiles, WriteCodecSetup& codec_setup) {
    if (profiles == codec_profiles) co_return;
    codec_setup = state.prepare_write_codec(*profiles);
    co_await state.ensure_write_dictionary(codec_setup.write_profile);
    codec_profiles = profiles;
}

}  // namespace

struct JsV3Writes::Impl {
    Impl(std::shared_ptr<JsV3State> shared_state, std::shared_ptr<JsV3Reads> reads_ptr)
        : state(std::move(shared_state)),
          reads(std::move(reads_ptr)),
          coordinator(std::make_shared<BatchCommitCoordinator>(state)) {}

    std::shared_ptr<JsV3State>              state;
    std::shared_ptr<JsV3Reads>              reads;
    std::shared_ptr<BatchCommitCoordinator> coordinator;
};

JsV3Writes::JsV3Writes(std::shared_ptr<detail::JsV3State> state, std::shared_ptr<JsV3Reads> reads)
    : impl_(std::make_shared<Impl>(std::move(state), std::move(reads))) {}

JsV3Writes::~JsV3Writes() = default;

asio::awaitable<program::ProgramChildRelationOutcome> JsV3Writes::insert_child_relation(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    program::ProgramChildRecord child) {
    if (owner_scope.empty() || parent_run_id.empty()) {
        co_return program::ProgramChildRelationOutcome{program::ProgramChildRelationStatus::Refused,
                                                       program::ProgramChildRelationRefusal::Invalid, std::nullopt,
                                                       std::nullopt};
    }
    auto              self   = impl_;
    const std::string owner(owner_scope);
    const std::string parent(parent_run_id);

    for (std::size_t attempt = 0; attempt < kMaxCommitRetries; ++attempt) {
        auto            profiles       = co_await self->state->ensure_profiles(attempt > 0);
        auto            codec_profiles = profiles;
        WriteCodecSetup codec_setup    = self->state->prepare_write_codec(*profiles);
        co_await self->state->ensure_write_dictionary(codec_setup.write_profile);

        JsV3LayoutSnapshot snapshot(profiles->data_version);
        V2PrefetchCache    v2_cache(owner);
        ClaimSet           claims;
        bool               refresh_exhausted = false;

        std::optional<program::ProgramChildRelationOutcome> outcome;
        std::optional<SerializedMember>                     member;

        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            v2_cache.clear_pending();
            claims.clear();
            bool need_layout_fetch = false;
            bool need_v2_fetch     = false;
            bool need_refresh      = false;
            try {
                JsV3MixedReads mixed_reads(*self->state, *profiles, snapshot, owner, v2_cache, claims);
                const auto     rel_layout = mixed_reads.route_relation_stream(parent);
                auto           planned    = transition::plan_relation_insert(
                    mixed_reads, owner, parent, expected_parent_fence, child, false);
                if (planned.status != program::ProgramChildRelationStatus::Applied) {
                    outcome = program::ProgramChildRelationOutcome{
                        planned.status, planned.refusal, std::move(planned.row), std::move(planned.head)};
                    break;
                }
                const auto head_before =
                    mixed_reads.relation_head(parent, transition::TransitionReads::Lock::None);
                const bool parent_run_is_v2 =
                    planned.parent_read
                        ? (mixed_reads.route_run_stream(planned.parent_read->run_id) == StreamLayout::V2)
                        : false;
                if (planned.parent_read) mixed_reads.record_writer_fence(planned.parent_read->run_id, expected_parent_fence);

                JsV3ProvisionalStage stage(snapshot);
                auto write_plan = memory_v3::with_v3_read_scope(snapshot, [&](memory_v3::V3ScopedLayout scoped_layout) {
                    return memory_v3::plan_v3_relation(
                        stage, scoped_layout, self->state->write_codec_env(codec_setup, *profiles, snapshot),
                        memory_v3::RelationWrite{
                            owner, *planned.row, *planned.head, head_before, std::move(planned.parent_read),
                            rel_layout == StreamLayout::V2, parent_run_is_v2});
                });
                outcome = program::ProgramChildRelationOutcome{
                    planned.status, planned.refusal, std::move(planned.row), std::move(planned.head)};
                member = serialize_member_plan(
                    owner, stage, claims, std::move(write_plan), codec_setup.new_profile, profiles);
                break;
            } catch (const NeedAsyncFetch&) {
                need_layout_fetch = snapshot.has_pending_demand();
                need_v2_fetch     = v2_cache.has_pending();
                if (!need_layout_fetch && !need_v2_fetch) {
                    throw std::runtime_error("insert_child_relation threw NeedAsyncFetch without demand");
                }
            } catch (const record_v3::RecordV3Error& err) {
                if (!refresh_exhausted && err.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                    need_refresh = true;
                } else {
                    throw;
                }
            }
            if (need_layout_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await self->state->fulfill_demand(profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("insert_child_relation demand loop made no layout progress");
                }
            }
            if (need_v2_fetch) co_await v2_cache.fulfill(self->state->v2);
            if (need_refresh) {
                co_await self->state->refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
            co_await sync_write_codec_if_refreshed(*self->state, profiles, codec_profiles, codec_setup);
        }

        if (!outcome.has_value()) {
            throw std::runtime_error("insert_child_relation exceeded maximum demand rounds");
        }
        if (!member.has_value()) co_return *outcome;
        const auto verdict = co_await self->coordinator->submit(std::move(*member));
        if (verdict == HostCommitVerdict::Published) co_return *outcome;
        if (verdict == HostCommitVerdict::Collected) {
            throw std::runtime_error("insert_child_relation referenced a collected storage object");
        }
    }
    throw std::runtime_error("insert_child_relation exceeded maximum retry limit");
}

asio::awaitable<program::ProgramChildRelationOutcome> JsV3Writes::update_child_relation(
    std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
    std::optional<std::uint64_t> expected_row_version, program::ProgramChildRecord next) {
    if (owner_scope.empty() || parent_run_id.empty()) {
        co_return program::ProgramChildRelationOutcome{program::ProgramChildRelationStatus::Refused,
                                                       program::ProgramChildRelationRefusal::Invalid, std::nullopt,
                                                       std::nullopt};
    }
    auto              self   = impl_;
    const std::string owner(owner_scope);
    const std::string parent(parent_run_id);

    for (std::size_t attempt = 0; attempt < kMaxCommitRetries; ++attempt) {
        auto            profiles       = co_await self->state->ensure_profiles(attempt > 0);
        auto            codec_profiles = profiles;
        WriteCodecSetup codec_setup    = self->state->prepare_write_codec(*profiles);
        co_await self->state->ensure_write_dictionary(codec_setup.write_profile);

        JsV3LayoutSnapshot snapshot(profiles->data_version);
        V2PrefetchCache    v2_cache(owner);
        ClaimSet           claims;
        bool               refresh_exhausted = false;

        std::optional<program::ProgramChildRelationOutcome> outcome;
        std::optional<SerializedMember>                     member;

        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            v2_cache.clear_pending();
            claims.clear();
            bool need_layout_fetch = false;
            bool need_v2_fetch     = false;
            bool need_refresh      = false;
            try {
                JsV3MixedReads mixed_reads(*self->state, *profiles, snapshot, owner, v2_cache, claims);
                const auto     rel_layout = mixed_reads.route_relation_stream(parent);
                auto           planned    = transition::plan_relation_update(
                    mixed_reads, owner, parent, expected_parent_fence, expected_row_version, next, nullptr);
                if (planned.status != program::ProgramChildRelationStatus::Applied) {
                    outcome = program::ProgramChildRelationOutcome{
                        planned.status, planned.refusal, std::move(planned.row), std::move(planned.head)};
                    break;
                }
                const auto head_before =
                    mixed_reads.relation_head(parent, transition::TransitionReads::Lock::None);
                const bool parent_run_is_v2 =
                    planned.parent_read
                        ? (mixed_reads.route_run_stream(planned.parent_read->run_id) == StreamLayout::V2)
                        : false;
                if (planned.parent_read) mixed_reads.record_writer_fence(planned.parent_read->run_id, expected_parent_fence);

                JsV3ProvisionalStage stage(snapshot);
                auto write_plan = memory_v3::with_v3_read_scope(snapshot, [&](memory_v3::V3ScopedLayout scoped_layout) {
                    return memory_v3::plan_v3_relation(
                        stage, scoped_layout, self->state->write_codec_env(codec_setup, *profiles, snapshot),
                        memory_v3::RelationWrite{
                            owner, *planned.row, *planned.head, head_before, std::move(planned.parent_read),
                            rel_layout == StreamLayout::V2, parent_run_is_v2});
                });
                outcome = program::ProgramChildRelationOutcome{
                    planned.status, planned.refusal, std::move(planned.row), std::move(planned.head)};
                member = serialize_member_plan(
                    owner, stage, claims, std::move(write_plan), codec_setup.new_profile, profiles);
                break;
            } catch (const NeedAsyncFetch&) {
                need_layout_fetch = snapshot.has_pending_demand();
                need_v2_fetch     = v2_cache.has_pending();
                if (!need_layout_fetch && !need_v2_fetch) {
                    throw std::runtime_error("update_child_relation threw NeedAsyncFetch without demand");
                }
            } catch (const record_v3::RecordV3Error& err) {
                if (!refresh_exhausted && err.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                    need_refresh = true;
                } else {
                    throw;
                }
            }
            if (need_layout_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await self->state->fulfill_demand(profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("update_child_relation demand loop made no layout progress");
                }
            }
            if (need_v2_fetch) co_await v2_cache.fulfill(self->state->v2);
            if (need_refresh) {
                co_await self->state->refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
            co_await sync_write_codec_if_refreshed(*self->state, profiles, codec_profiles, codec_setup);
        }

        if (!outcome.has_value()) {
            throw std::runtime_error("update_child_relation exceeded maximum demand rounds");
        }
        if (!member.has_value()) co_return *outcome;
        const auto verdict = co_await self->coordinator->submit(std::move(*member));
        if (verdict == HostCommitVerdict::Published) co_return *outcome;
        if (verdict == HostCommitVerdict::Collected) {
            throw std::runtime_error("update_child_relation referenced a collected storage object");
        }
    }
    throw std::runtime_error("update_child_relation exceeded maximum retry limit");
}

namespace {

asio::awaitable<program::ProgramTransitionPublishResult> execute_publication_impl(
    std::shared_ptr<JsV3State> state, std::shared_ptr<BatchCommitCoordinator> coordinator,
    std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
    program::ProgramTransitionPublication publication, std::optional<program::ProgramExecutionLease> expected_lease,
    std::optional<program::ProgramExecutionLease> next_lease) {
    const auto vouched_publication = transition::prepare_vouched_transition(
        owner_scope, expected_journal_head, expected_fence, publication, nullptr, nullptr,
        expected_lease ? &*expected_lease : nullptr, next_lease ? &*next_lease : nullptr);
    if (!vouched_publication) co_return program::ProgramTransitionPublishResult::Conflict;

    const std::string      owner(owner_scope);
    const std::string      expected_head(expected_journal_head);
    const std::string_view publication_bytes = vouched_publication->text();
    const std::string      run_id            = publication.run_record.run_id();

    for (std::size_t attempt = 0; attempt < kMaxCommitRetries; ++attempt) {
        auto            profiles       = co_await state->ensure_profiles(attempt > 0);
        auto            codec_profiles = profiles;
        WriteCodecSetup codec_setup    = state->prepare_write_codec(*profiles);
        co_await state->ensure_write_dictionary(codec_setup.write_profile);

        JsV3LayoutSnapshot snapshot(profiles->data_version);
        V2PrefetchCache    v2_cache(owner);
        ClaimSet           claims;
        bool               refresh_exhausted = false;

        std::optional<program::ProgramTransitionPublishResult> immediate_result;
        std::optional<SerializedMember>                        prepared_member;

        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            v2_cache.clear_pending();
            claims.clear();
            bool need_layout_fetch = false;
            bool need_v2_fetch     = false;
            bool need_refresh      = false;
            try {
                JsV3MixedReads mixed_reads(*state, *profiles, snapshot, owner, v2_cache, claims);
                const auto     run_layout = mixed_reads.route_run_stream(run_id);
                mixed_reads.record_writer_fence(run_id, expected_fence);

                bool                                  seed_run_from_v2 = false;
                std::optional<program::ProgramResult>          v2_head_terminal_result;
                std::optional<memory_v3::CurrentRun>  current;
                if (run_layout == StreamLayout::V2) {
                    const auto& v2_head = v2_cache.run_pub_head(run_id);
                    if (v2_head) {
                        if (transition::writer_fence_is_below_stored(
                                expected_fence, v2_head->run_record.continuation().fence)) {
                            immediate_result = program::ProgramTransitionPublishResult::Stale;
                            break;
                        }
                        const auto& v2_lease = v2_cache.lease(run_id);
                        std::optional<program::MigrationPlan> v2_mig;
                        if (publication.migration_plan) v2_mig = v2_cache.migration_plan(run_id);
                        seed_run_from_v2        = true;
                        v2_head_terminal_result = v2_head->run_record.terminal_result();
                        current.emplace(memory_v3::CurrentRun{
                            v2_head->run_record, v2_head->journal_record, std::move(v2_mig), {}, v2_lease});
                    }
                } else if (run_layout != StreamLayout::Absent) {
                    const memory_v3::V3Reader reader(state->read_codec_env(*profiles), snapshot);
                    if (reader.writer_is_stale(owner, run_id, expected_fence)) {
                        immediate_result = program::ProgramTransitionPublishResult::Stale;
                        break;
                    }
                    current = reader.current_run(
                        owner, run_id, publication.journal_record.id, publication.migration_plan.has_value());
                }

                const program::ProgramExecutionLease* current_lease =
                    (current && current->lease) ? &*current->lease : nullptr;
                std::optional<transition::CurrentHead> head;
                if (current) head.emplace(current->head());

                transition::TransitionPlan plan;
                const transition::TransitionRequest request{
                    owner,
                    expected_head,
                    expected_fence,
                    publication,
                    publication_bytes,
                    nullptr,
                    nullptr,
                    expected_lease ? &*expected_lease : nullptr,
                    next_lease ? &*next_lease : nullptr,
                    false,
                    &*vouched_publication,
                };
                switch (transition::validate_transition(
                    request, head ? &*head : nullptr, current_lease, mixed_reads, plan)) {
                case transition::TransitionVerdict::Conflict:
                    immediate_result = program::ProgramTransitionPublishResult::Conflict;
                    break;
                case transition::TransitionVerdict::AlreadyPresent:
                    immediate_result = program::ProgramTransitionPublishResult::AlreadyPresent;
                    break;
                case transition::TransitionVerdict::Proceed:
                    break;
                }
                if (immediate_result.has_value()) break;

                bool seed_own_lineage_from_v2 = false;
                if (publication.run_lineage) {
                    seed_own_lineage_from_v2 =
                        (mixed_reads.route_lineage_stream(publication.run_lineage->lineage_id()) == StreamLayout::V2);
                }
                bool seed_source_lineage_from_v2 = false;
                const program::ProgramRunLineage* source_lin =
                    publication.fork_source_lineage
                        ? &*publication.fork_source_lineage
                        : (publication.recorded_replay_source_lineage ? &*publication.recorded_replay_source_lineage
                                                                      : nullptr);
                if (source_lin != nullptr) {
                    seed_source_lineage_from_v2 =
                        (mixed_reads.route_lineage_stream(source_lin->lineage_id()) == StreamLayout::V2);
                }

                bool seed_parent_relation_from_v2 = false;
                std::optional<program::ProgramChildRelationHead> parent_before;
                if (plan.relation_head) {
                    const std::string& p_id = plan.relation_head->data().parent_run_id;
                    seed_parent_relation_from_v2 =
                        (mixed_reads.route_relation_stream(p_id) == StreamLayout::V2);
                    parent_before = mixed_reads.relation_head(p_id, transition::TransitionReads::Lock::None);
                }

                bool seed_own_relation_from_v2 = false;
                std::optional<program::ProgramChildRelationHead> own_before;
                if (plan.closed_relation_head) {
                    const std::string& p_id = plan.closed_relation_head->data().parent_run_id;
                    seed_own_relation_from_v2 =
                        (mixed_reads.route_relation_stream(p_id) == StreamLayout::V2);
                    own_before = mixed_reads.relation_head(p_id, transition::TransitionReads::Lock::None);
                }

                bool own_relation_read_is_v2 = false;
                if (plan.own_relation_read && !plan.closed_relation_head) {
                    own_relation_read_is_v2 =
                        (mixed_reads.route_relation_stream(publication.run_record.logical_run_id()) == StreamLayout::V2);
                }

                JsV3ProvisionalStage stage(snapshot);
                auto write_plan = memory_v3::with_v3_read_scope(snapshot, [&](memory_v3::V3ScopedLayout scoped_layout) {
                    return memory_v3::plan_v3_publication(
                        stage, scoped_layout, state->write_codec_env(codec_setup, *profiles, snapshot),
                        memory_v3::PublicationWrite{
                            request,
                            plan,
                            std::move(parent_before),
                            std::move(own_before),
                            seed_run_from_v2,
                            seed_own_lineage_from_v2,
                            seed_source_lineage_from_v2,
                            seed_parent_relation_from_v2,
                            seed_own_relation_from_v2,
                            own_relation_read_is_v2,
                            v2_head_terminal_result,
                        });
                });
                prepared_member = serialize_member_plan(
                    owner, stage, claims, std::move(write_plan), codec_setup.new_profile, profiles,
                    seed_run_from_v2, seed_own_lineage_from_v2, seed_source_lineage_from_v2,
                    seed_parent_relation_from_v2, seed_own_relation_from_v2, own_relation_read_is_v2);
                break;
            } catch (const NeedAsyncFetch&) {
                need_layout_fetch = snapshot.has_pending_demand();
                need_v2_fetch     = v2_cache.has_pending();
                if (!need_layout_fetch && !need_v2_fetch) {
                    throw std::runtime_error("compare_publish threw NeedAsyncFetch without demand");
                }
            } catch (const record_v3::RecordV3Error& err) {
                if (!refresh_exhausted && err.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                    need_refresh = true;
                } else {
                    throw;
                }
            }
            if (need_layout_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await state->fulfill_demand(profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("compare_publish demand loop made no layout progress");
                }
            }
            if (need_v2_fetch) co_await v2_cache.fulfill(state->v2);
            if (need_refresh) {
                co_await state->refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
            co_await sync_write_codec_if_refreshed(*state, profiles, codec_profiles, codec_setup);
        }

        if (immediate_result.has_value()) co_return *immediate_result;
        if (!prepared_member.has_value()) {
            throw std::runtime_error("compare_publish exceeded maximum demand rounds");
        }
        const auto verdict = co_await coordinator->submit(std::move(*prepared_member));
        switch (verdict) {
        case HostCommitVerdict::Published:
            co_return program::ProgramTransitionPublishResult::Published;
        case HostCommitVerdict::Stale:
            co_return program::ProgramTransitionPublishResult::Stale;
        case HostCommitVerdict::Collected:
            co_return program::ProgramTransitionPublishResult::Collected;
        case HostCommitVerdict::RetryableConflict:
            co_return program::ProgramTransitionPublishResult::RetryableConflict;
        case HostCommitVerdict::Conflict:
        case HostCommitVerdict::OrdinalRetry:
            continue;
        }
    }
    throw std::runtime_error("compare_publish exceeded maximum CAS/ordinal retry limit");
}

asio::awaitable<program::ProgramTransitionPublishResult> execute_takeover_impl(
    std::shared_ptr<JsV3State> state, std::shared_ptr<BatchCommitCoordinator> coordinator,
    std::string_view owner_scope, std::string_view run_id_view, std::string_view expected_journal_head,
    std::uint64_t expected_fence, std::optional<program::ProgramExecutionLease> expected_lease) {
    if (!transition::valid_takeover_request(owner_scope, run_id_view, expected_journal_head, expected_fence)) {
        co_return program::ProgramTransitionPublishResult::Conflict;
    }

    const std::string owner(owner_scope);
    const std::string run_id(run_id_view);
    const std::string expected_head(expected_journal_head);

    for (std::size_t attempt = 0; attempt < kMaxCommitRetries; ++attempt) {
        auto            profiles       = co_await state->ensure_profiles(attempt > 0);
        auto            codec_profiles = profiles;
        WriteCodecSetup codec_setup    = state->prepare_write_codec(*profiles);
        co_await state->ensure_write_dictionary(codec_setup.write_profile);

        JsV3LayoutSnapshot snapshot(profiles->data_version);
        V2PrefetchCache    v2_cache(owner);
        ClaimSet           claims;
        bool               refresh_exhausted = false;

        std::optional<program::ProgramTransitionPublishResult> immediate_result;
        std::optional<SerializedMember>                        prepared_member;

        for (std::size_t round = 0; round < kMaxDemandRounds; ++round) {
            snapshot.clear_pending_demand();
            v2_cache.clear_pending();
            claims.clear();
            bool need_layout_fetch = false;
            bool need_v2_fetch     = false;
            bool need_refresh      = false;
            try {
                JsV3MixedReads mixed_reads(*state, *profiles, snapshot, owner, v2_cache, claims);
                const auto     run_layout = mixed_reads.route_run_stream(run_id);
                mixed_reads.record_writer_fence(run_id, expected_fence);
                if (run_layout == StreamLayout::Absent) {
                    immediate_result = program::ProgramTransitionPublishResult::Conflict;
                    break;
                }

                std::optional<program::ProgramRunRecord>     current_run;
                std::optional<program::ProgramJournalRecord> current_journal;
                bool                                         seed_run_from_v2 = false;
                std::optional<program::ProgramResult>                 v2_head_terminal_result;

                const memory_v3::V3Reader reader(state->read_codec_env(*profiles), snapshot);
                if (run_layout == StreamLayout::V2) {
                    const auto& v2_head = v2_cache.run_pub_head(run_id);
                    if (!v2_head) {
                        immediate_result = program::ProgramTransitionPublishResult::Conflict;
                        break;
                    }
                    if (transition::writer_fence_is_below_stored(
                            expected_fence, v2_head->run_record.continuation().fence)) {
                        immediate_result = program::ProgramTransitionPublishResult::Stale;
                        break;
                    }
                    const auto& v2_lease = v2_cache.lease(run_id);
                    if (!transition::takeover_lease_binds(
                            owner, v2_head->run_record, v2_lease ? &*v2_lease : nullptr,
                            expected_lease ? &*expected_lease : nullptr)) {
                        immediate_result = program::ProgramTransitionPublishResult::Conflict;
                        break;
                    }
                    seed_run_from_v2        = true;
                    v2_head_terminal_result = v2_head->run_record.terminal_result();
                    current_run             = v2_head->run_record;
                    current_journal         = v2_head->journal_record;
                } else {
                    if (reader.writer_is_stale(owner, run_id, expected_fence)) {
                        immediate_result = program::ProgramTransitionPublishResult::Stale;
                        break;
                    }
                    const auto current = reader.current_run(owner, run_id, {}, false);
                    if (!current ||
                        !transition::takeover_lease_binds(
                            owner, current->run_record, current->lease ? &*current->lease : nullptr,
                            expected_lease ? &*expected_lease : nullptr)) {
                        immediate_result = program::ProgramTransitionPublishResult::Conflict;
                        break;
                    }
                    current_run     = current->run_record;
                    current_journal = current->journal_record;
                }

                const auto lin_id = mixed_reads.run_lineage_id(run_id);
                bool seed_lineage_from_v2 = false;
                std::optional<program::ProgramRunLineage> current_lineage;
                if (lin_id) {
                    const auto lin_layout = mixed_reads.route_lineage_stream(*lin_id);
                    seed_lineage_from_v2  = (lin_layout == StreamLayout::V2);
                    current_lineage       = mixed_reads.lineage_head(*lin_id, transition::TransitionReads::Lock::Update);
                    if (!current_lineage) {
                        immediate_result = program::ProgramTransitionPublishResult::Conflict;
                        break;
                    }
                }

                const auto takeover = transition::prepare_takeover(
                    owner, run_id, expected_head, expected_fence, *current_run, *current_journal, current_lineage);
                if (!takeover) {
                    immediate_result = program::ProgramTransitionPublishResult::Conflict;
                    break;
                }

                JsV3ProvisionalStage stage(snapshot);
                auto write_plan = memory_v3::with_v3_read_scope(snapshot, [&](memory_v3::V3ScopedLayout scoped_layout) {
                    return memory_v3::plan_v3_takeover(
                        stage, scoped_layout, state->write_codec_env(codec_setup, *profiles, snapshot),
                        memory_v3::TakeoverWrite{
                            owner,
                            expected_head,
                            expected_fence,
                            *takeover,
                            expected_lease ? &*expected_lease : nullptr,
                            seed_run_from_v2,
                            seed_lineage_from_v2,
                            v2_head_terminal_result,
                        });
                });
                prepared_member = serialize_member_plan(
                    owner, stage, claims, std::move(write_plan), codec_setup.new_profile, profiles,
                    seed_run_from_v2, seed_lineage_from_v2);
                break;
            } catch (const NeedAsyncFetch&) {
                need_layout_fetch = snapshot.has_pending_demand();
                need_v2_fetch     = v2_cache.has_pending();
                if (!need_layout_fetch && !need_v2_fetch) {
                    throw std::runtime_error("compare_publish_takeover threw NeedAsyncFetch without demand");
                }
            } catch (const record_v3::RecordV3Error& err) {
                if (!refresh_exhausted && err.code() == record_v3::RecordV3ErrorCode::UnknownProfile) {
                    need_refresh = true;
                } else {
                    throw;
                }
            }
            if (need_layout_fetch) {
                const std::size_t before = snapshot.cached_entry_count();
                co_await state->fulfill_demand(profiles, snapshot, refresh_exhausted);
                if (snapshot.cached_entry_count() <= before) {
                    throw std::runtime_error("compare_publish_takeover demand loop made no layout progress");
                }
            }
            if (need_v2_fetch) co_await v2_cache.fulfill(state->v2);
            if (need_refresh) {
                co_await state->refresh_profiles_if_growing(profiles, snapshot, refresh_exhausted);
            }
            co_await sync_write_codec_if_refreshed(*state, profiles, codec_profiles, codec_setup);
        }

        if (immediate_result.has_value()) co_return *immediate_result;
        if (!prepared_member.has_value()) {
            throw std::runtime_error("compare_publish_takeover exceeded maximum demand rounds");
        }
        const auto verdict = co_await coordinator->submit(std::move(*prepared_member));
        switch (verdict) {
        case HostCommitVerdict::Published:
            co_return program::ProgramTransitionPublishResult::Published;
        case HostCommitVerdict::Stale:
            co_return program::ProgramTransitionPublishResult::Stale;
        case HostCommitVerdict::Collected:
            co_return program::ProgramTransitionPublishResult::Collected;
        case HostCommitVerdict::RetryableConflict:
            co_return program::ProgramTransitionPublishResult::RetryableConflict;
        case HostCommitVerdict::Conflict:
        case HostCommitVerdict::OrdinalRetry:
            continue;
        }
    }
    throw std::runtime_error("compare_publish_takeover exceeded maximum CAS/ordinal retry limit");
}

}  // namespace

asio::awaitable<program::ProgramTransitionPublishResult> JsV3Writes::compare_publish(
    std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
    program::ProgramTransitionPublication publication) {
    return execute_publication_impl(
        impl_->state, impl_->coordinator, owner_scope, expected_journal_head, expected_fence,
        std::move(publication), std::nullopt, std::nullopt);
}

asio::awaitable<program::ProgramTransitionPublishResult> JsV3Writes::compare_publish_execution(
    std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
    program::ProgramTransitionPublication publication, std::optional<program::ProgramExecutionLease> expected_lease,
    std::optional<program::ProgramExecutionLease> next_lease) {
    return execute_publication_impl(
        impl_->state, impl_->coordinator, owner_scope, expected_journal_head, expected_fence,
        std::move(publication), std::move(expected_lease), std::move(next_lease));
}

asio::awaitable<program::ProgramTransitionPublishResult> JsV3Writes::compare_publish_takeover(
    std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
    std::uint64_t expected_fence) {
    return execute_takeover_impl(
        impl_->state, impl_->coordinator, owner_scope, run_id, expected_journal_head, expected_fence, std::nullopt);
}

asio::awaitable<program::ProgramTransitionPublishResult> JsV3Writes::compare_publish_takeover_execution(
    std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
    std::uint64_t expected_fence, program::ProgramExecutionLease expected_lease) {
    return execute_takeover_impl(
        impl_->state, impl_->coordinator, owner_scope, run_id, expected_journal_head, expected_fence,
        std::move(expected_lease));
}

std::optional<JsV3ContextCacheStats> JsV3Writes::context_cache_stats() const {
#if defined(NEOGRAPH_PROGRAM_HAS_ZSTD)
    if (impl_ && impl_->state && impl_->state->stream_cache) {
        const auto& c = *impl_->state->stream_cache;
        return JsV3ContextCacheStats{
            c.size(), c.bytes(), c.budget_bytes(), c.hit_count(), c.miss_count(), c.eviction_count()};
    }
#endif
    return std::nullopt;
}

}  // namespace neograph::wasm

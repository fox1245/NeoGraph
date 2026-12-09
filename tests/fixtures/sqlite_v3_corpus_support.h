#pragma once

#include "memory_v3_reads_fixtures.h"
#include "record_v3_segment.h"
#include "sqlite_v3_corpus_inventory.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"
#include "sqlite_v3_writer.h"

#include <neograph/program/sqlite_transition_store.h>
#include <sqlite3.h>
#include <sqlite_v3_schema_generated.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace neograph::program::detail::sqlite_v3::corpus {

/// Deterministic temporary directory helper without clocks or random number generators.
class CorpusTempDir final {
public:
    explicit CorpusTempDir(std::string_view prefix = "neograph-sqlite-v3-corpus-") {
        static std::atomic<std::uint64_t> counter{0};
#if defined(_WIN32)
        const auto pid = static_cast<unsigned long>(::_getpid());
#else
        const auto pid = static_cast<unsigned long>(::getpid());
#endif
        std::vector<std::filesystem::path> roots;
#if defined(__linux__)
        {
            std::error_code ec;
            const std::filesystem::path shm("/dev/shm");
            if (std::filesystem::is_directory(shm, ec)) {
                const auto space = std::filesystem::space(shm, ec);
                if (!ec && space.available >= (64ULL << 20U)) {
                    const auto canon_shm = std::filesystem::canonical(shm, ec);
                    if (!ec) {
                        roots.push_back(canon_shm);
                    }
                }
            }
        }
#endif
        roots.push_back(std::filesystem::canonical(std::filesystem::temp_directory_path()));
        for (const auto& base : roots) {
            for (int attempt = 0; attempt < 10000; ++attempt) {
                const std::uint64_t seq = counter.fetch_add(1, std::memory_order_relaxed);
                std::filesystem::path candidate =
                    base / (std::string(prefix) + std::to_string(pid) + "-" + std::to_string(seq));
                std::error_code ec;
                if (std::filesystem::create_directory(candidate, ec)) {
                    path_ = std::move(candidate);
                    return;
                }
            }
        }
        throw std::runtime_error("failed to create corpus temporary directory");
    }

    ~CorpusTempDir() {
        if (!path_.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path_, ec);
        }
    }

    CorpusTempDir(const CorpusTempDir&)            = delete;
    CorpusTempDir& operator=(const CorpusTempDir&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::filesystem::path        file(std::string_view name) const { return path_ / name; }

private:
    std::filesystem::path path_;
};

/// Deterministic target selector derived from SHA-256 of `(key, seed)`.
inline std::size_t corpus_choice_index(std::string_view key, std::uint64_t seed, std::size_t count) {
    if (count == 0) {
        throw std::invalid_argument("corpus_choice_index requires non-zero count");
    }
    const std::string digest = SqliteStoreShadowAccess::sha256_bytes(std::string(key) + ":" + std::to_string(seed));
    std::uint64_t acc = 0;
    for (std::size_t i = 0; i < 8 && i < digest.size(); ++i) {
        acc = (acc << 8U) | static_cast<unsigned char>(digest[i]);
    }
    return static_cast<std::size_t>(acc % static_cast<std::uint64_t>(count));
}

inline SQLiteProgramTransitionStore::Options v3_store_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = schema::kV3WriteFormat;
    options.journal_mode = SQLiteProgramTransitionStore::JournalMode::Rollback;
    return options;
}

class OpenHookGuard final {
public:
    explicit OpenHookGuard(std::string path) : db_path_(std::move(path)) {}
    ~OpenHookGuard() { SqliteStoreShadowAccess::clear_open_hooks(db_path_); }
    OpenHookGuard(const OpenHookGuard&)            = delete;
    OpenHookGuard& operator=(const OpenHookGuard&) = delete;

private:
    std::string db_path_;
};

inline ProgramTransitionPublication make_emit_step(const ProgramTransitionPublication& previous,
                                                 std::int64_t                        time,
                                                 std::string_view                    tag) {
    auto pub = memory_v3::with_run_data(memory_v3::next_pub(previous, time), [](ProgramRunRecordData& data) {
        data.event_sequence += 1;
    });
    pub.events = {memory_v3::make_event(
        previous.run_record.run_id(),
        pub.run_record.event_sequence(),
        ProgramEventKind::Emit,
        ProgramEmitEvent{"root", neograph::json{{"tag", std::string(tag)}, {"seq", pub.run_record.event_sequence()}}},
        time)};
    return pub;
}

/// Per-run metadata recorded when building a clean v3 SQLite store.
struct CorpusRunInfo {
    std::string                                 owner_scope;
    std::string                                 run_id;
    std::string                                 lineage_id;
    std::string                                 first_lineage_head_id;
    std::string                                 head_journal_id;
    std::uint64_t                               fence = 1;
    bool                                        is_main = false;
    bool                                        is_lease_run = false;
    std::optional<ProgramExecutionLease>        active_lease;
    std::uint64_t                               next_command_seq = 1;
    std::optional<std::string>                  effect_id;
    std::optional<std::string>                  capsule_source_lineage_head_id;
    std::optional<ProgramTransitionPublication> head_publication;
    std::optional<ProgramRunLineage>            head_lineage;
};

/// Per-relation metadata recorded when building a clean v3 SQLite store.
struct CorpusRelationInfo {
    std::string   owner_scope;
    std::string   parent_run_id;
    std::string   child_run_id;
    std::uint64_t parent_fence = 1;
    std::uint64_t expected_row_version = 1;
    bool          started_child = true;
};

/// Recorded ground truth of a clean v3 SQLite store built with lineage, child relations, and events.
struct CleanCorpusStore {
    std::filesystem::path         db_path;
    std::string                   owner_scope = memory_v3::kOwner;
    std::string                   main_run_id = "corpus-main";
    std::string                   main_lineage_id;
    std::string                   first_lineage_head_id;
    std::string                   child_run_id = "corpus-child";
    std::string                   child_lineage_id;
    std::string                   peer_run_id = "corpus-peer";
    std::string                   peer_lineage_id;
    std::string                   unstarted_child_run_id = "corpus-peer-child-2";
    std::optional<ProgramTransitionPublication> main_head_publication;
    std::optional<ProgramRunLineage>            main_head_lineage;
    std::uint64_t                               main_fence = 1;
    std::uint64_t                 child_fence = 1;
    std::uint64_t                 next_relation_row_version = 2;
    std::vector<std::uint64_t>    expected_frame_sizes;
    std::uint64_t                 expected_main_run_segments = 0;
    std::uint64_t                 expected_main_events = 0;
    std::uint64_t                 expected_main_lineage_segments = 0;
    std::uint64_t                 expected_total_lineage_segments = 0;
    std::uint64_t                 expected_main_relation_segments = 0;
    std::vector<CorpusRunInfo>      runs;
    std::vector<CorpusRelationInfo> relations;
};

namespace detail_support {

inline ProgramRunLineage attach_initial_lineage_matching_depth(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = lineage;
    return lineage;
}

inline void publish_checked(SQLiteProgramTransitionStore& store,
                            std::string_view              owner_scope,
                            std::string_view              expected_head,
                            std::uint64_t                 fence,
                            ProgramTransitionPublication  publication,
                            std::string_view              label) {
    const auto res = store.compare_publish_sync(owner_scope, expected_head, fence, std::move(publication));
    if (res != ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("clean corpus publish failed at " + std::string(label) + ": " +
                                 std::string(publish_result_name(res)));
    }
}

inline void stage_and_commit_direct(sqlite3*                                   db,
                                    const SqliteV3Codec&                       codec,
                                    std::string_view                           owner_scope,
                                    const ProgramTransitionPublication&        pub,
                                    const GraphMigrationCapsule*               capsule,
                                    std::string_view                           expected_head) {
    const SqliteLayoutSource    source(db);
    const std::string           bytes = pub.serialize_canonical();
    const transition::TransitionRequest req{
        owner_scope, expected_head, 1, pub, bytes, nullptr, capsule, nullptr, nullptr, false};
    transition::TransitionPlan tplan;
    tplan.own_relation_read = transition::TransitionPlan::RelationHeadRead{std::nullopt};
    SqliteStage        stage(db);
    const auto         plan = memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
        return memory_v3::plan_v3_publication(
            stage, scoped_layout, codec.write_env(),
            memory_v3::PublicationWrite{req, tplan, std::nullopt, std::nullopt});
    });
    memory_v3::apply_v3_write_plan(stage, plan);
    const auto commit_res = commit_sqlite_stage(db, stage);
    if (!commit_res.ok()) {
        throw std::runtime_error("clean corpus direct stage commit failed: " + commit_res.verdict.detail);
    }
}

inline void append_main_steps(SQLiteProgramTransitionStore& store,
                              CleanCorpusStore&             out,
                              std::size_t                   count,
                              std::int64_t&                 time_ms,
                              std::string_view              tag_prefix) {
    for (std::size_t i = 0; i < count; ++i) {
        time_ms += 10;
        const std::string expected_head = out.main_head_publication->journal_record.id;
        auto next = make_emit_step(*out.main_head_publication, time_ms,
                                   std::string(tag_prefix) + "-" + std::to_string(i + 1));
        memory_v3::attach_same_generation_lineage(next, *out.main_head_lineage);
        out.main_head_lineage = *next.run_lineage;
        publish_checked(store, out.owner_scope, expected_head, out.main_fence, next, tag_prefix);
        out.main_head_publication = std::move(next);
        out.expected_main_run_segments += 1;
        out.expected_main_events += 1;
        out.expected_main_lineage_segments += 1;
        out.expected_total_lineage_segments += 1;
    }
}

inline void seed_child_and_peer(SQLiteProgramTransitionStore& store,
                                CleanCorpusStore&             out,
                                std::int64_t&                 time_ms,
                                std::uint64_t                 current_k) {
    const auto pub_child = memory_v3::child_record(out.child_run_id, memory_v3::leaf_grant(), out.main_run_id, 1,
                                                   ProgramChildState::Publishing);
    const auto ins = store.insert_child_relation_sync(out.owner_scope, out.main_run_id, out.main_fence, pub_child);
    if (ins.status != ProgramChildRelationStatus::Applied) {
        throw std::runtime_error("clean corpus child relation insert failed: " + std::string(to_string(ins.refusal)));
    }
    out.expected_main_relation_segments += 1;

    time_ms += 10;
    auto child_p1 = memory_v3::first_pub(out.child_run_id, memory_v3::leaf_grant(), time_ms, out.main_run_id, 1);
    const auto child_l1 = attach_initial_lineage_matching_depth(child_p1);
    out.child_lineage_id = child_l1.lineage_id();
    const auto disp_child = memory_v3::child_record(out.child_run_id, memory_v3::leaf_grant(), out.main_run_id, 1,
                                                    ProgramChildState::Dispatched);
    child_p1.child_relations        = ProgramChildRelationPart{};
    child_p1.child_relations->spawn = ProgramChildRelationSpawn{out.main_run_id, out.main_fence, disp_child};
    publish_checked(store, out.owner_scope, {}, out.child_fence, child_p1, "child-first");
    out.expected_main_relation_segments += 1;
    out.expected_total_lineage_segments += 1;

    time_ms += 10;
    auto child_p2 = make_emit_step(child_p1, time_ms, "child-emit");
    memory_v3::attach_same_generation_lineage(child_p2, child_l1);
    publish_checked(store, out.owner_scope, child_p1.journal_record.id, out.child_fence, child_p2,
                    "child-second");
    out.expected_total_lineage_segments += 1;

    out.runs.push_back(CorpusRunInfo{
        out.owner_scope, out.child_run_id, child_l1.lineage_id(), child_l1.id(), child_p2.journal_record.id,
        out.child_fence, false, false, std::nullopt, 1, std::nullopt, std::nullopt, child_p2, child_p2.run_lineage});
    out.relations.push_back(CorpusRelationInfo{
        out.owner_scope, out.main_run_id, out.child_run_id, out.main_fence, out.next_relation_row_version, true});

    time_ms += 10;
    auto peer_p1 = memory_v3::first_pub(out.peer_run_id, memory_v3::parent_budget(), time_ms);
    const auto peer_l1 = attach_initial_lineage_matching_depth(peer_p1);
    out.peer_lineage_id = peer_l1.lineage_id();
    publish_checked(store, out.owner_scope, {}, 1, peer_p1, "peer-first");
    out.expected_total_lineage_segments += 1;

    time_ms += 10;
    auto peer_p2 = make_emit_step(peer_p1, time_ms, "peer-emit");
    memory_v3::attach_same_generation_lineage(peer_p2, peer_l1);
    publish_checked(store, out.owner_scope, peer_p1.journal_record.id, 1, peer_p2, "peer-second");
    out.expected_total_lineage_segments += 1;

    const std::string peer_child_id = "corpus-peer-child";
    const auto peer_child = memory_v3::child_record(
        peer_child_id, memory_v3::leaf_grant(), out.peer_run_id, 1, ProgramChildState::Publishing);
    const auto peer_ins = store.insert_child_relation_sync(out.owner_scope, out.peer_run_id, 1, peer_child);
    if (peer_ins.status != ProgramChildRelationStatus::Applied) {
        throw std::runtime_error("clean corpus peer relation insert failed: " + std::string(to_string(peer_ins.refusal)));
    }
    const auto peer_child2 = memory_v3::child_record(
        out.unstarted_child_run_id, memory_v3::leaf_grant(), out.peer_run_id, 1, ProgramChildState::Publishing);
    const auto peer_ins2 = store.insert_child_relation_sync(out.owner_scope, out.peer_run_id, 1, peer_child2);
    if (peer_ins2.status != ProgramChildRelationStatus::Applied) {
        throw std::runtime_error("clean corpus peer relation 2 insert failed: " +
                                 std::string(to_string(peer_ins2.refusal)));
    }
    out.runs.push_back(CorpusRunInfo{
        out.owner_scope, out.peer_run_id, peer_l1.lineage_id(), peer_l1.id(), peer_p2.journal_record.id,
        1, false, false, std::nullopt, 1, std::nullopt, std::nullopt, peer_p2, peer_p2.run_lineage});
    out.relations.push_back(CorpusRelationInfo{out.owner_scope, out.peer_run_id, peer_child_id, 1, 1, false});

    // Lease + JavaScript command run: populates run_ref lease_id, lease_segment_sequence, latest_command_sequence.
    auto lease_r = memory_v3::kept_lease_run("corpus-lease");
    const auto lease_l1 = attach_initial_lineage_matching_depth(lease_r.start);
    const auto lease_res1 = store.compare_publish_execution_sync(
        out.owner_scope, {}, 1, lease_r.start, std::nullopt, lease_r.lease_first);
    if (lease_res1 != ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("clean corpus lease start publish failed");
    }
    auto lease_k1 = lease_r.kept_from_first;
    memory_v3::attach_same_generation_lineage(lease_k1, lease_l1);
    const auto lease_res2 = store.compare_publish_execution_sync(
        out.owner_scope, lease_r.start.journal_record.id, 1, lease_k1, lease_r.lease_first, lease_r.lease_first);
    if (lease_res2 != ProgramTransitionPublishResult::Published) {
        throw std::runtime_error("clean corpus lease keep publish failed");
    }
    out.expected_total_lineage_segments += 2;
    out.runs.push_back(CorpusRunInfo{
        out.owner_scope, "corpus-lease", lease_l1.lineage_id(), lease_l1.id(), lease_k1.journal_record.id,
        1, false, true, lease_r.lease_first, 2, std::nullopt, std::nullopt, lease_k1, lease_k1.run_lineage});

    // Interrupted effect run: populates effect_id_index.
    const auto eff_start = memory_v3::first_pub("corpus-effect", memory_v3::solo_budget(), 10);
    publish_checked(store, out.owner_scope, {}, 1, eff_start, "effect-first");
    const auto eff_pub = memory_v3::interrupted_effect_pub(eff_start, 20);
    publish_checked(store, out.owner_scope, eff_start.journal_record.id, 1, eff_pub, "effect-interrupted");
    out.runs.push_back(CorpusRunInfo{
        out.owner_scope, "corpus-effect", {}, {}, eff_pub.journal_record.id,
        1, false, false, std::nullopt, 1, eff_pub.effects.front().effect().effect_id(), std::nullopt,
        eff_pub, std::nullopt});

    sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
    const SqliteV3Codec direct_codec(db, memory_v3::config_with_k(current_k), false);

    // Child synthesis run: populates synthesis_head_index and generation_index under a distinct owner.
    auto synth_pub = record_v3_cases::child_synthesis_publication(false);
    {
        ProgramEvent synth_ev;
        synth_ev.sequence           = 1;
        synth_ev.timestamp_ms       = synth_pub.run_record.created_at_ms();
        synth_ev.run_id             = synth_pub.run_record.run_id();
        synth_ev.program_version_id = synth_pub.run_record.program_version_id();
        synth_ev.bundle_id          = synth_pub.run_record.bundle_id();
        synth_ev.operation_id       = "root";
        synth_ev.core_generation_id = memory_v3::digest('4');
        synth_ev.core_run_id =
            program_root_core_thread_id(synth_pub.run_record.run_id(), memory_v3::digest('4'));
        synth_ev.trace_id  = "trace-" + synth_pub.run_record.run_id();
        synth_ev.kind      = ProgramEventKind::Started;
        synth_ev.payload   = ProgramStartedEvent{synth_pub.run_record.remaining_budget()};
        synth_ev.attempt   = 1;
        synth_pub.events   = {ProgramEvent::create(std::move(synth_ev))};
    }
    stage_and_commit_direct(db, direct_codec, synth_pub.run_record.owner_scope(), synth_pub, nullptr, {});

    const auto& prev_srun = synth_pub.run_record;
    auto synth_j2 = ProgramJournalRecord::create({
        synth_pub.journal_record.id,
        prev_srun.run_id(),
        prev_srun.program_version_id(),
        prev_srun.bundle_id(),
        synth_pub.journal_record.sequence + 1,
        prev_srun.continuation(),
        prev_srun.remaining_budget(),
        synth_pub.journal_record.inflight_reservation,
        synth_pub.journal_record.core_checkpoint,
        20});
    auto synth_rdata          = memory_v3::copy_run_record_data(prev_srun);
    synth_rdata.journal_head  = synth_j2.id;
    synth_rdata.updated_at_ms = 20;
    ProgramTransitionPublication synth_p2{
        ProgramRunRecord::create(std::move(synth_rdata)), std::move(synth_j2), {}, {}};
    memory_v3::attach_same_generation_lineage(synth_p2, *synth_pub.run_lineage);
    stage_and_commit_direct(
        db, direct_codec, prev_srun.owner_scope(), synth_p2, nullptr, synth_pub.journal_record.id);
    out.expected_total_lineage_segments += 2;
    out.runs.push_back(CorpusRunInfo{
        std::string(prev_srun.owner_scope()),
        prev_srun.run_id(),
        synth_pub.run_lineage->lineage_id(),
        synth_pub.run_lineage->id(),
        synth_p2.journal_record.id,
        1,
        false,
        false,
        std::nullopt,
        1,
        std::nullopt,
        std::nullopt,
        synth_p2,
        synth_p2.run_lineage});

    // Safe-point capsule run: populates capsule_index under a distinct owner.
    const auto& capsule = record_v3_cases::graph_migration_capsule();
    const std::string cap_owner(capsule.owner_scope());
    const auto cap_start = memory_v3::with_run_data(
        memory_v3::first_pub(capsule.source_run_id(), memory_v3::solo_budget(), 10),
        [&](ProgramRunRecordData& d) {
            d.owner_scope            = cap_owner;
            d.invocation.owner_scope = cap_owner;
        });
    stage_and_commit_direct(db, direct_codec, cap_owner, cap_start, nullptr, {});
    const auto cap_next = memory_v3::next_pub(cap_start, 20);
    stage_and_commit_direct(db, direct_codec, cap_owner, cap_next, &capsule, cap_start.journal_record.id);
    out.runs.push_back(CorpusRunInfo{
        cap_owner,
        capsule.source_run_id(),
        {},
        {},
        cap_next.journal_record.id,
        1,
        false,
        false,
        std::nullopt,
        1,
        std::nullopt,
        capsule.source_lineage_head_id(),
        cap_next,
        std::nullopt});
}

inline void finalize_main_run_info(CleanCorpusStore& out) {
    out.runs.insert(
        out.runs.begin(),
        CorpusRunInfo{out.owner_scope,
                      out.main_run_id,
                      out.main_lineage_id,
                      out.first_lineage_head_id,
                      out.main_head_publication->journal_record.id,
                      out.main_fence,
                      true,
                      false,
                      std::nullopt,
                      1,
                      std::nullopt,
                      std::nullopt,
                      out.main_head_publication,
                      out.main_head_lineage});
}

}  // namespace detail_support

/// Builds a clean v3 SQLite store whose main run spans frame sizes 1, 2, and 8 with lineage, relations, and events.
inline CleanCorpusStore build_clean_corpus_store(const std::filesystem::path& db_path) {
    memory_v3::ScopedSimulatedClock clock;
    OpenHookGuard hook_guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [](record_v3::Configuration& cfg) { cfg.restart_frame_k = 1; });

    CleanCorpusStore out;
    out.db_path = db_path;
    out.expected_frame_sizes = {1, 2, 8};

    SQLiteProgramTransitionStore store(db_path.string(), v3_store_options());
    sqlite3_exec(SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;", nullptr, nullptr, nullptr);
    std::int64_t time_ms = 10;

    // Frame size 1: two single-segment frames on main run and lineage.
    auto main_p1 = memory_v3::first_pub(out.main_run_id, memory_v3::parent_budget(), time_ms);
    out.main_head_lineage = detail_support::attach_initial_lineage_matching_depth(main_p1);
    out.main_lineage_id = out.main_head_lineage->lineage_id();
    out.first_lineage_head_id = out.main_head_lineage->id();
    detail_support::publish_checked(store, out.owner_scope, {}, out.main_fence, main_p1, "main-k1-1");
    out.main_head_publication = std::move(main_p1);
    out.expected_main_run_segments = 1;
    out.expected_main_events = 1;
    out.expected_main_lineage_segments = 1;
    out.expected_total_lineage_segments = 1;
    detail_support::append_main_steps(store, out, 1, time_ms, "main-k1");

    // Frame size 2: auxiliary runs/relations and four main segments (two complete k=2 frames).
    SqliteStoreShadowAccess::reconfigure_write_codec(store, memory_v3::config_with_k(2), true);
    detail_support::seed_child_and_peer(store, out, time_ms, 2);
    detail_support::append_main_steps(store, out, 4, time_ms, "main-k2");

    // Frame size 8: ten main segments (one complete k=8 frame plus a two-segment open frame).
    SqliteStoreShadowAccess::reconfigure_write_codec(store, memory_v3::config_with_k(8), true);
    detail_support::append_main_steps(store, out, 10, time_ms, "main-k8");
    detail_support::finalize_main_run_info(out);

    {
        sqlite3* db = SqliteStoreShadowAccess::database_handle(store);
        char*    err = nullptr;
        const int rc = sqlite3_exec(
            db,
            "INSERT INTO migration_state(owner_scope, migration_name, status, pass_count, reencoded_runs, "
            "reencoded_lineages, reencoded_relations, skipped_live, skipped_seeded, detail) "
            "VALUES('corpus-owner', 'v2-to-v3-finished-runs-v1', 2, 1, 0, 0, 0, 0, 0, 'corpus-baseline');"
            "INSERT INTO reencoded_stream(owner_ordinal, stream_kind, subject_ordinal, head_sequence, initial_sequence) "
            "VALUES((SELECT MIN(ordinal) FROM owner), 1, 9999, 2, 1);"
            "INSERT INTO shared_blob(owner_ordinal, digest, codec, raw_bytes_len, max_rel_depth, body) "
            "VALUES((SELECT MIN(ordinal) FROM owner), zeroblob(32), 0, 4, 0, X'01020304');"
            "INSERT INTO segment_blob_edge(owner_ordinal, src_stream_kind, src_subject_ordinal, src_sequence, blob_digest) "
            "VALUES((SELECT MIN(ordinal) FROM owner), 1, (SELECT MIN(ordinal) FROM run), 1, zeroblob(32));",
            nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            const std::string msg = err != nullptr ? err : "failed seeding migration tables";
            if (err != nullptr) sqlite3_free(err);
            throw std::runtime_error(msg);
        }
    }

    return out;
}

/// Builds a clean v3 SQLite store written uniformly at one restart frame size `restart_frame_k`.
inline CleanCorpusStore build_clean_corpus_store_single_frame_k(const std::filesystem::path& db_path,
                                                                std::uint64_t                restart_frame_k) {
    memory_v3::ScopedSimulatedClock clock;
    OpenHookGuard hook_guard(db_path.string());
    SqliteStoreShadowAccess::set_next_open_configuration_hook(
        db_path.string(), [restart_frame_k](record_v3::Configuration& cfg) {
            cfg.restart_frame_k = static_cast<std::int64_t>(restart_frame_k);
        });

    CleanCorpusStore out;
    out.db_path = db_path;
    out.expected_frame_sizes = {restart_frame_k};

    SQLiteProgramTransitionStore store(db_path.string(), v3_store_options());
    sqlite3_exec(SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;", nullptr, nullptr, nullptr);
    std::int64_t time_ms = 10;

    auto main_p1 = memory_v3::first_pub(out.main_run_id, memory_v3::parent_budget(), time_ms);
    out.main_head_lineage = detail_support::attach_initial_lineage_matching_depth(main_p1);
    out.main_lineage_id = out.main_head_lineage->lineage_id();
    out.first_lineage_head_id = out.main_head_lineage->id();
    detail_support::publish_checked(store, out.owner_scope, {}, out.main_fence, main_p1, "single-k-first");
    out.main_head_publication = std::move(main_p1);
    out.expected_main_run_segments = 1;
    out.expected_main_events = 1;
    out.expected_main_lineage_segments = 1;
    out.expected_total_lineage_segments = 1;

    detail_support::seed_child_and_peer(store, out, time_ms, restart_frame_k);
    detail_support::append_main_steps(store, out, 9, time_ms, "single-k");
    detail_support::finalize_main_run_info(out);
    return out;
}

enum class CorpusEntry : std::uint8_t {
    StoreOpen,
    PointReadHead,
    Replay,
    VerifyStoredHistory,
    WriteOnStream,
};

inline constexpr std::array<CorpusEntry, 5> kAllCorpusEntries = {
    CorpusEntry::StoreOpen,
    CorpusEntry::PointReadHead,
    CorpusEntry::Replay,
    CorpusEntry::VerifyStoredHistory,
    CorpusEntry::WriteOnStream,
};

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"
#elif defined(_MSC_VER)
#pragma warning(push)
#pragma warning(error : 4062)
#endif

inline std::string_view entry_name(CorpusEntry entry) noexcept {
    switch (entry) {
        case CorpusEntry::StoreOpen: return "StoreOpen";
        case CorpusEntry::PointReadHead: return "PointReadHead";
        case CorpusEntry::Replay: return "Replay";
        case CorpusEntry::VerifyStoredHistory: return "VerifyStoredHistory";
        case CorpusEntry::WriteOnStream: return "WriteOnStream";
    }
    return "Unknown";
}

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

struct EntryResult {
    CorpusEntry                        entry = CorpusEntry::StoreOpen;
    bool                               has_finding = false;
    TypedReason                        reason;
    std::optional<SqliteV3ErrorReason> outer_sqlite_reason;
    std::string                        detail;
};

struct EntryReadTrace {
    std::map<std::string, std::set<std::string, std::less<>>, std::less<>> named_columns_by_table;

    [[nodiscard]] bool saw_named_read_on(std::string_view table) const {
        const auto it = named_columns_by_table.find(table);
        return it != named_columns_by_table.end() && !it->second.empty();
    }

    [[nodiscard]] bool saw_named_column(std::string_view table, std::string_view column) const {
        const auto it = named_columns_by_table.find(table);
        return it != named_columns_by_table.end() && it->second.count(column) != 0;
    }
};

namespace detail_entry {

inline int sqlite_read_authorizer(void*       user_data,
                                  int         action_code,
                                  const char* arg1,
                                  const char* arg2,
                                  const char* /*db_name*/,
                                  const char* /*trigger_or_view*/) {
    if (action_code == SQLITE_READ && user_data != nullptr && arg1 != nullptr && arg2 != nullptr &&
        arg2[0] != '\0') {
        auto* trace = static_cast<EntryReadTrace*>(user_data);
        trace->named_columns_by_table[std::string(arg1)].emplace(arg2);
    }
    return SQLITE_OK;
}

class SqliteAuthorizerGuard final {
public:
    SqliteAuthorizerGuard(sqlite3* db, EntryReadTrace* trace, sqlite3* reader_db = nullptr)
        : db_(db),
          reader_db_(reader_db != db ? reader_db : nullptr),
          active_(trace != nullptr && (db_ != nullptr || reader_db_ != nullptr)) {
        if (active_) {
            if (db_ != nullptr) sqlite3_set_authorizer(db_, &sqlite_read_authorizer, trace);
            if (reader_db_ != nullptr) sqlite3_set_authorizer(reader_db_, &sqlite_read_authorizer, trace);
        }
    }
    ~SqliteAuthorizerGuard() {
        if (active_) {
            if (reader_db_ != nullptr) sqlite3_set_authorizer(reader_db_, nullptr, nullptr);
            if (db_ != nullptr) sqlite3_set_authorizer(db_, nullptr, nullptr);
        }
    }
    SqliteAuthorizerGuard(const SqliteAuthorizerGuard&)            = delete;
    SqliteAuthorizerGuard& operator=(const SqliteAuthorizerGuard&) = delete;

private:
    sqlite3* db_        = nullptr;
    sqlite3* reader_db_ = nullptr;
    bool     active_    = false;
};

inline void replay_streams_directly(const CleanCorpusStore& baseline, sqlite3* db) {
    SqliteLayoutSource source(db);
    SqliteV3Codec      codec(db, record_v3::schema_data().configuration, false);
    const auto         env = codec.env();

    std::set<std::pair<std::string, std::string>> replayed_lineages;
    for (const auto& run : baseline.runs) {
        const auto owner_ord = source.find_owner(run.owner_scope);
        if (!owner_ord) {
            continue;
        }
        if (const auto run_ord = source.find_run(*owner_ord, run.run_id)) {
            memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                (void)memory_v3::replay_v3_run_stream(scoped_layout, env, *run_ord);
            });
        }
        if (!run.lineage_id.empty() && replayed_lineages.emplace(run.owner_scope, run.lineage_id).second) {
            if (const auto lin_ord = source.find_lineage(*owner_ord, run.lineage_id)) {
                memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                    (void)memory_v3::replay_v3_lineage_stream(scoped_layout, env, *lin_ord);
                });
            }
        }
    }

    std::set<std::pair<std::string, std::string>> replayed_relations;
    for (const auto& rel : baseline.relations) {
        if (!replayed_relations.emplace(rel.owner_scope, rel.parent_run_id).second) {
            continue;
        }
        const auto owner_ord = source.find_owner(rel.owner_scope);
        if (!owner_ord) {
            continue;
        }
        if (const auto parent_ord = source.find_run(*owner_ord, rel.parent_run_id)) {
            memory_v3::with_v3_read_scope(source, [&](memory_v3::V3ScopedLayout scoped_layout) {
                (void)memory_v3::replay_v3_relation_stream(scoped_layout, env,
                                                           memory_v3::RelationSubject{*parent_ord});
            });
        }
    }
}

}  // namespace detail_entry

/// Executes one reader or writer `entry` against an isolated copy of `source_db` and records any typed finding.
inline EntryResult run_entry_on_store(const CleanCorpusStore&      baseline,
                                      const std::filesystem::path& source_db,
                                      CorpusEntry                  entry,
                                      const std::filesystem::path& scratch_dir,
                                      EntryReadTrace*              read_trace = nullptr) {
    EntryResult result;
    result.entry = entry;

    std::filesystem::create_directories(scratch_dir);
    const std::filesystem::path copy_db = scratch_dir / (std::string(entry_name(entry)) + ".db");
    std::filesystem::copy_file(source_db, copy_db, std::filesystem::copy_options::overwrite_existing);
    for (const std::string_view suffix : {"-wal", "-shm", "-journal"}) {
        std::error_code ec;
        std::filesystem::remove(copy_db.string() + std::string(suffix), ec);
    }

    try {
        switch (entry) {
            case CorpusEntry::StoreOpen: {
                std::optional<OpenHookGuard> open_guard;
                if (read_trace != nullptr) {
                    open_guard.emplace(copy_db.string());
                    SqliteStoreShadowAccess::set_next_open_pragma_hook(
                        copy_db.string(), [read_trace](sqlite3* db) {
                            sqlite3_set_authorizer(db, &detail_entry::sqlite_read_authorizer, read_trace);
                        });
                }
                SQLiteProgramTransitionStore store(copy_db.string(), v3_store_options());
                detail_entry::SqliteAuthorizerGuard auth_cleanup(
                    SqliteStoreShadowAccess::database_handle(store), read_trace,
                    SqliteStoreShadowAccess::reader_database_handle(store));
                break;
            }
            case CorpusEntry::PointReadHead: {
                SQLiteProgramTransitionStore store(copy_db.string(), v3_store_options());
                detail_entry::SqliteAuthorizerGuard auth_guard(
                    SqliteStoreShadowAccess::database_handle(store), read_trace,
                    SqliteStoreShadowAccess::reader_database_handle(store));
                std::set<std::pair<std::string, std::string>> read_lineages;
                for (const auto& r : baseline.runs) {
                    (void)store.load_sync(r.owner_scope, r.run_id);
                    (void)store.latest_sync(r.owner_scope, r.run_id);
                    (void)store.load_run_publication_head_sync(r.owner_scope, r.run_id);
                    (void)store.load_command_publication_head_sync(r.owner_scope, r.run_id);
                    (void)store.load_execution_lease_sync(r.owner_scope, r.run_id);
                    (void)store.load_migration_plan_sync(r.owner_scope, r.run_id);
                    (void)store.load_run_lineage_sync(r.owner_scope, r.run_id);
                    if (!r.lineage_id.empty() && read_lineages.emplace(r.owner_scope, r.lineage_id).second) {
                        (void)store.load_lineage_sync(r.owner_scope, r.lineage_id);
                    }
                    if (r.capsule_source_lineage_head_id.has_value()) {
                        (void)store.load_graph_migration_capsule_sync(
                            r.owner_scope, r.run_id, *r.capsule_source_lineage_head_id);
                    }
                    if (r.effect_id.has_value()) {
                        const auto reads = SqliteStoreShadowAccess::make_transition_reads(store, r.owner_scope);
                        (void)reads->effect_id_published(r.run_id, *r.effect_id);
                    }
                }
                std::set<std::pair<std::string, std::string>> read_rel_heads;
                for (const auto& rel : baseline.relations) {
                    if (read_rel_heads.emplace(rel.owner_scope, rel.parent_run_id).second) {
                        (void)store.load_child_relation_head_sync(rel.owner_scope, rel.parent_run_id);
                    }
                    (void)store.load_child_relation_sync(rel.owner_scope, rel.parent_run_id, rel.child_run_id);
                }
                break;
            }
            case CorpusEntry::Replay: {
                SQLiteProgramTransitionStore store(copy_db.string(), v3_store_options());
                detail_entry::SqliteAuthorizerGuard auth_guard(
                    SqliteStoreShadowAccess::database_handle(store), read_trace,
                    SqliteStoreShadowAccess::reader_database_handle(store));
                std::set<std::pair<std::string, std::string>> read_lineages;
                for (const auto& r : baseline.runs) {
                    (void)store.load_events_sync(r.owner_scope, r.run_id, 0);
                    (void)store.load_effects_sync(r.owner_scope, r.run_id, 0);
                    (void)store.load_javascript_commands_sync(r.owner_scope, r.run_id, 0);
                    (void)store.load_context_publications_sync(r.owner_scope, r.run_id, 0);
                    (void)store.load_child_syntheses_sync(r.owner_scope, r.run_id);
                    (void)store.load_hook_outbox_entries_sync(r.owner_scope, r.run_id);
                    if (!r.lineage_id.empty() && read_lineages.emplace(r.owner_scope, r.lineage_id).second) {
                        (void)store.load_lineage_head_sync(r.owner_scope, r.lineage_id, r.first_lineage_head_id);
                        (void)store.load_generation_sync(r.owner_scope, r.lineage_id, 1);
                        (void)store.load_generation_initial_publication_sync(r.owner_scope, r.lineage_id, 1);
                    }
                    if (r.capsule_source_lineage_head_id.has_value()) {
                        (void)store.load_graph_migration_capsule_sync(
                            r.owner_scope, r.run_id, *r.capsule_source_lineage_head_id);
                    }
                }
                std::set<std::pair<std::string, std::string>> read_relations;
                for (const auto& rel : baseline.relations) {
                    if (read_relations.emplace(rel.owner_scope, rel.parent_run_id).second) {
                        (void)store.load_child_relations_sync(rel.owner_scope, rel.parent_run_id, false);
                    }
                }
                detail_entry::replay_streams_directly(baseline, SqliteStoreShadowAccess::database_handle(store));
                break;
            }
            case CorpusEntry::VerifyStoredHistory: {
                SQLiteProgramTransitionStore store(copy_db.string(), v3_store_options());
                detail_entry::SqliteAuthorizerGuard auth_guard(
                    SqliteStoreShadowAccess::database_handle(store), read_trace,
                    SqliteStoreShadowAccess::reader_database_handle(store));
                for (const auto& r : baseline.runs) {
                    store.verify_stored_history_sync(r.owner_scope, r.run_id);
                }
                break;
            }
            case CorpusEntry::WriteOnStream: {
                std::optional<memory_v3::ScopedSimulatedClock> local_clock;
                if (::neograph::async::detail::simulated_clock_for_testing() == nullptr) {
                    local_clock.emplace();
                }
                SQLiteProgramTransitionStore store(copy_db.string(), v3_store_options());
                sqlite3_exec(
                    SqliteStoreShadowAccess::database_handle(store), "PRAGMA synchronous = OFF;", nullptr, nullptr,
                    nullptr);
                detail_entry::SqliteAuthorizerGuard auth_guard(
                    SqliteStoreShadowAccess::database_handle(store), read_trace,
                    SqliteStoreShadowAccess::reader_database_handle(store));
                for (const auto& r : baseline.runs) {
                    if (r.is_main && r.head_publication.has_value()) {
                        const auto head        = store.load_command_publication_head_sync(r.owner_scope, r.run_id);
                        const auto cur_lineage = store.load_run_lineage_sync(r.owner_scope, r.run_id);
                        const ProgramTransitionPublication base_pub =
                            head.has_value()
                                ? ProgramTransitionPublication{head->run_record, head->journal_record, {}, {}}
                                : *r.head_publication;
                        auto next = make_emit_step(
                            base_pub, base_pub.run_record.updated_at_ms() + 10, "write-on-stream");
                        if (cur_lineage.has_value()) {
                            memory_v3::attach_same_generation_lineage(next, *cur_lineage);
                        } else if (!head.has_value() && r.head_lineage.has_value()) {
                            memory_v3::attach_same_generation_lineage(next, *r.head_lineage);
                        }
                        const std::string   expected_head  = head ? head->journal_record.id : r.head_journal_id;
                        const std::uint64_t expected_fence = head ? head->journal_record.continuation.fence : r.fence;
                        const ProgramTransitionPublishResult pub_res = store.compare_publish_sync(
                            r.owner_scope, expected_head, expected_fence, std::move(next));
                        if (pub_res != ProgramTransitionPublishResult::Published) {
                            result.has_finding = true;
                            result.reason      = pub_res;
                            result.detail      = "compare_publish_sync refused on " + r.run_id + ": " +
                                            std::string(publish_result_name(pub_res));
                            return result;
                        }
                    } else if (r.is_lease_run && r.head_publication.has_value() && r.active_lease.has_value()) {
                        const auto head        = store.load_command_publication_head_sync(r.owner_scope, r.run_id);
                        const auto cur_lineage = store.load_run_lineage_sync(r.owner_scope, r.run_id);
                        const auto cur_lease   = store.load_execution_lease_sync(r.owner_scope, r.run_id);
                        const ProgramTransitionPublication base_pub =
                            head.has_value()
                                ? ProgramTransitionPublication{head->run_record, head->journal_record, {}, {}}
                                : *r.head_publication;
                        const std::uint64_t next_cmd_seq =
                            head.has_value()
                                ? (head->latest_command.has_value() ? head->latest_command->sequence() + 1 : 1)
                                : r.next_command_seq;
                        auto next = memory_v3::keep_pub(
                            base_pub, base_pub.run_record.updated_at_ms() + 10, next_cmd_seq);
                        if (cur_lineage.has_value()) {
                            memory_v3::attach_same_generation_lineage(next, *cur_lineage);
                        } else if (!head.has_value() && r.head_lineage.has_value()) {
                            memory_v3::attach_same_generation_lineage(next, *r.head_lineage);
                        }
                        const auto&         lease_to_use   = cur_lease.has_value() ? cur_lease : r.active_lease;
                        const std::string   expected_head  = head ? head->journal_record.id : r.head_journal_id;
                        const std::uint64_t expected_fence = head ? head->journal_record.continuation.fence : r.fence;
                        const ProgramTransitionPublishResult lease_res = store.compare_publish_execution_sync(
                            r.owner_scope, expected_head, expected_fence, std::move(next), lease_to_use,
                            lease_to_use);
                        if (lease_res != ProgramTransitionPublishResult::Published) {
                            result.has_finding = true;
                            result.reason      = lease_res;
                            result.detail      = "compare_publish_execution_sync refused on " + r.run_id + ": " +
                                            std::string(publish_result_name(lease_res));
                            return result;
                        }
                    }
                }
                for (const auto& rel : baseline.relations) {
                    const auto parent_head = store.load_run_publication_head_sync(rel.owner_scope, rel.parent_run_id);
                    const auto cur_rel =
                        store.load_child_relation_sync(rel.owner_scope, rel.parent_run_id, rel.child_run_id);
                    const bool started =
                        cur_rel.has_value() ? (cur_rel->child().state != ProgramChildState::Publishing)
                                            : rel.started_child;
                    const std::uint64_t parent_fence =
                        parent_head.has_value() ? parent_head->journal_record.continuation.fence : rel.parent_fence;
                    const std::uint64_t expected_ver =
                        cur_rel.has_value() ? cur_rel->row_version() : rel.expected_row_version;
                    auto next_rec = memory_v3::child_record(
                        rel.child_run_id, memory_v3::leaf_grant(), rel.parent_run_id, 1,
                        started ? ProgramChildState::Cancelled : ProgramChildState::Dispatched);
                    if (started) {
                        next_rec.terminal_result = record_v3_cases::relation_child_result(
                            rel.child_run_id, ProgramTerminalStatus::Cancelled);
                    }
                    const auto rel_out = store.update_child_relation_sync(
                        rel.owner_scope, rel.parent_run_id, parent_fence, expected_ver, std::move(next_rec));
                    if (rel_out.status != ProgramChildRelationStatus::Applied) {
                        result.has_finding = true;
                        result.reason      = rel_out.refusal;
                        result.detail      = "update_child_relation_sync refused on " + rel.parent_run_id + ": " +
                                        std::string(to_string(rel_out.refusal));
                        return result;
                    }
                }
                for (const auto& r : baseline.runs) {
                    if (r.is_main || r.is_lease_run) {
                        continue;
                    }
                    const auto          head           = store.load_run_publication_head_sync(r.owner_scope, r.run_id);
                    const std::string   expected_head  = head ? head->journal_record.id : r.head_journal_id;
                    const std::uint64_t expected_fence = head ? head->journal_record.continuation.fence : r.fence;
                    const ProgramTransitionPublishResult tk_res = store.compare_publish_takeover_sync(
                        r.owner_scope, r.run_id, expected_head, expected_fence);
                    if (tk_res != ProgramTransitionPublishResult::Published) {
                        result.has_finding = true;
                        result.reason      = tk_res;
                        result.detail      = "compare_publish_takeover_sync refused on " + r.run_id + ": " +
                                        std::string(publish_result_name(tk_res));
                        return result;
                    }
                }
                {
                    const auto peer_head =
                        store.load_run_publication_head_sync(baseline.owner_scope, baseline.peer_run_id);
                    const std::int64_t next_time =
                        peer_head.has_value() ? peer_head->run_record.updated_at_ms() + 10 : 100;
                    const std::uint64_t peer_fence =
                        peer_head.has_value() ? peer_head->journal_record.continuation.fence : 2;
                    auto child2_p1 = memory_v3::first_pub(
                        baseline.unstarted_child_run_id, memory_v3::leaf_grant(), next_time, baseline.peer_run_id, 1);
                    (void)detail_support::attach_initial_lineage_matching_depth(child2_p1);
                    const auto disp_child2 = memory_v3::child_record(
                        baseline.unstarted_child_run_id, memory_v3::leaf_grant(), baseline.peer_run_id, 1,
                        ProgramChildState::Dispatched);
                    child2_p1.child_relations        = ProgramChildRelationPart{};
                    child2_p1.child_relations->spawn =
                        ProgramChildRelationSpawn{baseline.peer_run_id, peer_fence, disp_child2};
                    const ProgramTransitionPublishResult init_res = store.compare_publish_sync(
                        baseline.owner_scope, {}, 1, std::move(child2_p1));
                    if (init_res != ProgramTransitionPublishResult::Published) {
                        result.has_finding = true;
                        result.reason      = init_res;
                        result.detail      = "compare_publish_sync refused on " + baseline.unstarted_child_run_id + ": " +
                                        std::string(publish_result_name(init_res));
                        return result;
                    }
                }
                break;
            }
        }
    } catch (const SqliteStageRefused& err) {
        result.has_finding = true;
        result.reason = err.verdict().kind;
        result.outer_sqlite_reason = err.reason();
        result.detail = err.what();
    } catch (const SqliteV3Error& err) {
        result.has_finding = true;
        result.reason = err.reason();
        result.outer_sqlite_reason = err.reason();
        result.detail = err.what();
    } catch (const memory_v3::StoredSegmentCorrupt& err) {
        result.has_finding = true;
        result.reason = err.reason();
        result.detail = err.what();
    } catch (const record_v3::RecordV3Error& err) {
        result.has_finding = true;
        result.reason = err.code();
        result.detail = err.what();
    } catch (const memory_v3::HistoryCorrupt& err) {
        result.has_finding = true;
        result.reason = err.reason();
        result.detail = err.what();
    } catch (const memory_v3::WriteRefused& err) {
        result.has_finding = true;
        result.reason = err.reason();
        result.detail = err.what();
    } catch (const std::exception& err) {
        result.has_finding = true;
        result.reason = UntypedException{};
        result.detail = err.what();
    }
    return result;
}

}  // namespace neograph::program::detail::sqlite_v3::corpus

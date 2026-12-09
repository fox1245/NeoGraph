// The PostgreSQL store and the binary record layout. Reads: the script transactions are written to PostgreSQL by the
// writer (the mirror fixture), and a store opened on the same database answers every public read as the in-memory layout
// of the pair does; streams of the older layout are read beside them, and a stream held in both is refused. Writes: every
// store call of the scripts is made on a PostgreSQL store and on an SQLite store, both of write format 3, which answer as
// the in-memory store does and hold the same rows.

#include "fixtures/postgres_v3_mirror.h"
#include "fixtures/unique_temp_dir.h"
#include "postgres_v3_mixed_reads.h"
#include "postgres_v3_seed.h"
#include "publication_plan.h"
#include "sqlite_v3_store_shadow.h"
#include "store_method_counters.h"

#include <neograph/json.h>
#include <neograph/program/postgres_transition_store.h>
#include <neograph/program/sqlite_transition_store.h>

#include <sys/socket.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/resource.h>
#include <sys/wait.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <limits>
#include <thread>
#include <typeinfo>

namespace neograph::program::detail::postgres_v3 {
namespace {

PostgreSQLProgramTransitionStore::Options v2_store_options() {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = schema::kV2WriteFormat;
    return options;
}

PostgreSQLProgramTransitionStore::Options v3_store_options() {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = schema::kV3WriteFormat;
    return options;
}

// The outcome of one read: its value as text, or the type of what it threw (a stored history that both layouts refuse is
// refused by both alike).
template <class Read>
std::string outcome_of(Read&& read) {
    try {
        return "value " + test_support::text(read());
    } catch (const std::exception& error) {
        return std::string("threw ") + typeid(error).name();
    }
}

// Every public read of `store` against the in-memory layout of the pair, for the subjects the pair has touched.
void compare_store_reads(const mv3::Both& b, const PgMirror::Written& written,
                         const PostgreSQLProgramTransitionStore& store, test_support::Differences& found) {
    test_support::ShadowSubjects subjects = mv3::subjects_of_both(b);
    subjects.runs.insert(written.runs.begin(), written.runs.end());
    subjects.lineages.insert(written.lineages.begin(), written.lineages.end());
    for (const auto& [lineage, heads] : written.lineage_heads) {
        subjects.lineage_heads[lineage].insert(heads.begin(), heads.end());
    }
    const mv3::MemoryV3Reader reader(b.v3);
    const std::string&        o = subjects.owner;
    const auto same = [&](const std::string& what, auto&& from_layout, auto&& from_store) {
        const std::string expected = outcome_of(from_layout);
        const std::string actual   = outcome_of(from_store);
        if (expected != actual) found.push_back(what + ": the layout gives " + expected + "; the store gives " + actual);
    };
    std::set<std::string> run_ids = subjects.runs;
    run_ids.insert("no-such-run");
    std::set<std::string> kids = subjects.children;
    kids.insert(subjects.runs.begin(), subjects.runs.end());
    for (const std::string& r : run_ids) {
        const std::string at = "run '" + r + "' ";
        same(at + "load", [&] { return reader.run(o, r); }, [&] { return store.load_sync(o, r); });
        same(at + "latest", [&] { return reader.latest(o, r); }, [&] { return store.latest_sync(o, r); });
        same(at + "run publication head",
             [&] {
                 const auto head = reader.run_publication_head(o, r);
                 return head ? std::optional<ProgramRunRecord>(head->run_record) : std::nullopt;
             },
             [&] {
                 const auto head = store.load_run_publication_head_sync(o, r);
                 return head ? std::optional<ProgramRunRecord>(head->run_record) : std::nullopt;
             });
        same(at + "command publication head",
             [&] {
                 const auto head = reader.command_publication_head(o, r);
                 return head ? head->latest_command : std::nullopt;
             },
             [&] {
                 const auto head = store.load_command_publication_head_sync(o, r);
                 return head ? head->latest_command : std::nullopt;
             });
        for (const std::uint64_t after : subjects.afters) {
            const std::string from = " after " + std::to_string(after);
            same(at + "events" + from, [&] { return reader.events(o, r, after); },
                 [&] { return store.load_events_sync(o, r, after); });
            same(at + "effects" + from, [&] { return reader.effects(o, r, after); },
                 [&] { return store.load_effects_sync(o, r, after); });
            same(at + "commands" + from, [&] { return reader.javascript_commands(o, r, after); },
                 [&] { return store.load_javascript_commands_sync(o, r, after); });
            same(at + "contexts" + from, [&] { return reader.context_publications(o, r, after); },
                 [&] { return store.load_context_publications_sync(o, r, after); });
        }
        same(at + "syntheses", [&] { return reader.child_syntheses(o, r); },
             [&] { return store.load_child_syntheses_sync(o, r); });
        same(at + "hooks", [&] { return reader.hook_outbox_entries(o, r); },
             [&] { return store.load_hook_outbox_entries_sync(o, r); });
        same(at + "migration plan", [&] { return reader.migration_plan(o, r); },
             [&] { return store.load_migration_plan_sync(o, r); });
        same(at + "run lineage", [&] { return reader.run_lineage(o, r); }, [&] { return store.load_run_lineage_sync(o, r); });
        same(at + "lease", [&] { return reader.execution_lease(o, r); },
             [&] { return store.load_execution_lease_sync(o, r); });
        same(at + "relation head", [&] { return reader.child_relation_head(o, r); },
             [&] { return store.load_child_relation_head_sync(o, r); });
        same(at + "relation rows", [&] { return reader.child_relations(o, r, false); },
             [&] { return store.load_child_relations_sync(o, r, false); });
        same(at + "open relation rows", [&] { return reader.child_relations(o, r, true); },
             [&] { return store.load_child_relations_sync(o, r, true); });
        for (const std::string& c : kids) {
            same(at + "relation row of " + c, [&] { return reader.child_relation(o, r, c); },
                 [&] { return store.load_child_relation_sync(o, r, c); });
        }
        same(at + "verified history",
             [&] {
                 (void)reader.context_publications(o, r, 0);
                 (void)reader.hook_outbox_entries(o, r);
                 return std::optional<std::string>(reader.run(o, r) ? "held" : "absent");
             },
             [&] {
                 store.verify_stored_history_sync(o, r);
                 return std::optional<std::string>(store.load_sync(o, r) ? "held" : "absent");
             });
    }
    std::set<std::string> lineage_ids = subjects.lineages;
    lineage_ids.insert("no-such-lineage");
    for (const std::string& l : lineage_ids) {
        const std::string at = "lineage '" + l + "' ";
        same(at + "lineage", [&] { return reader.lineage(o, l); }, [&] { return store.load_lineage_sync(o, l); });
        std::set<std::string> heads{"sha256:not-a-head"};
        if (const auto known = subjects.lineage_heads.find(l); known != subjects.lineage_heads.end()) {
            heads.insert(known->second.begin(), known->second.end());
        }
        for (const std::string& h : heads) {
            same(at + "head " + h, [&] { return reader.lineage_head(o, l, h); },
                 [&] { return store.load_lineage_head_sync(o, l, h); });
            for (const std::string& r : subjects.runs) {
                same(at + "capsule of " + r + " at " + h, [&] { return reader.graph_migration_capsule(o, r, h); },
                     [&] { return store.load_graph_migration_capsule_sync(o, r, h); });
            }
        }
        for (std::uint64_t g = 0; g <= 4; ++g) {
            same(at + "generation " + std::to_string(g), [&] { return reader.generation(o, l, g); },
                 [&] { return store.load_generation_sync(o, l, g); });
            same(at + "generation initial publication " + std::to_string(g),
                 [&] { return reader.generation_initial_publication(o, l, g); },
                 [&] { return store.load_generation_initial_publication_sync(o, l, g); });
        }
    }
}

// A store of the v3 format on the mirror's database, opened again whenever the mirror starts a database for a pair.
class StoreOnMirror {
public:
    StoreOnMirror(const PgMirror& mirror, std::string url) : mirror_(mirror), url_(std::move(url)) {}
    PostgreSQLProgramTransitionStore& get() {
        if (!store_ || pair_ != mirror_.pairs()) {
            store_.reset();
            store_ = std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options());
            pair_  = mirror_.pairs();
        }
        return *store_;
    }

private:
    const PgMirror&                                   mirror_;
    std::string                                       url_;
    std::unique_ptr<PostgreSQLProgramTransitionStore> store_;
    std::uint64_t                                     pair_ = 0;
};

class PostgresV3StoreDbTest : public PostgresV3WriterDbTest {};

using StoreReadsParam = std::tuple<std::uint64_t, std::size_t>;
class PostgresV3StoreReadsDifferentialDbTest : public PostgresV3WriterDbTest,
                                               public ::testing::WithParamInterface<StoreReadsParam> {};

TEST_P(PostgresV3StoreReadsDifferentialDbTest, EveryScriptReadsTheSameThroughTheStoreAsTheInMemoryLayout) {
    const auto [frame_k, script_index] = GetParam();
    const auto                     scripts = mv3::differential_scripts();
    const mv3::DifferentialScript& script  = scripts.at(script_index);
    PgMirror                       mirror(conn(), std::nullopt);
    StoreOnMirror                  store(mirror, url_);
    std::uint64_t                  compared = 0;
    mirror.after_write = [&](mv3::Both& b, const std::string& label) {
        test_support::Differences found;
        compare_store_reads(b, mirror.written, store.get(), found);
        for (const std::string& entry : found) ADD_FAILURE() << "after " << label << ": " << entry;
        ++compared;
    };
    std::unique_ptr<mv3::ScopedSimulatedClock> clock;
    if (script.needs_simulated_clock) clock = std::make_unique<mv3::ScopedSimulatedClock>();
    script.run(frame_k);
    EXPECT_GT(compared, 0U);
}

INSTANTIATE_TEST_SUITE_P(
    Scripts, PostgresV3StoreReadsDifferentialDbTest,
    ::testing::Combine(::testing::Values(1ULL, 2ULL, 8ULL),
                       ::testing::Range<std::size_t>(0, mv3::differential_scripts().size())),
    [](const ::testing::TestParamInfo<StoreReadsParam>& info) {
        return "k" + std::to_string(std::get<0>(info.param)) + "_" +
               std::string(mv3::differential_scripts().at(std::get<1>(info.param)).name);
    });

ProgramTransitionPublication publish_run(mv3::Both& b, const std::string& run_id, std::size_t segments) {
    auto pub = mv3::first_pub(run_id, mv3::solo_budget(), 10);
    mv3::step_publish(b, run_id + " 1", pub);
    for (std::size_t n = 2; n <= segments; ++n) {
        pub = mv3::next_pub(pub, static_cast<std::int64_t>(10 * n));
        mv3::step_publish(b, run_id + " " + std::to_string(n), pub);
    }
    return pub;
}

TEST_F(PostgresV3StoreDbTest, AStoreHeadReadFromAKeptFrameIsOnePipelineAndComparesTheFrameBySegmentDigests) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "kept-read", 4);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PGconn* const                    store_conn = PostgresStoreTestAccess::connection_handle(store);
    const auto                       stats0     = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto                       wire0      = detail::wire_counters_of(store_conn);
    const auto                       cold       = store.latest_sync(mv3::kOwner, "kept-read");
    const auto                       stats1     = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto                       wire1      = detail::wire_counters_of(store_conn);
    const auto                       kept       = store.latest_sync(mv3::kOwner, "kept-read");
    const auto                       stats2     = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto                       wire2      = detail::wire_counters_of(store_conn);
    ASSERT_TRUE(kept.has_value());
    EXPECT_EQ(test_support::text(cold), test_support::text(kept));
    EXPECT_GT(stats1.checks, stats0.checks) << "the first read did not build the frame from the stored segments";
    EXPECT_EQ(stats1.kept_streams, 1U) << "the first read kept no frame";
    EXPECT_EQ(stats2.checks, stats1.checks) << "the read from the kept frame checked entries again";
    EXPECT_EQ(stats2.digest_kept, stats1.digest_kept + 1) << "the second read was not answered from the kept frame";
    EXPECT_EQ((wire1 - wire0).round_trips, 1U) << "a cold head read is not one pipeline";
    EXPECT_EQ((wire2 - wire1).round_trips, 1U) << "a kept head read is not one pipeline";
    EXPECT_GT(stats2.digest_checks, stats1.digest_checks)
        << "the kept frame was used without comparing the segments it was built from";
    std::cout << "[postgres-v3-store] head read: cold " << (wire1 - wire0).statements << " statements / "
              << (wire1 - wire0).round_trips << " round trips, kept " << (wire2 - wire1).statements << " / "
              << (wire2 - wire1).round_trips << "\n";
}

// The counters a measurement reads from a store (the fan-out benchmark prints them per child) move by what one read
// sends on the store's connection and by what that read did with kept frames: a cold read builds its frame, the same
// read again is answered from the kept frame after comparing the frame's segments by digest.
TEST_F(PostgresV3StoreDbTest, TheStoreCountersMoveAsOneReadMovesThem) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "counted-read", 4);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PGconn* const                    store_conn = PostgresStoreTestAccess::connection_handle(store);
    const auto read_both = [&] {
        return std::make_pair(PostgresStoreTestAccess::store_counters(store),
                              std::make_pair(detail::wire_counters_of(store_conn),
                                             PostgresStoreTestAccess::v3_scope_stats(store)));
    };
    const auto [c0, own0] = read_both();
    ASSERT_TRUE(store.latest_sync(mv3::kOwner, "counted-read").has_value());
    const auto [c1, own1] = read_both();
    ASSERT_TRUE(store.latest_sync(mv3::kOwner, "counted-read").has_value());
    const auto [c2, own2] = read_both();
    for (const auto& [before, after, own_before, own_after, what] :
         {std::tuple{c0, c1, own0, own1, "the cold read"}, std::tuple{c1, c2, own1, own2, "the kept read"}}) {
        const auto wire = after.wire - before.wire;
        const auto own  = own_after.first - own_before.first;
        EXPECT_GT(wire.round_trips, 0U) << what;
        EXPECT_GT(wire.statements, 0U) << what;
        EXPECT_EQ(wire.round_trips, own.round_trips) << what;
        EXPECT_EQ(wire.statements, own.statements) << what;
        EXPECT_EQ(wire.pipeline_syncs, own.pipeline_syncs) << what;
        EXPECT_EQ(after.scopes.kept - before.scopes.kept, own_after.second.kept - own_before.second.kept) << what;
        EXPECT_EQ(after.scopes.cold - before.scopes.cold, own_after.second.cold - own_before.second.cold) << what;
        EXPECT_EQ(after.scopes.digest_checks - before.scopes.digest_checks,
                  own_after.second.digest_checks - own_before.second.digest_checks)
            << what;
    }
    EXPECT_GT(c1.scopes.cold, c0.scopes.cold) << "the first read did not count its frame as built cold";
    EXPECT_GT(c2.scopes.kept, c1.scopes.kept) << "the second read was not counted as answered from the kept frame";
    EXPECT_GT(c2.scopes.digest_checks, c1.scopes.digest_checks) << "the kept read compared no segment by digest";
}

// ---------------------------------------------------------------------------------------------------------------------
// The store's reads of the binary layout: one pipeline each.
// ---------------------------------------------------------------------------------------------------------------------

// What one read of a store sent and did: its round trips and statements on the store's connection, the read pipelines,
// how often a read was sent again, and the lookups its rows did not hold.
struct ReadCost {
    detail::PgWireCounters wire;
    std::uint64_t          pipelines = 0;
    std::uint64_t          retries   = 0;
    std::uint64_t          misses    = 0;
    std::uint64_t          counted   = 0;  // the store's own statements (`statements_sent`)
};

template <class Read>
ReadCost cost_of(PostgreSQLProgramTransitionStore& store, Read&& read) {
    PGconn* const conn       = PostgresStoreTestAccess::connection_handle(store);
    const auto    wire0      = detail::wire_counters_of(conn);
    const auto    pipelines0 = PostgresStoreTestAccess::v3_read_pipelines(store);
    const auto    retries0   = PostgresStoreTestAccess::v3_read_retries(store);
    const auto    misses0    = PostgresStoreTestAccess::v3_read_misses(store);
    const auto    counted0   = store.statements_sent();
    read();
    return ReadCost{detail::wire_counters_of(conn) - wire0, PostgresStoreTestAccess::v3_read_pipelines(store) - pipelines0,
                    PostgresStoreTestAccess::v3_read_retries(store) - retries0,
                    PostgresStoreTestAccess::v3_read_misses(store) - misses0, store.statements_sent() - counted0};
}

// An absent stream's read: its pipeline alone (the snapshot shows the stream in neither layout).
constexpr std::uint64_t kAbsentReadRoundTrips = 1;

// Every read kind a child of a fan-out makes, on the shapes it makes them: one round trip, or two where the segments
// it reads name peers its first pipeline did not read (the read is sent once more, whole, with them). The answers are
// the in-memory layout's.
TEST_F(PostgresV3StoreDbTest, EachReadKindIsOnePipelineAndAnotherOnlyForPeers) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    mv3::step_publish(b, "increment", s.increment);
    mv3::step_publish(b, "child", s.child);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const mv3::MemoryV3Reader        reader(b.v3);
    const std::string&               o          = mv3::kOwner;
    const std::string                lineage_id = s.parent.run_lineage->lineage_id();
    struct Kind {
        std::string                          name;
        std::function<std::string()>         from_store;
        std::function<std::string()>         from_layout;
        std::uint64_t                        most_round_trips;
    };
    const std::vector<Kind> kinds{
        {"load(parent)", [&] { return test_support::text(store.load_sync(o, "parent")); },
         [&] { return test_support::text(reader.run(o, "parent")); }, 2},
        {"load_run_publication_head(parent)",
         [&] { return test_support::text(std::optional<ProgramRunRecord>(store.load_run_publication_head_sync(o, "parent")->run_record)); },
         [&] { return test_support::text(std::optional<ProgramRunRecord>(reader.run_publication_head(o, "parent")->run_record)); }, 2},
        {"load_javascript_commands(parent)", [&] { return test_support::text(store.load_javascript_commands_sync(o, "parent", 0)); },
         [&] { return test_support::text(reader.javascript_commands(o, "parent", 0)); }, 2},
        {"load_run_lineage(parent)", [&] { return test_support::text(store.load_run_lineage_sync(o, "parent")); },
         [&] { return test_support::text(reader.run_lineage(o, "parent")); }, 2},
        {"load_lineage(parent's)", [&] { return test_support::text(store.load_lineage_sync(o, lineage_id)); },
         [&] { return test_support::text(reader.lineage(o, lineage_id)); }, 2},
        {"load_generation(parent's, 1)", [&] { return test_support::text(store.load_generation_sync(o, lineage_id, 1)); },
         [&] { return test_support::text(reader.generation(o, lineage_id, 1)); }, 2},
        {"load_child_relation_head(parent)", [&] { return test_support::text(store.load_child_relation_head_sync(o, "parent")); },
         [&] { return test_support::text(reader.child_relation_head(o, "parent")); }, 2},
        {"load_child_relation(parent, stored child)",
         [&] { return test_support::text(store.load_child_relation_sync(o, "parent", "child-1")); },
         [&] { return test_support::text(reader.child_relation(o, "parent", "child-1")); }, 2},
        {"load_child_relation(parent, child not stored)",
         [&] { return test_support::text(store.load_child_relation_sync(o, "parent", "child-unknown")); },
         [&] { return test_support::text(reader.child_relation(o, "parent", "child-unknown")); }, 1},
        {"load_child_relation(a parent without children)",
         [&] { return test_support::text(store.load_child_relation_sync(o, "child-1", "child-unknown")); },
         [&] { return test_support::text(reader.child_relation(o, "child-1", "child-unknown")); }, kAbsentReadRoundTrips},
        {"load(absent run)", [&] { return test_support::text(store.load_sync(o, "no-such-run")); },
         [&] { return test_support::text(reader.run(o, "no-such-run")); }, kAbsentReadRoundTrips},
    };
    for (const Kind& kind : kinds) {
        std::string answer;
        const ReadCost cost = cost_of(store, [&] { answer = kind.from_store(); });
        EXPECT_EQ(answer, kind.from_layout()) << kind.name;
        EXPECT_LE(cost.wire.round_trips, kind.most_round_trips) << kind.name;
        EXPECT_LE(cost.retries, 1U) << kind.name << ": sent again more than once";
        EXPECT_EQ(cost.wire.round_trips, cost.pipelines) << kind.name << ": a round trip that is not a read's pipeline";
        std::cout << "[postgres-v3-store] " << kind.name << ": " << cost.wire.round_trips << " round trips, "
                  << cost.wire.statements << " statements, " << cost.wire.pipeline_syncs << " pipelines, "
                  << cost.retries << " sent again, " << cost.misses << " lookups not held, " << cost.counted
                  << " counted" << (cost.retries ? ", last not held: " + PostgresStoreTestAccess::v3_last_read_miss(store) : "")
                  << "\n";
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// What each read sends and what its lookups use.
// ---------------------------------------------------------------------------------------------------------------------

const char* statement_name(PostgresSeedStatement statement) {
    switch (statement) {
        case PostgresSeedStatement::LockSession: return "LockSession";
        case PostgresSeedStatement::AfterSessionHold: return "AfterSessionHold";
        case PostgresSeedStatement::Begin: return "Begin";
        case PostgresSeedStatement::LockTransaction: return "LockTransaction";
        case PostgresSeedStatement::UnlockSession: return "UnlockSession";
        case PostgresSeedStatement::Profiles: return "Profiles";
        case PostgresSeedStatement::TransactionId: return "TransactionId";
        case PostgresSeedStatement::Injected: return "Injected";
        case PostgresSeedStatement::ResolveOwner: return "ResolveOwner";
        case PostgresSeedStatement::ResolveLineage: return "ResolveLineage";
        case PostgresSeedStatement::ResolveRun: return "ResolveRun";
        case PostgresSeedStatement::ResolveRunLineage: return "ResolveRunLineage";
        case PostgresSeedStatement::LockLineageRef: return "LockLineageRef";
        case PostgresSeedStatement::LockRunRef: return "LockRunRef";
        case PostgresSeedStatement::LockRelationRef: return "LockRelationRef";
        case PostgresSeedStatement::Run: return "Run";
        case PostgresSeedStatement::RunIndexRows: return "RunIndexRows";
        case PostgresSeedStatement::RunLineage: return "RunLineage";
        case PostgresSeedStatement::RunLineageGenerations: return "RunLineageGenerations";
        case PostgresSeedStatement::Lineage: return "Lineage";
        case PostgresSeedStatement::Generations: return "Generations";
        case PostgresSeedStatement::Generation: return "Generation";
        case PostgresSeedStatement::Relation: return "Relation";
        case PostgresSeedStatement::Children: return "Children";
        case PostgresSeedStatement::EffectIds: return "EffectIds";
        case PostgresSeedStatement::RelationHead: return "RelationHead";
        case PostgresSeedStatement::RelationRow: return "RelationRow";
        case PostgresSeedStatement::Segments: return "Segments";
        case PostgresSeedStatement::Ref: return "Ref";
        case PostgresSeedStatement::ReencodedStream: return "ReencodedStream";
        case PostgresSeedStatement::SharedBlobs: return "SharedBlobs";
        case PostgresSeedStatement::Commit: return "Commit";
    }
    return "?";
}

const char* lookup_name(PostgresSeedLookup lookup) {
    switch (lookup) {
        case PostgresSeedLookup::Owner: return "owner";
        case PostgresSeedLookup::RunOrdinal: return "run ordinal";
        case PostgresSeedLookup::RunOwner: return "run owner";
        case PostgresSeedLookup::RunLineage: return "run lineage";
        case PostgresSeedLookup::RunRef: return "run ref";
        case PostgresSeedLookup::LineageOrdinal: return "lineage ordinal";
        case PostgresSeedLookup::LineageOwner: return "lineage owner";
        case PostgresSeedLookup::LineageRef: return "lineage ref";
        case PostgresSeedLookup::RelationRef: return "relation ref";
        case PostgresSeedLookup::EffectRow: return "effect row";
        case PostgresSeedLookup::SynthesisRow: return "synthesis row";
        case PostgresSeedLookup::CapsuleRow: return "capsule row";
        case PostgresSeedLookup::Generation: return "generation";
        case PostgresSeedLookup::ChildRow: return "child row";
        case PostgresSeedLookup::Children: return "children";
        case PostgresSeedLookup::SegmentColumns: return "segment columns";
        case PostgresSeedLookup::Head: return "head";
        case PostgresSeedLookup::RunSegment: return "run segment";
        case PostgresSeedLookup::LineageSegment: return "lineage segment";
        case PostgresSeedLookup::RelationSegment: return "relation segment";
        case PostgresSeedLookup::Presence: return "presence";
        case PostgresSeedLookup::FirstSequence: return "first sequence";
    }
    return "?";
}

// What one store read sent, pipeline by pipeline, and the lookups made of each pipeline's rows.
struct ReadTrace {
    ReadCost                     cost;
    std::vector<PostgresSeedLog> pipelines;
    std::string                  answer;
};

template <class Read>
ReadTrace trace_of(PostgreSQLProgramTransitionStore& store, Read&& read) {
    PostgresStoreTestAccess::record_v3_reads(store, true);
    (void)PostgresStoreTestAccess::take_v3_read_log(store);
    ReadTrace trace;
    trace.cost      = cost_of(store, [&] { trace.answer = read(); });
    trace.pipelines = PostgresStoreTestAccess::take_v3_read_log(store);
    return trace;
}

std::string describe(const ReadTrace& trace) {
    std::string out = std::to_string(trace.cost.wire.round_trips) + " round trips, " +
                      std::to_string(trace.cost.wire.statements) + " statements, " + std::to_string(trace.cost.retries) +
                      " sent again, " + std::to_string(trace.cost.misses) + " lookups not held";
    for (std::size_t i = 0; i < trace.pipelines.size(); ++i) {
        out += "\n    pipeline " + std::to_string(i + 1) + ":";
        for (const auto statement : trace.pipelines[i].statements) out += std::string(" ") + statement_name(statement);
        out += "\n      lookups:";
        for (const auto& [lookup, count] : trace.pipelines[i].lookups) {
            out += std::string(" ") + lookup_name(lookup) + " " + std::to_string(count) + ";";
        }
    }
    return out;
}

// Every store read that goes through a read's pipeline, by the subjects it names.
struct ReadSubjects {
    std::string parent;
    std::string child;
    std::string lineage;
    std::string lineage_head;
};

// One store read: its name, whether it names the run it is given, and the call.
struct NamedRead {
    std::string                  name;
    bool                         of_run = true;
    std::function<std::string()> read;
};

std::vector<NamedRead> every_read(const PostgreSQLProgramTransitionStore& store, const std::string& run,
                                  const ReadSubjects& s) {
    const std::string o(mv3::kOwner);
    using test_support::text;
    const PostgreSQLProgramTransitionStore* st = &store;
    return {
        {"load_run_publication_head(" + run + ")", true,
         [st, o, run] {
             const auto head = st->load_run_publication_head_sync(o, run);
             return text(head ? std::optional<ProgramRunRecord>(head->run_record) : std::nullopt);
         }},
        {"load_command_publication_head(" + run + ")", true,
         [st, o, run] {
             const auto head = st->load_command_publication_head_sync(o, run);
             return text(head ? head->latest_command : std::nullopt);
         }},
        {"load(" + run + ")", true, [st, o, run] { return text(st->load_sync(o, run)); }},
        {"latest(" + run + ")", true, [st, o, run] { return text(st->latest_sync(o, run)); }},
        {"load_events(" + run + ")", true, [st, o, run] { return text(st->load_events_sync(o, run, 0)); }},
        {"load_effects(" + run + ")", true, [st, o, run] { return text(st->load_effects_sync(o, run, 0)); }},
        {"load_javascript_commands(" + run + ")", true,
         [st, o, run] { return text(st->load_javascript_commands_sync(o, run, 0)); }},
        {"load_context_publications(" + run + ")", true,
         [st, o, run] { return text(st->load_context_publications_sync(o, run, 0)); }},
        {"load_child_syntheses(" + run + ")", true, [st, o, run] { return text(st->load_child_syntheses_sync(o, run)); }},
        {"load_hook_outbox_entries(" + run + ")", true,
         [st, o, run] { return text(st->load_hook_outbox_entries_sync(o, run)); }},
        {"verify_stored_history(" + run + ")", true,
         [st, o, run] {
             st->verify_stored_history_sync(o, run);
             return std::string("verified");
         }},
        {"load_migration_plan(" + run + ")", true, [st, o, run] { return text(st->load_migration_plan_sync(o, run)); }},
        {"load_run_lineage(" + run + ")", true, [st, o, run] { return text(st->load_run_lineage_sync(o, run)); }},
        {"load_execution_lease(" + run + ")", true, [st, o, run] { return text(st->load_execution_lease_sync(o, run)); }},
        {"load_graph_migration_capsule(" + run + ")", true,
         [st, o, run, s] { return text(st->load_graph_migration_capsule_sync(o, run, s.lineage_head)); }},
        {"load_lineage", false, [st, o, s] { return text(st->load_lineage_sync(o, s.lineage)); }},
        {"load_lineage_head", false, [st, o, s] { return text(st->load_lineage_head_sync(o, s.lineage, s.lineage_head)); }},
        {"load_generation(1)", false, [st, o, s] { return text(st->load_generation_sync(o, s.lineage, 1)); }},
        {"load_generation_initial_publication(1)", false,
         [st, o, s] { return text(st->load_generation_initial_publication_sync(o, s.lineage, 1)); }},
        {"load_child_relation_head", false, [st, o, s] { return text(st->load_child_relation_head_sync(o, s.parent)); }},
        {"load_child_relation", false, [st, o, s] { return text(st->load_child_relation_sync(o, s.parent, s.child)); }},
    };
}

// The shapes the reads below are made on: a parent with a lineage whose head is an increment of the same generation
// (its segments name a lineage segment as a peer), its child (a spawn), a run whose head is the first segment of its
// lineage's first generation, and a run whose head holds an effect.
struct ReadShapes {
    ReadSubjects subjects;
    std::vector<std::string> runs;
};

ReadShapes publish_read_shapes(mv3::Both& b) {
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    mv3::step_publish(b, "increment", s.increment);
    mv3::step_publish(b, "child", s.child);
    auto fresh = mv3::first_pub("fresh", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(fresh);
    mv3::step_publish(b, "fresh", fresh);
    const auto effect_run = mv3::first_pub("effect-run", mv3::solo_budget(), 10);
    mv3::step_publish(b, "effect-run", effect_run);
    mv3::step_publish(b, "effect-run interrupted", mv3::interrupted_effect_pub(effect_run, 25));
    return ReadShapes{{"parent", "child-1", s.parent.run_lineage->lineage_id(), s.increment.run_lineage->id()},
                      {"parent", "child-1", "fresh", "effect-run"}};
}

// The statements a read of each kind sends in its first pipeline (a pipeline sent again holds the same, and the
// segments and refs it lacked): what the reader's lookups of that kind can use. A run read whose reader decodes run
// segments asks for the run's index rows (an effect or synthesis entry of a decoded segment is checked against them)
// and the generation list of the run's lineage (a decoded segment that starts a generation is checked against its
// row); the read of a run's lineage decodes no run segment.
std::vector<PostgresSeedStatement> declared_statements(const std::string& name, bool closed) {
    using S = PostgresSeedStatement;
    std::vector<S> out{S::Begin, S::Profiles};
    const auto starts = [&](std::string_view prefix) { return std::string_view(name).substr(0, prefix.size()) == prefix; };
    if (starts("load_run_lineage(")) {
        out.insert(out.end(), {S::Run, S::RunLineageGenerations, S::RunLineage});
    } else if (starts("load_lineage")) {
        out.insert(out.end(), {S::Lineage, S::Generations});
    } else if (starts("load_generation")) {
        out.push_back(S::Generation);
    } else if (starts("load_child_relation_head")) {
        out.push_back(S::RelationHead);
    } else if (starts("load_child_relation")) {
        out.push_back(S::RelationRow);
    } else {
        out.insert(out.end(), {S::Run, S::RunIndexRows, S::RunLineageGenerations});
    }
    if (closed) out.push_back(S::Commit);
    return out;
}

// Each read sends exactly the statements its kind declares (and, sent again, the ones for what it lacked), is not sent
// again more often and misses no more lookups than the same read made by a store that asks every read for everything
// it can ask for, and answers as that store does. Each read is made twice (cold, then with the frames the first kept).
TEST_F(PostgresV3StoreDbTest, EachReadSendsTheStatementsOfItsKindAndIsNotSentAgainMoreOftenThanAReadOfEverything) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const ReadShapes shapes = publish_read_shapes(b);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PostgreSQLProgramTransitionStore everything(url_, v3_store_options());
    PostgresStoreTestAccess::set_v3_reads_ask_for_everything(everything, true);
    for (const std::string& run : shapes.runs) {
        const auto reads      = every_read(store, run, shapes.subjects);
        const auto references = every_read(everything, run, shapes.subjects);
        for (std::size_t i = 0; i < reads.size(); ++i) {
            if (!reads[i].of_run && run != shapes.runs.front()) continue;  // the reads that name no run, once
            for (const char* pass : {"cold", "again"}) {
                const std::string what      = reads[i].name + " " + pass;
                const ReadTrace   reference = trace_of(everything, references[i].read);
                const ReadTrace   trace     = trace_of(store, reads[i].read);
                std::cout << "[postgres-v3-read] " << what << ": " << describe(trace) << "\n";
                EXPECT_EQ(trace.answer, reference.answer) << what;
                EXPECT_LE(trace.cost.retries, reference.cost.retries) << what << ": sent again more often";
                EXPECT_LE(trace.cost.misses, reference.cost.misses) << what << ": more lookups not held";
                ASSERT_FALSE(trace.pipelines.empty()) << what;
                const auto& first  = trace.pipelines.front().statements;
                const bool  closed = !first.empty() && first.back() == PostgresSeedStatement::Commit;
                const auto  own    = declared_statements(reads[i].name, closed);
                EXPECT_EQ(first, own) << what << ": " << describe(trace);
                // A pipeline sent again holds the statements of the first, and those for what the first lacked.
                for (std::size_t n = 1; n < trace.pipelines.size(); ++n) {
                    const auto& sent = trace.pipelines[n].statements;
                    for (const auto statement : own) {
                        if (statement == PostgresSeedStatement::Commit) continue;  // a read sent again may be open
                        EXPECT_GE(std::count(sent.begin(), sent.end(), statement), std::count(own.begin(), own.end(), statement))
                            << what << ", pipeline " << n + 1 << " lacks " << statement_name(statement);
                    }
                }
            }
        }
    }
}

// The reads of a fan-out, per child, in the mix a fan-out of the benchmark makes them (per child: six loads, two reads
// of a run's lineage, one run publication head, one command journal, three relation heads, five relation rows, two
// generations, one lineage), on a parent with two children: the statements per child by kind are those the kinds
// declare, pipeline by pipeline, and the reads are not sent again more often than reads of everything.
TEST_F(PostgresV3StoreDbTest, TheReadsOfAFanOutSendPerChildTheStatementsTheirKindsDeclare) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    auto       parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    mv3::step_publish(b, "parent", parent);
    constexpr std::uint32_t kChildren = 2;  // the children the parent's budget grants
    for (std::uint32_t n = 1; n <= kChildren; ++n) {
        const std::string id    = "child-" + std::to_string(n);
        auto              child = mv3::first_pub(id, mv3::child_grant(), 20 + n, "parent", 1);
        const auto        row   = mv3::child_record(id, mv3::child_grant(), "parent", 1, ProgramChildState::Dispatched);
        child.child_relations        = ProgramChildRelationPart{};
        child.child_relations->spawn = ProgramChildRelationSpawn{"parent", 1, row};  // the parent's fence
        mv3::step_publish(b, id, child);
    }
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PostgreSQLProgramTransitionStore everything(url_, v3_store_options());
    PostgresStoreTestAccess::set_v3_reads_ask_for_everything(everything, true);
    const std::vector<std::pair<std::string, std::size_t>> mix{
        {"load(", 6}, {"load_run_lineage(", 2}, {"load_run_publication_head(", 1}, {"load_javascript_commands(", 1},
        {"load_child_relation_head", 3}, {"load_child_relation", 5}, {"load_generation(1)", 2}, {"load_lineage", 1}};
    std::map<PostgresSeedStatement, std::uint64_t> sent;
    std::map<PostgresSeedStatement, std::uint64_t> declared;
    std::uint64_t retries = 0, reference_retries = 0, round_trips = 0;
    for (std::uint32_t n = 1; n <= kChildren; ++n) {
        const std::string  id = "child-" + std::to_string(n);
        const ReadSubjects subjects{"parent", id, parent.run_lineage->lineage_id(), parent.run_lineage->id()};
        const auto         reads      = every_read(store, id, subjects);
        const auto         references = every_read(everything, id, subjects);
        for (const auto& [prefix, times] : mix) {
            const auto found = std::find_if(reads.begin(), reads.end(), [&](const NamedRead& r) {
                return r.name.compare(0, prefix.size(), prefix) == 0 &&
                       (prefix.back() == '(' || r.name.size() == prefix.size());
            });
            ASSERT_NE(found, reads.end()) << prefix;
            const auto& reference_read = references[static_cast<std::size_t>(found - reads.begin())];
            for (std::size_t k = 0; k < times; ++k) {
                const ReadTrace reference = trace_of(everything, reference_read.read);
                const ReadTrace trace     = trace_of(store, found->read);
                EXPECT_EQ(trace.answer, reference.answer) << found->name;
                retries += trace.cost.retries;
                reference_retries += reference.cost.retries;
                round_trips += trace.cost.wire.round_trips;
                for (const auto& pipeline : trace.pipelines) {
                    for (const auto statement : pipeline.statements) ++sent[statement];
                }
                const auto& first  = trace.pipelines.front().statements;
                const bool  closed = !first.empty() && first.back() == PostgresSeedStatement::Commit;
                for (const auto statement : declared_statements(found->name, closed)) ++declared[statement];
            }
        }
    }
    std::cout << "[postgres-v3-read] a fan-out's reads per child: " << static_cast<double>(round_trips) / kChildren
              << " round trips, " << static_cast<double>(retries) / kChildren << " sent again (reads of everything "
              << static_cast<double>(reference_retries) / kChildren << ")";
    for (const auto& [statement, count] : sent) {
        std::cout << ", " << statement_name(statement) << " " << static_cast<double>(count) / kChildren;
    }
    std::cout << "\n";
    EXPECT_LE(retries, reference_retries);
    for (const auto& [statement, count] : declared) {
        if (statement == PostgresSeedStatement::Commit) continue;  // a read sent again may be open
        EXPECT_GE(sent[statement], count) << statement_name(statement);
    }
    // Without reads sent again, every statement a pipeline sent is one its read's kind declares.
    if (retries == 0) {
        for (const auto& [statement, count] : sent) EXPECT_EQ(count, declared[statement]) << statement_name(statement);
    }
    // The pins per child: what the mix's kinds declare.
    using S = PostgresSeedStatement;
    EXPECT_EQ(declared[S::RunIndexRows], (6U + 1U + 1U) * kChildren) << "the run's index rows: loads, the run publication "
                                                                        "head and the command journal";
    EXPECT_EQ(declared[S::RunLineageGenerations], (6U + 2U + 1U + 1U) * kChildren)
        << "the generation list of a run's lineage: every run read";
}

// A relation head's read names the run id of each segment's child from the runs of the read's own owner scope: a
// segment whose child ordinal is a run of another owner scope gets no run id (the foreign keys that keep such a row out
// are dropped for the test).
TEST_F(PostgresV3StoreDbTest, ARelationHeadsReadNamesEachChildOnlyFromTheRunsOfItsOwnOwnerScope) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    mv3::step_publish(b, "child", s.child);
    const PostgreSQLProgramTransitionStore opened(url_, v3_store_options());  // the older layout's tables the read names
    const auto cell = [](PGresult* res, int row, int col) {
        return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
    };
    const std::string owner_scope(mv3::kOwner);
    const std::string parent_id("parent");
    const std::string child_id("child-1");
    const std::string frame("8");
    const std::string other_scope("another-owner");
    const auto        other_owner = exec_pg_params(conn(), schema::kInsertOwnerSql, std::array{detail::PgParam::text(other_scope)});
    const std::string other_ordinal = cell(other_owner.get(), 0, 0);
    const auto        other_run =
        exec_pg_params(conn(), schema::kInsertRunSql,
                       std::array{detail::PgParam::text(other_ordinal), detail::PgParam::text(child_id), detail::PgParam::null()});
    const std::string other_run_ordinal = cell(other_run.get(), 0, 0);
    const std::string segments          = pg_table("relation_segment");
    const auto        keys = exec_pg_params(conn(), "SELECT conname FROM pg_constraint WHERE conrelid = $1::regclass AND contype = 'f'",
                                            std::array{detail::PgParam::text(segments)});
    ASSERT_GT(PQntuples(keys.get()), 0);
    for (int row = 0; row < PQntuples(keys.get()); ++row) {
        const std::string name = cell(keys.get(), row, 0);
        const auto drop = exec_pg_params(conn(), "SELECT format('ALTER TABLE %I DROP CONSTRAINT %I', $1::text, $2::text)",
                                         std::array{detail::PgParam::text(segments), detail::PgParam::text(name)});
        (void)exec_pg(conn(), cell(drop.get(), 0, 0));
    }
    (void)exec_pg_params(conn(), "UPDATE " + segments + " SET child_run_ordinal = $1::int8 WHERE child_run_ordinal IS NOT NULL",
                         std::array{detail::PgParam::text(other_run_ordinal)});
    const auto answer = exec_pg_params(
        conn(), schema::kReadRelationHeadSql,
        std::array{detail::PgParam::text(owner_scope), detail::PgParam::text(parent_id), detail::PgParam::text(frame)});
    int named = 0;
    for (int row = 0; row < PQntuples(answer.get()); ++row) {
        if (PQgetisnull(answer.get(), row, 7)) continue;  // a segment without a child
        ++named;
        EXPECT_EQ(cell(answer.get(), row, 7), other_run_ordinal);
        EXPECT_TRUE(PQgetisnull(answer.get(), row, 12))
            << "segment " << cell(answer.get(), row, 6) << " was given the run id of a run of another owner scope";
    }
    EXPECT_GT(named, 0) << "the read held no segment with a child";
}

// The statements of one read see the snapshot its first statement took: a commit of another connection that lands
// between two of them (the read waits on a lock the test holds, right after its profile statement) is not seen.
// A commit that lands between a read's first pipeline and the one it sends again (the first missed a peer of its
// segments) is seen whole: the second pipeline is a new snapshot, and the answer is the state after that commit.
TEST_F(PostgresV3StoreDbTest, AReadSentAgainAfterACommitAnswersFromItsNewSnapshotAlone) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    mv3::step_publish(b, "increment", s.increment);
    mv3::step_publish(b, "child", s.child);
    // Drop peer-prefetch hint edges so Pipeline 1 misses the peer and exercises snapshot-isolation on the second pipeline.
    (void)exec_pg(conn(), "DELETE FROM " + pg_table("segment_edge") + " WHERE edge_kind = 2");
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const std::string before = test_support::text(mv3::MemoryV3Reader(b.v3).run(mv3::kOwner, "parent"));
    bool committed = false;
    PostgresStoreTestAccess::set_v3_read_hooks(store, {}, [&] {
        if (committed) return;
        committed = true;
        auto next = mv3::next_pub(s.increment, 50);
        mv3::attach_same_generation_lineage(next, *s.increment.run_lineage);
        mv3::step_publish(b, "an increment between the two pipelines", next);
    });
    std::string    answer;
    const ReadCost cost = cost_of(store, [&] { answer = test_support::text(store.load_sync(mv3::kOwner, "parent")); });
    ASSERT_TRUE(committed) << "the read was not sent again (it held every lookup in its first pipeline)";
    const std::string after = test_support::text(mv3::MemoryV3Reader(b.v3).run(mv3::kOwner, "parent"));
    ASSERT_NE(after, before) << "the commit did not change the run";
    EXPECT_EQ(answer, after) << "the read did not answer the state of its new snapshot";
    EXPECT_GE(cost.retries, 1U);
    EXPECT_EQ(cost.pipelines, cost.retries + 1) << "a read sent again was not a whole pipeline";
}

TEST_F(PostgresV3StoreDbTest, AReadsStatementsSeeOneSnapshotWhenACommitLandsBetweenThem) {
    PgMirror          mirror(conn(), std::nullopt);
    mv3::Both         b(8);
    const auto        pub    = publish_run(b, "torn", 3);
    const std::string before = test_support::text(mv3::MemoryV3Reader(b.v3).run(mv3::kOwner, "torn"));
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto        holder = connect_pg(url_.c_str());
    const std::string key    = "7340117";  // the lock key of this test
    (void)exec_pg(holder.get(), "SELECT pg_advisory_lock(" + key + ")");
    PostgresStoreTestAccess::set_v3_read_hooks(store, {"SELECT pg_advisory_xact_lock(" + key + ")"}, {});
    auto reading = std::async(std::launch::async, [&] { return test_support::text(store.load_sync(mv3::kOwner, "torn")); });
    // Wait until the read waits on the lock (or has ended without sending the statement).
    bool waited = false;
    while (!waited && reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        const auto waiting = exec_pg(conn(), "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted");
        waited = std::string(PQgetvalue(waiting.get(), 0, 0)) != "0";
    }
    if (waited) mv3::step_publish(b, "torn 4", mv3::next_pub(pub, 40));
    (void)exec_pg(holder.get(), "SELECT pg_advisory_unlock(" + key + ")");
    const std::string answer = reading.get();
    ASSERT_TRUE(waited) << "the read sent no statement after the one that took its snapshot";
    EXPECT_EQ(answer, before) << "a statement of the read saw a commit made after its snapshot was taken";
    EXPECT_EQ(test_support::text(store.load_sync(mv3::kOwner, "torn")),
              test_support::text(mv3::MemoryV3Reader(b.v3).run(mv3::kOwner, "torn")))
        << "the next read did not see the commit";
}

// A segment under a profile the read's snapshot does not name: the read is sent again whole, so that the profiles and
// the rows it decodes come from one snapshot (here the profile row is inserted by another connection between the two).
TEST_F(PostgresV3StoreDbTest, AReadThatMeetsAnUnknownProfileIsSentAgainWholeAndReadsTheProfileOfItsNewSnapshot) {
    PostgreSQLProgramTransitionStore writer(url_, v3_store_options());  // registers the default profile
    const auto                       rows_before = exec_pg(conn(), "SELECT profile_id FROM neograph_program_v3_codec_profile");
    std::set<std::string>            known;
    for (int row = 0; row < PQntuples(rows_before.get()); ++row) known.insert(PQgetvalue(rows_before.get(), row, 0));
    PostgresStoreTestAccess::reconfigure_v3_codec(writer, mv3::config_with_k(2));
    ASSERT_EQ(writer.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("profiled", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);
    const auto written = test_support::text(writer.load_sync(mv3::kOwner, "profiled"));
    const auto all     = exec_pg(conn(), "SELECT profile_id FROM neograph_program_v3_codec_profile");
    std::string added;
    for (int row = 0; row < PQntuples(all.get()); ++row) {
        if (!known.count(PQgetvalue(all.get(), row, 0))) added = PQgetvalue(all.get(), row, 0);
    }
    ASSERT_FALSE(added.empty()) << "the writer's profile was not registered as a row of its own";
    (void)exec_pg(conn(), "CREATE TEMP TABLE saved_profile AS SELECT * FROM neograph_program_v3_codec_profile "
                          "WHERE profile_id = " + added);
    (void)exec_pg(conn(), "DELETE FROM neograph_program_v3_codec_profile WHERE profile_id = " + added);
    PostgreSQLProgramTransitionStore reader(url_, v3_store_options());  // its codec does not know the profile
    bool inserted = false;
    PostgresStoreTestAccess::set_v3_read_hooks(reader, {}, [&] {
        if (inserted) return;
        inserted = true;
        (void)exec_pg(conn(), "INSERT INTO neograph_program_v3_codec_profile SELECT * FROM saved_profile");
    });
    const ReadCost cost = cost_of(reader, [&] { EXPECT_EQ(test_support::text(reader.load_sync(mv3::kOwner, "profiled")), written); });
    EXPECT_TRUE(inserted) << "the read was not sent again";
    EXPECT_EQ(cost.retries, 1U);
    EXPECT_EQ(cost.pipelines, 2U) << "the read was not sent again as a whole pipeline";
    EXPECT_EQ(cost.wire.round_trips, 2U) << "the read again was not one whole pipeline";
}

// A kept frame is used only after every segment it was built from compares equal: a segment of the frame that
// another connection changed is not used from the kept table (the read builds the frame again from what is stored).
TEST_F(PostgresV3StoreDbTest, AKeptFrameWhoseSegmentAnotherConnectionChangedIsNotUsed) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "flipped", 4);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const std::string kept = outcome_of([&] { return store.load_sync(mv3::kOwner, "flipped"); });
    ASSERT_EQ(outcome_of([&] { return store.load_sync(mv3::kOwner, "flipped"); }), kept);
    const auto stats1 = PostgresStoreTestAccess::v3_scope_stats(store);
    (void)exec_pg(conn(), "UPDATE neograph_program_v3_run_segment SET body = set_byte(body, length(body) - 1, "
                          "get_byte(body, length(body) - 1) # 1) WHERE sequence = 2 AND run_ordinal = "
                          "(SELECT ordinal FROM neograph_program_v3_run WHERE run_id = 'flipped')");
    const std::string after = outcome_of([&] { return store.load_sync(mv3::kOwner, "flipped"); });
    const auto        stats2 = PostgresStoreTestAccess::v3_scope_stats(store);
    EXPECT_EQ(stats2.digest_kept, stats1.digest_kept) << "the kept frame was used although a segment of it changed";
    EXPECT_GT(stats2.digest_checks, stats1.digest_checks) << "the kept frame's segments were not compared";
    EXPECT_GT(stats2.cold, stats1.cold) << "the frame was not built again from the stored segments";
    // What the store answered is what a store that never kept the frame answers from the changed rows.
    PostgreSQLProgramTransitionStore fresh(url_, v3_store_options());
    EXPECT_EQ(after, outcome_of([&] { return fresh.load_sync(mv3::kOwner, "flipped"); }))
        << "the read did not answer the stored state";
}

// An observer of the store layout's ref reads sees the refs a store read reads, as read inside the read's transaction.
TEST_F(PostgresV3StoreDbTest, AStoreReadReportsTheRefsItReadsToTheLayoutsObserver) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    mv3::step_publish(b, "child", s.child);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    std::vector<PostgresLayoutSource::RefReadObservation> seen;
    PostgresStoreTestAccess::v3_layout(store)->set_ref_read_observer(
        [&](const PostgresLayoutSource::RefReadObservation& o) { seen.push_back(o); });
    const auto expected = test_support::text(mv3::MemoryV3Reader(b.v3).run(mv3::kOwner, "parent"));
    EXPECT_EQ(test_support::text(store.load_sync(mv3::kOwner, "parent")), expected);
    const auto run = std::find_if(seen.begin(), seen.end(), [](const auto& o) {
        return o.kind == PostgresLayoutSource::RefReadKind::Run && o.key == "parent";
    });
    ASSERT_NE(run, seen.end()) << "the read reported no ref of the run it read";
    EXPECT_TRUE(run->in_transaction);
    EXPECT_TRUE(run->sequence.has_value());
    seen.clear();
    (void)store.load_child_relation_sync(mv3::kOwner, "parent", "child-1");
    const auto row = std::find_if(seen.begin(), seen.end(), [](const auto& o) {
        return o.kind == PostgresLayoutSource::RefReadKind::RelationRow && o.secondary_key == "child-1";
    });
    ASSERT_NE(row, seen.end()) << "the read reported no row of the child it read";
    EXPECT_TRUE(row->sequence.has_value());
    PostgresStoreTestAccess::v3_layout(store)->clear_ref_read_observer();
}

// A stream neither layout holds in a read's snapshot is answered absent from that snapshot alone: the older layout's
// statement is not sent (its read of these kinds looks only into the head table the snapshot's presence column looked
// into, or into a table whose rows need a row of it). A stream the older layout holds is still read from it.
TEST_F(PostgresV3StoreDbTest, AStreamNeitherLayoutHoldsIsAnsweredAbsentFromTheReadsOwnSnapshot) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(8);
    const auto s = parent_and_child();
    mv3::step_publish(b, "parent", s.parent);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const std::string&               o = mv3::kOwner;
    struct Absent {
        std::string                  name;
        std::function<std::string()> read;
        std::string                  expected;
    };
    const std::vector<Absent> absent{
        {"load", [&] { return test_support::text(store.load_sync(o, "no-such-run")); },
         test_support::text(std::optional<ProgramRunRecord>{})},
        {"latest", [&] { return test_support::text(store.latest_sync(o, "no-such-run")); },
         test_support::text(std::optional<ProgramJournalRecord>{})},
        {"load_lineage", [&] { return test_support::text(store.load_lineage_sync(o, "no-such-lineage")); },
         test_support::text(std::optional<ProgramRunLineage>{})},
        {"load_child_relation_head",
         [&] { return test_support::text(store.load_child_relation_head_sync(o, "no-such-run")); },
         test_support::text(std::optional<ProgramChildRelationHead>{})},
        {"load_child_relation(a parent without children)",
         [&] { return test_support::text(store.load_child_relation_sync(o, "parent", "child-unknown")); },
         test_support::text(std::optional<ProgramChildRelation>{})},
        {"load_run_publication_head",
         [&] { return std::string(store.load_run_publication_head_sync(o, "no-such-run") ? "held" : "absent"); }, "absent"},
        {"load_command_publication_head",
         [&] { return std::string(store.load_command_publication_head_sync(o, "no-such-run") ? "held" : "absent"); },
         "absent"},
        {"load_migration_plan",
         [&] { return std::string(store.load_migration_plan_sync(o, "no-such-run") ? "held" : "absent"); }, "absent"},
    };
    for (const Absent& read : absent) {
        std::string    answer;
        const ReadCost cost = cost_of(store, [&] { answer = read.read(); });
        EXPECT_EQ(answer, read.expected) << read.name;
        EXPECT_EQ(cost.wire.round_trips, 1U) << read.name;
        EXPECT_EQ(cost.counted, 0U) << read.name << ": the older layout's statement was sent";
    }
    // A run and a relation set of the older layout, written by a store of the older format after the reads above.
    PostgreSQLProgramTransitionStore older(url_, v2_store_options());
    ASSERT_EQ(older.compare_publish_sync(o, {}, 1, mv3::first_pub("only-v2", mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    const auto row = mv3::child_record("x-older", mv3::leaf_grant(), "only-v2", 1, ProgramChildState::Publishing);
    ASSERT_EQ(older.insert_child_relation_sync(o, "only-v2", 1, row).status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(test_support::text(store.load_sync(o, "only-v2")), test_support::text(older.load_sync(o, "only-v2")));
    EXPECT_EQ(test_support::text(store.load_child_relation_sync(o, "only-v2", "x-older")),
              test_support::text(older.load_child_relation_sync(o, "only-v2", "x-older")));
    EXPECT_TRUE(store.load_sync(o, "only-v2").has_value());
}

// A store verification replays the unheld history segments in chunks of the declared size, then performs an
// uncached chunked verification pass over the run's segments for referenced shared_blob rows.
TEST_F(PostgresV3StoreDbTest, AStoreReplayFetchesItsSegmentsInChunksOfTheDeclaredSize) {
    const auto chunk    = static_cast<std::uint64_t>(rv3::schema_data().configuration.history_chunk_entries);
    const auto frame    = static_cast<std::uint64_t>(rv3::schema_data().configuration.restart_frame_k);
    const auto held     = frame + 1;
    const auto segments = 2 * chunk + chunk / 4 + held;
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(frame);
    (void)publish_run(b, "replayed", static_cast<std::size_t>(segments));
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       before = PostgresStoreTestAccess::v3_replay_fetch_statements(store);
    store.verify_stored_history_sync(mv3::kOwner, "replayed");
    const auto after                = PostgresStoreTestAccess::v3_replay_fetch_statements(store);
    const auto history_pass_fetches = (segments - held + chunk - 1) / chunk;
    const auto blob_verify_fetches  = (segments + chunk - 1) / chunk;
    EXPECT_EQ(after - before, history_pass_fetches + blob_verify_fetches)
        << "Pass 1 (histories_with_head) fetches " << (segments - held)
        << " unheld segments and Pass 2 (uncached verify_v3_run_shared_blobs) fetches all " << segments
        << " segments, both in chunks of " << chunk;
}

TEST_F(PostgresV3StoreDbTest, AStoreOfTheV3FormatReadsBothLayoutsSideBySideAndRefusesAStreamHeldInBoth) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(2);
    const auto only_v3 = mv3::first_pub("only-v3", mv3::solo_budget(), 10);
    mv3::step_publish(b, "a run of the binary layout", only_v3);  // the mirror starts the pair's database here

    // A store of the older format writes its streams in the older tables of the same database.
    PostgreSQLProgramTransitionStore older(url_, v2_store_options());
    const auto                       only_v2 = mv3::first_pub("only-v2", mv3::solo_budget(), 10);
    const auto                       dual    = mv3::first_pub("in-both", mv3::solo_budget(), 10);
    const auto                       parent  = mv3::first_pub("par-both", mv3::parent_budget(), 10);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, only_v2), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, dual), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    const auto older_child = mv3::child_record("x-older", mv3::leaf_grant(), "par-both", 1, ProgramChildState::Publishing);
    ASSERT_EQ(older.insert_child_relation_sync(mv3::kOwner, "par-both", 1, older_child).status,
              ProgramChildRelationStatus::Applied);
    // The same run and the same relation set written again in the binary layout.
    mv3::step_publish(b, "the run held in both layouts", dual);
    mv3::step_publish(b, "the parent held in both layouts", parent);
    mv3::step_relation(b, "a child in the binary layout", mv3::RelationOp::Insert, "par-both", 1, std::nullopt,
                       mv3::child_record("x-binary", mv3::leaf_grant(), "par-both", 1, ProgramChildState::Publishing),
                       ProgramChildRelationStatus::Applied);

    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const mv3::MemoryV3Reader        reader(b.v3);
    EXPECT_EQ(test_support::text(store.load_sync(mv3::kOwner, "only-v2")),
              test_support::text(older.load_sync(mv3::kOwner, "only-v2")));
    EXPECT_EQ(test_support::text(store.latest_sync(mv3::kOwner, "only-v3")),
              test_support::text(reader.latest(mv3::kOwner, "only-v3")));
    const auto expect_dual = [](const std::function<void()>& read, const std::string& what) {
        try {
            read();
            ADD_FAILURE() << what << ": a stream held in both layouts was read";
        } catch (const PostgresV3Error& error) {
            EXPECT_EQ(error.reason(), PostgresV3ErrorReason::DualStreamLayout) << what;
        }
    };
    expect_dual([&] { (void)store.latest_sync(mv3::kOwner, "in-both"); }, "latest");
    expect_dual([&] { (void)store.load_events_sync(mv3::kOwner, "in-both", 0); }, "events");
    expect_dual([&] { (void)store.load_child_relation_head_sync(mv3::kOwner, "par-both"); }, "relation head");
    // The children of a parent are read from both layouts, one row per child.
    std::set<std::string> children;
    for (const auto& row : store.load_child_relations_sync(mv3::kOwner, "par-both", false)) {
        EXPECT_TRUE(children.insert(row.child_run_id()).second) << row.child_run_id() << " listed twice";
    }
    EXPECT_EQ(children, (std::set<std::string>{"x-binary", "x-older"}));
}

TEST_F(PostgresV3StoreDbTest, AReadInsideAWriteStageKeepsNoFrameAndTheSameReadAfterItDoes) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(2);
    (void)publish_run(b, "read-in-write", 3);
    PostgresV3Codec            codec(conn(), mv3::config_with_k(2));
    const PostgresLayoutSource layout(conn(), codec.layout_serial(), true);
    {
        PostgresStage stage(conn(), codec);
        (void)mv3::V3Reader(codec.read_env(), layout).latest(mv3::kOwner, "read-in-write");
        EXPECT_TRUE(codec.kept_streams().empty()) << "a read inside a write transaction kept a frame";
    }
    (void)mv3::V3Reader(codec.read_env(), layout).latest(mv3::kOwner, "read-in-write");
    EXPECT_EQ(codec.kept_streams().size(), 1U) << "a read outside any write kept no frame";
}

// The open form's statements after its pipeline (here the replay's fetches of the segments the pipeline did not hold)
// see the snapshot the pipeline took: a commit of another connection that lands while the read waits on a lock the test
// holds, right after the read's profile statement, changes a segment only those fetches read, and is not seen.
TEST_F(PostgresV3StoreDbTest, AHistoryReadsLaterStatementsSeeTheSnapshotItsPipelineTook) {
    PgMirror          mirror(conn(), std::nullopt);
    mv3::Both         b(8);
    const std::size_t segments = 12;  // the pipeline holds segment 1 and the frame of 8 ending at the head
    (void)publish_run(b, "history-torn", segments);
    const auto history = [](auto& source) { return outcome_of([&] { return source.load_events_sync(mv3::kOwner, "history-torn", 0); }); };
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const std::string                before = history(store);
    const auto                       holder = connect_pg(url_.c_str());
    const std::string                key    = "7340118";  // the lock key of this test
    (void)exec_pg(holder.get(), "SELECT pg_advisory_lock(" + key + ")");
    PostgresStoreTestAccess::set_v3_read_hooks(store, {"SELECT pg_advisory_xact_lock(" + key + ")"}, {});
    auto reading = std::async(std::launch::async, [&] { return history(store); });
    bool waited  = false;
    while (!waited && reading.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        const auto waiting = exec_pg(conn(), "SELECT count(*) FROM pg_locks WHERE locktype = 'advisory' AND NOT granted");
        waited = std::string(PQgetvalue(waiting.get(), 0, 0)) != "0";
    }
    if (waited) {
        (void)exec_pg(conn(), "UPDATE " + pg_table("run_segment") + " SET body = set_byte(body, length(body) - 1, "
                              "get_byte(body, length(body) - 1) # 1) WHERE sequence = 2 AND run_ordinal = "
                              "(SELECT ordinal FROM " + pg_table("run") + " WHERE run_id = 'history-torn')");
    }
    (void)exec_pg(holder.get(), "SELECT pg_advisory_unlock(" + key + ")");
    const std::string answer = reading.get();
    ASSERT_TRUE(waited) << "the read sent no statement after the one that took its snapshot";
    EXPECT_EQ(answer, before) << "a statement after the read's pipeline saw a commit made after its snapshot was taken";
    PostgresStoreTestAccess::set_v3_read_hooks(store, {}, {});
    EXPECT_NE(history(store), before) << "the changed segment is not one the read reads";
}

// ---------------------------------------------------------------------------------------------------------------------
// A read that fails leaves the store's connection as it found it.
// ---------------------------------------------------------------------------------------------------------------------

// What a call gives, as text: its value, or the type and the message of what it threw.
template <class Call>
std::string attempt(Call&& call) {
    try {
        return call();
    } catch (const std::exception& error) {
        return std::string("threw ") + typeid(error).name() + ": " + error.what();
    }
}

bool refused(const std::string& outcome) { return outcome.rfind("threw ", 0) == 0; }

// The two wire forms of a store and the two forms of a read: a read of a run's head (sent closed) and a read of its
// history (sent open, its transaction ended after the read's later lookups).
struct FailedReadCase {
    std::string                               name;
    PostgreSQLProgramTransitionStore::Options options;
    bool                                      history = false;
};

std::vector<FailedReadCase> failed_read_cases() {
    std::vector<FailedReadCase> cases;
    for (const bool pipeline : {true, false}) {
        for (const bool history : {false, true}) {
            auto options         = v3_store_options();
            options.use_pipeline = pipeline;
            cases.push_back({std::string(pipeline ? "pipeline" : "no pipeline") + (history ? ", history read" : ", head read"),
                             options, history});
        }
    }
    return cases;
}

std::string read_of(PostgreSQLProgramTransitionStore& store, const FailedReadCase& c, const std::string& owner,
                    const std::string& run_id) {
    return attempt([&] {
        if (c.history) return std::string("events ") + std::to_string(store.load_events_sync(owner, run_id, 0).size());
        return std::string(store.load_sync(owner, run_id) ? "held" : "absent");
    });
}

// The store's connection after a read that failed: connected, idle outside any transaction, out of pipeline mode and
// blocking, on the session the store records; a commit `other` (another connection) makes after the failure is seen by
// the store's next read, and the store's next write is published.
void expect_connection_as_found(PostgreSQLProgramTransitionStore& store, PostgreSQLProgramTransitionStore& other,
                                const std::string& what) {
    static std::uint64_t made = 0;
    PGconn* const        c    = PostgresStoreTestAccess::connection_handle(store);
    EXPECT_EQ(PQstatus(c), CONNECTION_OK) << what;
    EXPECT_EQ(PQtransactionStatus(c), PQTRANS_IDLE) << what << ": the read left its transaction open";
#ifdef LIBPQ_HAS_PIPELINING
    EXPECT_EQ(PQpipelineStatus(c), PQ_PIPELINE_OFF) << what << ": the read left the connection in pipeline mode";
#endif
    EXPECT_EQ(PQisnonblocking(c), 0) << what;
    EXPECT_EQ(PostgresStoreTestAccess::recorded_session_pid(store), PQbackendPID(c)) << what << ": the session the store records";
    const std::string seen = "seen-after-failure-" + std::to_string(++made);
    ASSERT_EQ(other.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub(seen, mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published)
        << what;
    EXPECT_EQ(attempt([&] { return std::string(store.latest_sync(mv3::kOwner, seen) ? "held" : "absent"); }), "held")
        << what << ": the next read did not see a commit made after the failure";
    EXPECT_EQ(attempt([&] {
                  return mv3::result_name(
                      store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub(seen + "-written", mv3::solo_budget(), 10)));
              }),
              mv3::result_name(ProgramTransitionPublishResult::Published))
        << what << ": the next write";
}

// A run id or an owner scope the protocol cannot carry is refused with its typed error before anything is sent: no
// statement, no round trip, the same session.
TEST_F(PostgresV3StoreDbTest, AReadOfAnIdThatCannotBeSentIsRefusedBeforeAnythingIsSent) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "sendable", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    const std::string                zero_run("run\0id", 6);
    const std::string                zero_owner("owner\0a", 7);
    const std::string                owner(mv3::kOwner);
    const std::string                run("sendable");
    for (const FailedReadCase& c : failed_read_cases()) {
        for (const bool in_owner : {false, true}) {
            const std::string what = c.name + (in_owner ? ", the owner scope" : ", the run id");
            PostgreSQLProgramTransitionStore store(url_, c.options);
            PGconn* const                    sc    = PostgresStoreTestAccess::connection_handle(store);
            const int                        pid   = PQbackendPID(sc);
            const auto                       wire0 = detail::wire_counters_of(sc);
            try {
                if (c.history) {
                    (void)store.load_events_sync(in_owner ? zero_owner : owner, in_owner ? run : zero_run, 0);
                } else {
                    (void)store.load_sync(in_owner ? zero_owner : owner, in_owner ? run : zero_run);
                }
                ADD_FAILURE() << what << ": the read was answered";
            } catch (const detail::PgParamError& error) {
                EXPECT_EQ(error.reason(), detail::PgParamErrorReason::EmbeddedZeroByte) << what;
            } catch (const std::exception& error) {
                ADD_FAILURE() << what << ": refused with " << typeid(error).name() << ": " << error.what();
            }
            const auto sent = detail::wire_counters_of(sc) - wire0;
            EXPECT_EQ(sent.statements, 0U) << what << ": statements were sent before the refusal";
            EXPECT_EQ(sent.round_trips, 0U) << what;
            EXPECT_EQ(PQbackendPID(sc), pid) << what << ": the refusal ended the session";
            expect_connection_as_found(store, other, what);
        }
    }
}

// Drops the CHECK constraints of a table: a test stores a row no writer of the store stores.
void drop_checks(PGconn* c, const std::string& table) {
    (void)exec_pg(c, "DO $$ DECLARE k record; BEGIN FOR k IN SELECT conname FROM pg_constraint WHERE conrelid = '" + table +
                         "'::regclass AND contype = 'c' LOOP EXECUTE format('ALTER TABLE %I DROP CONSTRAINT %I', '" + table +
                         "', k.conname); END LOOP; END $$");
}

// A stored row the read's parser refuses fails the read, in either form, and leaves the connection as it found it.
TEST_F(PostgresV3StoreDbTest, AReadOfARowItRefusesLeavesTheConnectionAsItFoundIt) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "refused-row", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    const std::string                run_ref = pg_table("run_ref");
    const std::string                where   = " WHERE run_ordinal = (SELECT ordinal FROM " + pg_table("run") +
                                " WHERE run_id = 'refused-row')";
    const auto        stored = exec_pg(conn(), "SELECT fence FROM " + run_ref + where);
    ASSERT_EQ(PQntuples(stored.get()), 1);
    const std::string fence = PQgetvalue(stored.get(), 0, 0);
    drop_checks(conn(), run_ref);
    for (const FailedReadCase& c : failed_read_cases()) {
        PostgreSQLProgramTransitionStore store(url_, c.options);
        (void)exec_pg(conn(), "UPDATE " + run_ref + " SET fence = -1" + where);
        const std::string outcome = read_of(store, c, mv3::kOwner, "refused-row");
        EXPECT_TRUE(refused(outcome)) << c.name << ": " << outcome;
        (void)exec_pg(conn(), "UPDATE " + run_ref + " SET fence = " + fence + where);
        expect_connection_as_found(store, other, c.name);
    }
}

// A profile row this binary refuses (a second row of the same profile) fails the read, in either form, and leaves the
// connection as it found it.
TEST_F(PostgresV3StoreDbTest, AReadThatMeetsAProfileRowThisBinaryRefusesLeavesTheConnectionAsItFoundIt) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "profiled-row", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    const std::string                profiles = pg_table("codec_profile");
    const std::string                columns =
        "container_version, field_table_version, codec_id, dictionary_id, window_log, level, restart_frame_k";
    for (const FailedReadCase& c : failed_read_cases()) {
        PostgreSQLProgramTransitionStore store(url_, c.options);
        (void)exec_pg(conn(), "INSERT INTO " + profiles + " (profile_id, " + columns + ") SELECT (SELECT max(profile_id) + 1 FROM " +
                                  profiles + "), " + columns + " FROM " + profiles + " WHERE profile_id = 0");
        try {
            if (c.history) {
                (void)store.load_events_sync(mv3::kOwner, "profiled-row", 0);
            } else {
                (void)store.load_sync(mv3::kOwner, "profiled-row");
            }
            ADD_FAILURE() << c.name << ": the read was answered";
        } catch (const PostgresV3Error& error) {
            EXPECT_EQ(error.reason(), PostgresV3ErrorReason::CodecProfileMismatch) << c.name;
        }
        (void)exec_pg(conn(), "DELETE FROM " + profiles + " WHERE profile_id = (SELECT max(profile_id) FROM " + profiles + ")");
        expect_connection_as_found(store, other, c.name);
    }
}

// An observer of the layout's ref reads that throws fails the read, in either form, and leaves the connection as it
// found it.
TEST_F(PostgresV3StoreDbTest, AReadWhoseRefObserverThrowsLeavesTheConnectionAsItFoundIt) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "observed-run", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    for (const FailedReadCase& c : failed_read_cases()) {
        PostgreSQLProgramTransitionStore store(url_, c.options);
        PostgresStoreTestAccess::v3_layout(store)->set_ref_read_observer(
            [](const PostgresLayoutSource::RefReadObservation&) { throw std::runtime_error("the observer refused a ref"); });
        const std::string outcome = read_of(store, c, mv3::kOwner, "observed-run");
        PostgresStoreTestAccess::v3_layout(store)->clear_ref_read_observer();
        EXPECT_TRUE(refused(outcome)) << c.name << ": " << outcome;
        expect_connection_as_found(store, other, c.name);
    }
}

// A statement the server refuses in the middle of a read's statements fails the read with the server's refusal, which
// names the read, in either form, and leaves the connection as it found it.
TEST_F(PostgresV3StoreDbTest, AReadTheServerRefusesInTheMiddleOfItsStatementsLeavesTheConnectionAsItFoundIt) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "server-refused", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    for (const FailedReadCase& c : failed_read_cases()) {
        PostgreSQLProgramTransitionStore store(url_, c.options);
        PostgresStoreTestAccess::set_v3_read_hooks(store, {"SELECT 1 / 0"}, {});
        try {
            if (c.history) {
                (void)store.load_events_sync(mv3::kOwner, "server-refused", 0);
            } else {
                (void)store.load_sync(mv3::kOwner, "server-refused");
            }
            ADD_FAILURE() << c.name << ": the read was answered";
        } catch (const PostgresV3StatementError& error) {
            EXPECT_FALSE(error.sqlstate().empty()) << c.name;
            const std::string message = error.what();
            EXPECT_EQ(message.rfind("PostgreSQL v3 read", 0), 0U) << c.name << ": " << message;
            EXPECT_EQ(message.find("write"), std::string::npos) << c.name << ": " << message;
        }
        PostgresStoreTestAccess::set_v3_read_hooks(store, {}, {});
        expect_connection_as_found(store, other, c.name);
    }
}

#ifdef LIBPQ_HAS_PIPELINING
// A read whose pipeline did not leave pipeline mode (a fault of the test) leaves the connection out of it, as it found it,
// in either form.
TEST_F(PostgresV3StoreDbTest, AReadWhosePipelineStaysInPipelineModeLeavesTheConnectionAsItFoundIt) {
    if (!detail::pipeline_mode_supported()) GTEST_SKIP() << "this libpq has no pipeline mode";
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "pipeline-left", 3);
    PostgreSQLProgramTransitionStore other(url_, v3_store_options());
    for (const FailedReadCase& c : failed_read_cases()) {
        if (!c.options.use_pipeline) continue;
        PostgreSQLProgramTransitionStore store(url_, c.options);
        PostgresStoreTestAccess::fail_next_v3_read_pipeline_leave(store);
        (void)read_of(store, c, mv3::kOwner, "pipeline-left");
        expect_connection_as_found(store, other, c.name);
    }
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// Stored sequences: a peer naming a segment no stream of the store can have is damaged data.
// ---------------------------------------------------------------------------------------------------------------------

// A peers column naming `peers` as they are, in deterministic CBOR (no check of what they name).
std::string peers_column(const std::vector<rv3::TransactionPeer>& peers) {
    std::string out;
    const auto  head = [&](unsigned major, std::uint64_t value) {
        const auto type = static_cast<unsigned char>(major << 5U);
        if (value < 24U) {
            out.push_back(static_cast<char>(type | static_cast<unsigned char>(value)));
            return;
        }
        const int width = value <= 0xFFU ? 1 : value <= 0xFFFFU ? 2 : value <= 0xFFFFFFFFU ? 4 : 8;
        out.push_back(static_cast<char>(type | static_cast<unsigned char>(width == 1 ? 24 : width == 2 ? 25 : width == 4 ? 26 : 27)));
        for (int i = width - 1; i >= 0; --i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    };
    head(4, peers.size());
    for (const auto& peer : peers) {
        head(4, 3);
        head(0, rv3::find_stream_kind(peer.kind)->code);
        head(0, peer.subject);
        head(0, peer.sequence);
    }
    return out;
}

// The peers a run's segment names, as stored.
std::vector<rv3::TransactionPeer> segment_peers(PGconn* c, const std::string& run_id, const std::string& sequence) {
    const auto rows = detail::exec_params_formatted(
        c,
        "SELECT s.peers FROM " + pg_table("run_segment") + " s JOIN " + pg_table("run") +
            " r ON r.ordinal = s.run_ordinal WHERE r.run_id = $1 AND s.sequence = $2::int8",
        std::array{detail::PgParam::text(run_id), detail::PgParam::text(sequence)}, detail::PgWireFormat::Binary);
    if (PQntuples(rows.get()) != 1 || PQgetisnull(rows.get(), 0, 0)) return {};
    return rv3::decode_transaction_peers(
        std::string(PQgetvalue(rows.get(), 0, 0), static_cast<std::size_t>(PQgetlength(rows.get(), 0, 0))));
}

void store_segment_peers(PGconn* c, const std::string& run_id, const std::string& sequence, const std::string& column) {
    (void)exec_pg_params(c,
                         "UPDATE " + pg_table("run_segment") + " SET peers = $1 WHERE sequence = $2::int8 AND run_ordinal = "
                         "(SELECT ordinal FROM " + pg_table("run") + " WHERE run_id = $3)",
                         std::array{detail::PgParam::binary(column), detail::PgParam::text(sequence),
                                    detail::PgParam::text(run_id)});
}

#ifndef _WIN32
// What `call` gives when it runs in a child process whose address space and time are bounded: its text, or what ended
// the child. The child opens its own connections; nothing of the parent's is used after the fork.
std::string bounded_outcome(const std::function<std::string()>& call) {
    int fds[2];
    if (::pipe(fds) != 0) return "no pipe";
    std::fflush(nullptr);
    const pid_t child = ::fork();
    if (child < 0) return "no child";
    if (child == 0) {
        ::close(fds[0]);
        long pages = 0;
        if (std::FILE* statm = std::fopen("/proc/self/statm", "r")) {
            if (std::fscanf(statm, "%ld", &pages) != 1) pages = 0;
            std::fclose(statm);
        }
        // The address space the child has now, and room for one store's connection and codec.
        const rlim_t room = static_cast<rlim_t>(512) << 20U;
        rlimit       limit{};
        limit.rlim_cur = limit.rlim_max = static_cast<rlim_t>(pages) * static_cast<rlim_t>(::sysconf(_SC_PAGESIZE)) + room;
        (void)::setrlimit(RLIMIT_AS, &limit);
        ::alarm(60);
        std::string text;
        try {
            text = call();
        } catch (const std::bad_alloc&) {
            text = "ran out of its address space";
        } catch (...) {
            text = "threw something else";
        }
        std::size_t written = 0;
        while (written < text.size()) {
            const ssize_t n = ::write(fds[1], text.data() + written, text.size() - written);
            if (n <= 0) break;
            written += static_cast<std::size_t>(n);
        }
        ::_exit(0);
    }
    ::close(fds[1]);
    std::string text;
    char        buffer[512];
    for (ssize_t n = 0; (n = ::read(fds[0], buffer, sizeof buffer)) > 0;) text.append(buffer, static_cast<std::size_t>(n));
    ::close(fds[0]);
    int status = 0;
    (void)::waitpid(child, &status, 0);
    if (WIFSIGNALED(status)) return "ended by signal " + std::to_string(WTERMSIG(status)) + (text.empty() ? "" : " after " + text);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return "exited " + std::to_string(WEXITSTATUS(status));
    return text;
}

// A call's refusal as its type and reason, or what it answered.
std::string refusal_of(const std::function<std::string()>& call) {
    try {
        return "answered " + call();
    } catch (const PostgresV3Error& error) {
        return "PostgresV3Error " + std::string(to_string(error.reason()));
    } catch (const rv3::RecordV3Error& error) {
        return "RecordV3Error " + std::string(rv3::to_string(error.code()));
    } catch (const PostgresV3StatementError& error) {
        return "PostgresV3StatementError " + error.sqlstate();
    } catch (const std::bad_alloc&) {
        return "ran out of its address space";
    } catch (const std::exception& error) {
        return std::string("threw ") + typeid(error).name() + ": " + error.what();
    }
}

// A segment's peers column that names a sequence no stream of the store can reach is refused as damaged, by a read (its
// widening) and by a write (its seed), within a bound of time and memory; one just above the peer stream's head is
// looked up and answered as the read without the pipeline (the older read path) and the write without a seed answer it.
// The damaged column is the parent's first run segment's: every read of the parent and every write's seed holds that
// segment, and a read of the parent widens (its head names a lineage segment its first pipeline does not read).
TEST_F(PostgresV3StoreDbTest, AStoredPeerSequenceNoStreamOfTheStoreCanReachIsRefusedAsDamaged) {
    PgMirror                   mirror(conn(), std::nullopt);
    const auto                 s = parent_and_child();
    std::unique_ptr<mv3::Both> pair;
    // The fixture on a database of its own, with the first segment's lineage peer at `sequence`.
    const auto fresh = [&](std::uint64_t sequence) {
        pair = std::make_unique<mv3::Both>(8);
        mv3::step_publish(*pair, "parent", s.parent);
        mv3::step_publish(*pair, "increment", s.increment);
        mv3::step_publish(*pair, "child", s.child);
        auto peers = segment_peers(conn(), "parent", "1");
        ASSERT_TRUE(std::any_of(peers.begin(), peers.end(), [](const auto& p) { return p.kind == rv3::StreamKind::Lineage; }))
            << "the parent's first segment names no lineage peer";
        for (auto& peer : peers) {
            if (peer.kind == rv3::StreamKind::Lineage) peer.sequence = sequence;
        }
        store_segment_peers(conn(), "parent", "1", peers_column(peers));
    };
    fresh(1);
    const auto lineage_ref = exec_pg_params(conn(),
                                            "SELECT lr.sequence FROM " + pg_table("lineage_ref") + " lr JOIN " +
                                                pg_table("lineage") + " l ON l.ordinal = lr.lineage_ordinal "
                                                "WHERE l.lineage_id = $1",
                                            std::array{detail::PgParam::text(s.parent.run_lineage->lineage_id())});
    ASSERT_EQ(PQntuples(lineage_ref.get()), 1);
    const std::uint64_t lineage_head = std::stoull(PQgetvalue(lineage_ref.get(), 0, 0));
    const std::string   damaged = "PostgresV3Error " + std::string(to_string(PostgresV3ErrorReason::IntegerOutOfRange));
    const std::string   bad     = "RecordV3Error " + std::string(rv3::to_string(rv3::RecordV3ErrorCode::BadPeers));
    struct Value {
        std::string   name;
        std::uint64_t sequence;
        std::string   expected;  // empty: as the read without the pipeline and the write without a seed answer it
    };
    const std::vector<Value> values{
        {"the largest value", std::numeric_limits<std::uint64_t>::max(), damaged},
        {"just above what the sequence column holds", kMaxStoredInteger + 1, damaged},
        {"zero", 0, bad},
        {"just above the peer stream's head", lineage_head + 1, ""},
    };
    const std::string url  = url_;
    const auto        read = [&](bool older) {
        return bounded_outcome([&] {
            PostgreSQLProgramTransitionStore store(url, v3_store_options());
            if (!older) return refusal_of([&] { return test_support::text(store.load_sync(mv3::kOwner, "parent")); });
            PostgresStoreTestAccess::StoreTransaction transaction(store);  // a read in a transaction: the older path
            return refusal_of([&] { return test_support::text(store.load_sync(mv3::kOwner, "parent")); });
        });
    };
    const auto write = [&](bool seeded) {
        return bounded_outcome([&] {
            PostgreSQLProgramTransitionStore store(url, v3_store_options());
            PostgresStoreTestAccess::set_v3_seeding(store, seeded);
            auto next = mv3::next_pub(s.increment, 50);
            mv3::attach_same_generation_lineage(next, *s.increment.run_lineage);
            return refusal_of([&] {
                return mv3::result_name(store.compare_publish_sync(mv3::kOwner, s.increment.journal_record.id, 1, next));
            });
        });
    };
    for (const Value& value : values) {
        fresh(value.sequence);
        const std::string by_read = read(false);
        const std::string by_older_read = value.expected.empty() ? read(true) : std::string();
        const std::string by_write = write(true);
        if (value.expected.empty()) {
            EXPECT_EQ(by_read, by_older_read) << value.name << ": the read";
            fresh(value.sequence);
            EXPECT_EQ(by_write, write(false)) << value.name << ": the write";
        } else {
            EXPECT_EQ(by_read, value.expected) << value.name << ": the read";
            EXPECT_EQ(by_write, value.expected) << value.name << ": the write";
        }
    }
}

// The widening of a closed read that missed a segment at the largest sequence holds, for that stream, at most the frame
// span of keys and the stream's first segment, within a bound of time and memory.
TEST_F(PostgresV3StoreDbTest, AReadsWideningOfASegmentMissedAtTheLargestSequenceHoldsAtMostTheFrameSpan) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(2);
    (void)publish_run(b, "missed-far", 2);
    const std::string url     = url_;
    const std::string outcome = bounded_outcome([&] {
        PostgreSQLProgramTransitionStore store(url, v3_store_options());  // the older layout's tables the statements read
        const PgConnPtr                  c = connect_pg(url.c_str());
        PostgresV3Codec                  codec(c.get(), mv3::config_with_k(2));
        const PostgresLayoutSource       layout(c.get(), codec.layout_serial(), true);
        const auto                       owner = layout.find_owner(mv3::kOwner);
        const auto                       run   = owner ? layout.find_run(*owner, "missed-far") : std::nullopt;
        if (!run) return std::string("the fixture's run is not stored");
        PostgresReadRequest request;
        request.runs = {"missed-far"};
        PostgresSeededLayout seed(layout, mv3::kOwner);
        seed.read_snapshot(c.get(), codec, request, PostgresReadForm::Closed, {}, true);
        const rv3::SegmentKey distant_key{rv3::StreamKind::Run, *run, std::numeric_limits<std::uint64_t>::max()};
        try {
            (void)seed.open_point_read_source(distant_key)->fetch(std::array{distant_key});
            return std::string("the closed read answered a segment its rows do not hold");
        } catch (const PostgresReadMiss&) {
        }
        const PostgresReadWidening widen = seed.widening(codec);
        const std::uint64_t        bound = std::max<std::uint64_t>(1, codec.longest_frame()) + 1;
        const auto held = static_cast<std::uint64_t>(std::count_if(widen.segments.begin(), widen.segments.end(), [&](const auto& k) {
            return k.kind == distant_key.kind && k.subject == distant_key.subject;
        }));
        if (!widen.segments.count(distant_key)) return std::string("the missed segment is not asked again");
        return held <= bound ? std::string("bounded") : std::to_string(held) + " keys, above " + std::to_string(bound);
    });
    EXPECT_EQ(outcome, "bounded");
}
#endif

// ---------------------------------------------------------------------------------------------------------------------
// The rows of a read's widened statements are refused as the base fetch refuses them.
// ---------------------------------------------------------------------------------------------------------------------

// A result made in the test: the format of each column (text or binary) and rows of cells (none: NULL).
detail::PipelineResult crafted_result(const std::vector<detail::PgWireFormat>&           formats,
                                      const std::vector<std::vector<std::optional<std::string>>>& rows) {
    detail::PipelineResult   res(PQmakeEmptyPGresult(nullptr, PGRES_TUPLES_OK));
    std::vector<std::string> names;
    names.reserve(formats.size());
    std::vector<PGresAttDesc> columns(formats.size());
    for (std::size_t i = 0; i < formats.size(); ++i) {
        names.push_back("c" + std::to_string(i));
        columns[i]           = PGresAttDesc{};
        columns[i].name      = names.back().data();
        columns[i].format    = static_cast<int>(formats[i]);
        columns[i].typlen    = -1;
        columns[i].atttypmod = -1;
    }
    EXPECT_EQ(PQsetResultAttrs(res.get(), static_cast<int>(columns.size()), columns.data()), 1);
    for (std::size_t r = 0; r < rows.size(); ++r) {
        for (std::size_t c = 0; c < rows[r].size(); ++c) {
            const auto& cell = rows[r][c];
            EXPECT_EQ(PQsetvalue(res.get(), static_cast<int>(r), static_cast<int>(c),
                                 cell ? const_cast<char*>(cell->data()) : nullptr, cell ? static_cast<int>(cell->size()) : -1),
                      1);
        }
    }
    return res;
}

std::string be_bytes(std::uint64_t value, int width) {
    std::string out;
    for (int i = width - 1; i >= 0; --i) out.push_back(static_cast<char>((value >> (8 * i)) & 0xFFU));
    return out;
}

// Each answer of a segment fetch the base fetch refuses is refused by a read's parser with the same error, and one it
// answers is held the same.
TEST_F(PostgresV3StoreDbTest, AReadRefusesTheFetchedRowsTheBaseFetchRefusesWithTheSameError) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());  // the tables
    const PostgresLayoutSource       layout(conn(), true);
    using Cell = std::optional<std::string>;
    using Row  = std::vector<Cell>;
    const auto     code = [](rv3::StreamKind kind) { return static_cast<std::uint64_t>(rv3::find_stream_kind(kind)->code); };
    std::uint64_t  undeclared = 0;
    while (rv3::find_stream_kind_code(static_cast<std::uint32_t>(undeclared)) != nullptr) ++undeclared;
    const auto bin = detail::PgWireFormat::Binary;
    const std::vector<detail::PgWireFormat> seven(7, bin);
    const std::vector<rv3::SegmentKey>      keys{{rv3::StreamKind::Run, 1, 1}, {rv3::StreamKind::Run, 1, 2}};
    const auto row = [&](std::uint64_t ord, Cell kind, std::uint64_t subject, std::uint64_t sequence, Cell header) {
        return Row{be_bytes(ord, 8), std::move(kind), be_bytes(subject, 8), be_bytes(sequence, 8), std::move(header),
                   std::string("body"), std::nullopt};
    };
    const Cell run  = be_bytes(code(rv3::StreamKind::Run), 2);
    const Row  held = row(0, run, 1, 1, std::string("header"));
    const Row  none{be_bytes(1, 8), std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt};
    struct Case {
        std::string                       name;
        std::vector<detail::PgWireFormat> formats;
        std::vector<Row>                  rows;
    };
    std::vector<Case> cases{
        {"a column fewer", std::vector<detail::PgWireFormat>(6, bin), {Row(held.begin(), held.end() - 1)}},
        {"a column in text", {bin, bin, bin, bin, bin, bin, detail::PgWireFormat::Text}, {held, none}},
        {"a row fewer", seven, {held}},
        {"a position out of range", seven, {held, row(2, run, 1, 2, std::string("header"))}},
        {"a position repeated", seven, {held, held}},
        {"a position that is NULL", seven, {held, Row{std::nullopt, run, be_bytes(1, 8), be_bytes(2, 8), std::string("h"), std::string("b"), std::nullopt}}},
        {"a kind of another width", seven, {held, row(1, be_bytes(code(rv3::StreamKind::Run), 4), 1, 2, std::string("h"))}},
        {"a negative subject", seven, {held, row(1, run, ~std::uint64_t{0}, 2, std::string("h"))}},
        {"sequence zero", seven, {held, row(1, run, 1, 0, std::string("h"))}},
        {"an undeclared stream kind", seven, {held, row(1, be_bytes(undeclared, 2), 1, 2, std::string("h"))}},
        {"the core thread's kind", seven, {held, row(1, be_bytes(code(rv3::StreamKind::CoreThread), 2), 1, 2, std::string("h"))}},
        {"a header that is NULL", seven, {held, row(1, run, 1, 2, std::nullopt)}},
    };
    for (const Case& c : cases) {
        const auto        res  = crafted_result(c.formats, c.rows);
        const std::string base = attempt([&] {
            (void)parse_fetched_segments(conn(), res.get(), keys.size());
            return std::string("answered");
        });
        PostgresSeededLayout seed(layout, mv3::kOwner);
        const std::string    read = attempt([&] {
            PostgresSeededLayoutTestAccess::take_fetched_segments(seed, conn(), keys, res.get());
            return std::string("answered");
        });
        EXPECT_TRUE(refused(base)) << c.name << ": the base fetch answered";
        EXPECT_EQ(read, base) << c.name;
    }
    // An answer both take: the first key held, the second held absent (no lookup past the rows).
    const auto good = crafted_result(seven, {held, none});
    const auto rows = parse_fetched_segments(conn(), good.get(), keys.size());
    ASSERT_EQ(rows.size(), 2U);
    PostgresSeededLayout seed(layout, mv3::kOwner);
    PostgresSeededLayoutTestAccess::take_fetched_segments(seed, conn(), keys, good.get());
    const auto got = seed.open_point_read_source(keys[0])->fetch(keys);
    EXPECT_EQ(seed.misses(), 0U) << "a fetched key was not held";
    ASSERT_EQ(got.size(), 2U);
    ASSERT_TRUE(got[0].has_value() && rows[0].has_value());
    EXPECT_EQ(got[0]->segment.header, rows[0]->segment.header);
    EXPECT_FALSE(got[1].has_value());
    EXPECT_FALSE(rows[1].has_value());
}

// A ref a read reads by ordinal is refused as the layout's ref reads refuse it.
TEST_F(PostgresV3StoreDbTest, AReadRefusesTheRefRowsTheLayoutsRefReadsRefuseWithTheSameError) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const PostgresLayoutSource       layout(conn(), true);
    using Cell             = std::optional<std::string>;
    const auto text        = detail::PgWireFormat::Text;
    const auto run_columns = std::vector<detail::PgWireFormat>(8, text);  // the owner, then the run ref's columns
    const std::vector<Cell> good{std::string("1"), std::string("3"), std::string("1"), std::string("sha256:h"),
                                 std::nullopt,     std::nullopt,     std::nullopt,     std::string("0")};
    const auto with = [&](std::size_t col, Cell cell) {
        auto row = good;
        row[col] = std::move(cell);
        return row;
    };
    struct Case {
        std::string       name;
        std::vector<Cell> row;
    };
    const std::vector<Case> cases{
        {"a head id that is NULL", with(3, std::nullopt)},
        {"a negative fence", with(2, std::string("-1"))},
        {"a sequence that is not an integer", with(1, std::string("three"))},
        {"a NULL from_v2", with(7, std::nullopt)},
    };
    for (const Case& c : cases) {
        const auto        res  = crafted_result(run_columns, {c.row});
        const std::string base = attempt([&] {
            (void)read_run_ref_columns(res.get(), 1);
            return std::string("answered");
        });
        PostgresSeededLayout seed(layout, mv3::kOwner);
        const std::string    read = attempt([&] {
            PostgresSeededLayoutTestAccess::take_ref(seed, rv3::StreamKind::Run, 7, res.get());
            return std::string("answered");
        });
        EXPECT_TRUE(refused(base)) << c.name << ": the layout's ref read answered";
        EXPECT_EQ(read, base) << c.name;
    }
}

// A read's widened statements refuse a stream kind the base fetch refuses before anything is sent, and answer a key
// or a ref no row can hold as the base layout answers it: absent, with no statement for the ref.
TEST_F(PostgresV3StoreDbTest, AReadsWidenedKeysOutsideTheLayoutAreAnsweredAsTheBaseLayoutAnswersThem) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(2);
    (void)publish_run(b, "widened", 2);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());  // the older layout's tables the statements read
    PostgresV3Codec                  codec(conn(), mv3::config_with_k(2));
    const PostgresLayoutSource layout(conn(), codec.layout_serial(), true);
    const auto                 owner = layout.find_owner(mv3::kOwner);
    ASSERT_TRUE(owner.has_value());
    const auto run = layout.find_run(*owner, "widened");
    ASSERT_TRUE(run.has_value());
    PostgresReadRequest request;
    request.runs = {"widened"};
    {
        PostgresReadWidening widen;
        widen.owner = *owner;
        widen.segments.insert(rv3::SegmentKey{rv3::StreamKind::CoreThread, *run, 1});
        PostgresSeededLayout seed(layout, mv3::kOwner);
        const auto           wire0 = detail::wire_counters_of(conn());
        const std::string    read  = attempt([&] {
            seed.read_snapshot(conn(), codec, request, PostgresReadForm::Closed, widen, true);
            return std::string("answered");
        });
        EXPECT_EQ((detail::wire_counters_of(conn()) - wire0).statements, 0U) << "statements were sent before the refusal";
        PostgresSegmentSource source(conn(), static_cast<std::int64_t>(*owner));
        const std::string     base = attempt([&] {
            const std::array<rv3::SegmentKey, 1> key{rv3::SegmentKey{rv3::StreamKind::CoreThread, *run, 1}};
            (void)source.fetch(key);
            return std::string("answered");
        });
        EXPECT_TRUE(refused(base));
        EXPECT_EQ(read, base);
        EXPECT_EQ(PQtransactionStatus(conn()), PQTRANS_IDLE);
    }
    {
        const rv3::SegmentKey beyond{rv3::StreamKind::Run, *run, kMaxStoredInteger + 1};
        PostgresReadWidening  widen;
        widen.owner = *owner;
        widen.segments.insert(beyond);
        widen.refs.insert({rv3::StreamKind::Run, kMaxStoredInteger + 1});
        PostgresSeededLayout seed(layout, mv3::kOwner);
        const std::string    read = attempt([&] {
            seed.read_snapshot(conn(), codec, request, PostgresReadForm::Closed, widen, true);
            const auto got = seed.open_point_read_source(beyond)->fetch(std::array{beyond});
            const auto ref = seed.run_ref(kMaxStoredInteger + 1);
            return std::string(got.at(0) ? "segment held" : "segment absent") + (ref ? ", ref held" : ", ref absent") +
                   (seed.misses() == 0 ? "" : ", a lookup missed");
        });
        PostgresSegmentSource source(conn(), static_cast<std::int64_t>(*owner));
        const auto            base_segment = source.fetch(std::array{beyond});
        const auto            base_ref     = layout.run_ref(kMaxStoredInteger + 1);
        EXPECT_EQ(read, std::string(base_segment.at(0) ? "segment held" : "segment absent") +
                            (base_ref ? ", ref held" : ", ref absent"));
    }
}

// A ref a read fetches by ordinal (the peer of a segment it read) is credited to the owner its row names, not to the
// owner scope of the read: a stream of another owner scope is held under that owner.
TEST_F(PostgresV3StoreDbTest, ARefAReadFetchesByOrdinalIsCreditedToTheOwnerItsRowNames) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(2);
    (void)publish_run(b, "own-run", 1);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());  // the older layout's tables the statements read
    PostgresV3Codec                  codec(conn(), mv3::config_with_k(2));
    const PostgresLayoutSource layout(conn(), codec.layout_serial(), true);
    const auto                 own = layout.find_owner(mv3::kOwner);
    ASSERT_TRUE(own.has_value());
    // A run, a lineage and a relation set of another owner scope, as rows (the database assigns their ordinals).
    const auto first_value = [](const detail::PipelineResult& res) { return std::string(PQgetvalue(res.get(), 0, 0)); };
    const std::string other_scope("owner-b"), run_id("b-run"), parent_id("b-parent"), lineage_id("b-lineage");
    const std::string other  = first_value(exec_pg_params(conn(), schema::kInsertOwnerSql, std::array{detail::PgParam::text(other_scope)}));
    const std::string b_run  = first_value(exec_pg_params(conn(), schema::kInsertRunSql,
                                                          std::array{detail::PgParam::text(other), detail::PgParam::text(run_id),
                                                                     detail::PgParam::null()}));
    const std::string b_par  = first_value(exec_pg_params(conn(), schema::kInsertRunSql,
                                                          std::array{detail::PgParam::text(other), detail::PgParam::text(parent_id),
                                                                     detail::PgParam::null()}));
    const std::string b_lin  = first_value(exec_pg_params(conn(), schema::kInsertLineageSql,
                                                          std::array{detail::PgParam::text(other), detail::PgParam::text(lineage_id)}));
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("run_segment") + " (owner_ordinal, run_ordinal, sequence, header, body) "
                          "VALUES (" + other + ", " + b_run + ", 1, E'\\\\x01'::bytea, E''::bytea)");
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("lineage_segment") + " (owner_ordinal, lineage_ordinal, sequence, header, body) "
                          "VALUES (" + other + ", " + b_lin + ", 1, E'\\\\x01'::bytea, E''::bytea)");
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("relation_segment") + " (owner_ordinal, parent_run_ordinal, sequence, header, body) "
                          "VALUES (" + other + ", " + b_par + ", 1, E'\\\\x01'::bytea, E''::bytea)");
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("run_ref") + " (owner_ordinal, run_ordinal, sequence, fence, head_id, from_v2) "
                          "VALUES (" + other + ", " + b_run + ", 1, 1, 'sha256:b-run', 0)");
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("lineage_ref") + " (owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) "
                          "VALUES (" + other + ", " + b_lin + ", 1, 'sha256:b-lineage', 0)");
    (void)exec_pg(conn(), "INSERT INTO " + pg_table("relation_ref") + " (owner_ordinal, parent_run_ordinal, sequence, head_id, from_v2) "
                          "VALUES (" + other + ", " + b_par + ", 1, 'sha256:b-parent', 0)");
    PostgresReadRequest request;
    request.runs = {"own-run"};  // the read's owner is held from its own statement
    PostgresReadWidening widen;
    widen.owner = *own;
    widen.refs  = {{rv3::StreamKind::Run, std::stoull(b_run)},
                   {rv3::StreamKind::Lineage, std::stoull(b_lin)},
                   {rv3::StreamKind::Relation, std::stoull(b_par)}};
    PostgresSeededLayout seed(layout, mv3::kOwner);
    seed.read_snapshot(conn(), codec, request, PostgresReadForm::Closed, widen, true);
    const auto owner_of = [&](auto&& lookup) {
        return attempt([&] {
            const std::optional<std::uint64_t> owner = lookup();
            return owner ? std::to_string(*owner) : std::string("none");
        });
    };
    EXPECT_EQ(owner_of([&] { return seed.run_owner(std::stoull(b_run)); }), other) << "the run";
    EXPECT_EQ(owner_of([&] { return seed.lineage_owner(std::stoull(b_lin)); }), other) << "the lineage";
    EXPECT_EQ(owner_of([&] { return seed.run_owner(std::stoull(b_par)); }), other) << "the relation set's parent";
    EXPECT_EQ(seed.misses(), 0U) << "a lookup the read's rows answer was not held: " << seed.last_miss();
    const auto ref = attempt([&] {
        const auto r = seed.run_ref(std::stoull(b_run));
        return r ? r->head_id : std::string("none");
    });
    EXPECT_EQ(ref, "sha256:b-run");
}

// ---------------------------------------------------------------------------------------------------------------------
// The read statements: each answers in one statement what the lookups of a read answer one at a time.
// ---------------------------------------------------------------------------------------------------------------------

class PostgresV3ReadStatements : public PostgresV3WriterDbTest {
protected:
    static constexpr std::uint64_t kFrame = 2;  // the frame of the fixture's codec, and the window the statements read

    // A run whose head is at frame index 0 (5 segments), one whose head is at index kFrame - 1 (6 segments), a run with
    // a lineage of one generation and 5 lineage segments, and a parent with 3 children whose relation ref has moved past
    // the rows of the first two: x1 at relation segment 1, x2 at 2, x3 at 3 and again (newer) at 4 and 5.
    void write_fixture() {
        mirror_ = std::make_unique<PgMirror>(conn(), std::nullopt);
        both_   = std::make_unique<mv3::Both>(kFrame);
        mv3::Both& b = *both_;
        (void)publish_run(b, "rs-five", 5);
        (void)publish_run(b, "rs-six", 6);
        auto lin = mv3::first_pub("rs-lin", mv3::solo_budget(), 10);
        mv3::attach_initial_lineage(lin);
        mv3::step_publish(b, "rs-lin 1", lin);
        for (int n = 2; n <= 5; ++n) {
            auto next = mv3::next_pub(lin, 10 * n);
            mv3::attach_same_generation_lineage(next, *lin.run_lineage);
            mv3::step_publish(b, "rs-lin " + std::to_string(n), next);
            lin = next;
        }
        mv3::step_publish(b, "rs-par", mv3::first_pub("rs-par", mv3::parent_budget(), 10));
        for (const char* child : {"x1", "x2", "x3"}) {
            mv3::step_relation(b, std::string("insert ") + child, mv3::RelationOp::Insert, "rs-par", 1, std::nullopt,
                               mv3::child_record(child, mv3::leaf_grant(), "rs-par", 1, ProgramChildState::Publishing),
                               ProgramChildRelationStatus::Applied);
        }
        auto x3  = mv3::child_record("x3", mv3::leaf_grant(), "rs-par", 1, ProgramChildState::Dispatched);
        mv3::step_relation(b, "update x3", mv3::RelationOp::Update, "rs-par", 1, std::nullopt, x3,
                           ProgramChildRelationStatus::Applied);
        x3.state           = ProgramChildState::Cancelled;
        x3.terminal_result = record_v3_cases::relation_child_result("x3", ProgramTerminalStatus::Cancelled);
        mv3::step_relation(b, "end x3", mv3::RelationOp::Update, "rs-par", 1, std::nullopt, x3,
                           ProgramChildRelationStatus::Applied);
        // A store opened on the database: the older layout's tables the statements look into exist.
        store_ = std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options());
    }

    // The segments of a frame window that ends at `end`: the stream's first segment and the kFrame segments up to
    // `end` (computed here, not by the statements).
    static std::set<std::uint64_t> window_ending_at(std::uint64_t end) {
        std::set<std::uint64_t> out{1};
        for (std::uint64_t s = end > kFrame ? end - kFrame + 1 : 1; s <= end; ++s) out.insert(s);
        return out;
    }

    // A read statement's rows, in binary, with the owner scope, an id, `third` and the frame as text parameters.
    detail::PipelineResult read_rows(std::string_view sql, const std::vector<std::string>& params) const {
        std::vector<detail::PgParam> wire;
        for (const auto& p : params) wire.push_back(detail::PgParam::text(p));
        auto res = detail::exec_params_formatted(conn(), sql, wire, detail::PgWireFormat::Binary);
        EXPECT_EQ(PQresultStatus(res.get()), PGRES_TUPLES_OK) << PQresultErrorMessage(res.get());
        return res;
    }
    static std::optional<std::uint64_t> u64(PGresult* res, int row, int col) {
        if (PQgetisnull(res, row, col)) return std::nullopt;
        EXPECT_EQ(PQgetlength(res, row, col), 8);
        const auto*   raw = reinterpret_cast<const unsigned char*>(PQgetvalue(res, row, col));
        std::uint64_t val = 0;
        for (int i = 0; i < 8; ++i) val = (val << 8U) | raw[i];
        return val;
    }
    static std::optional<std::string> bytes(PGresult* res, int row, int col) {
        if (PQgetisnull(res, row, col)) return std::nullopt;
        return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
    }
    static bool boolean(PGresult* res, int row, int col) { return !PQgetisnull(res, row, col) && PQgetvalue(res, row, col)[0] != 0; }

    // The segment rows of a statement (sequence column `seq`, then header, body, peers at `header`..`header + 2`)
    // against the window ending at `end` and against the stored segments the layout fetches for the same keys.
    void expect_window(PGresult* res, int seq, int header, record_v3::StreamKind kind, std::uint64_t subject,
                       std::optional<std::uint64_t> end, const PostgresLayoutSource& layout, const std::string& what) {
        std::set<std::uint64_t>          got;
        std::vector<record_v3::SegmentKey> keys;
        for (int row = 0; row < PQntuples(res); ++row) {
            const auto s = u64(res, row, seq);
            if (!s) continue;
            got.insert(*s);
            keys.push_back(record_v3::SegmentKey{kind, subject, *s});
        }
        EXPECT_EQ(got, end ? window_ending_at(*end) : std::set<std::uint64_t>{}) << what << ": the window";
        if (keys.empty()) return;
        const auto stored = layout.open_point_read_source(keys.back())->fetch(keys);
        ASSERT_EQ(stored.size(), keys.size()) << what;
        int at = 0;
        for (int row = 0; row < PQntuples(res); ++row) {
            if (PQgetisnull(res, row, seq)) continue;
            const auto& expect = stored[static_cast<std::size_t>(at++)];
            ASSERT_TRUE(expect.has_value()) << what << ": segment " << *u64(res, row, seq);
            EXPECT_EQ(bytes(res, row, header), expect->segment.header) << what;
            EXPECT_EQ(bytes(res, row, header + 1), expect->segment.body) << what;
            EXPECT_EQ(bytes(res, row, header + 2), expect->peers) << what;
        }
    }

    std::unique_ptr<PgMirror>                         mirror_;
    std::unique_ptr<mv3::Both>                        both_;
    std::unique_ptr<PostgreSQLProgramTransitionStore> store_;
};

TEST_F(PostgresV3ReadStatements, TheRunReadEqualsTheComposedLookups) {
    write_fixture();
    const PostgresLayoutSource layout(conn(), true);
    const auto                 scope = layout.open_read_scope();  // one snapshot for the statement and the lookups
    ASSERT_NE(scope, nullptr);
    const std::string frame = std::to_string(kFrame);
    for (const std::string id : {"rs-five", "rs-six", "rs-lin", "x1", "no-such-run"}) {
        const auto  rows  = read_rows(schema::kReadRunSql, {mv3::kOwner, id, frame});
        PGresult*   res   = rows.get();
        ASSERT_GE(PQntuples(res), 1) << id;
        const auto owner = layout.find_owner(mv3::kOwner);
        EXPECT_EQ(u64(res, 0, 0), owner) << id;
        const auto run = owner ? layout.find_run(*owner, id) : std::nullopt;
        EXPECT_EQ(u64(res, 0, 1), run) << id;
        EXPECT_EQ(boolean(res, 0, 10), run_stream_presence(conn(), mv3::kOwner, id).v2) << id;
        const auto ref = run ? layout.run_ref(*run) : std::nullopt;
        EXPECT_EQ(u64(res, 0, 3), ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt) << id;
        EXPECT_EQ(u64(res, 0, 4), ref ? std::optional<std::uint64_t>(ref->fence) : std::nullopt) << id;
        EXPECT_EQ(bytes(res, 0, 5), ref ? std::optional<std::string>(ref->head_id) : std::nullopt) << id;
        EXPECT_EQ(u64(res, 0, 2), run ? layout.run_lineage(*run) : std::nullopt) << id;
        const auto lineage_id = id == "rs-lin" ? std::optional<std::string>(program_run_lineage_id(mv3::kOwner, id))
                                               : std::nullopt;
        EXPECT_EQ(bytes(res, 0, 15), lineage_id) << id;
        if (lineage_id) {
            EXPECT_EQ(layout.find_lineage(*owner, *lineage_id), u64(res, 0, 2)) << id;
        }
        expect_window(res, 11, 12, record_v3::StreamKind::Run, run.value_or(0),
                      ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt, layout, "run " + id);
    }
    scope->finish();
}

TEST_F(PostgresV3ReadStatements, TheRelationReadsEqualTheComposedLookups) {
    write_fixture();
    const PostgresLayoutSource layout(conn(), true);
    const auto                 scope = layout.open_read_scope();
    ASSERT_NE(scope, nullptr);
    const std::string frame  = std::to_string(kFrame);
    const auto        owner  = layout.find_owner(mv3::kOwner);
    ASSERT_TRUE(owner.has_value());
    const auto parent = layout.find_run(*owner, "rs-par");
    ASSERT_TRUE(parent.has_value());
    const auto ref = layout.relation_ref(mv3::RelationSubject{*parent});
    ASSERT_TRUE(ref.has_value());
    EXPECT_EQ(ref->sequence, 5U) << "the fixture's relation ref is not where the test expects it";

    // The head: the set's columns, and the run id of each segment's child.
    {
        const auto rows = read_rows(schema::kReadRelationHeadSql, {mv3::kOwner, "rs-par", frame});
        PGresult*  res  = rows.get();
        ASSERT_GE(PQntuples(res), 1);
        EXPECT_EQ(u64(res, 0, 0), owner);
        EXPECT_EQ(u64(res, 0, 1), parent);
        EXPECT_EQ(u64(res, 0, 2), std::optional<std::uint64_t>(ref->sequence));
        EXPECT_EQ(bytes(res, 0, 3), std::optional<std::string>(ref->head_id));
        EXPECT_EQ(boolean(res, 0, 5), relation_stream_presence(conn(), mv3::kOwner, "rs-par").v2);
        for (int row = 0; row < PQntuples(res); ++row) {
            const auto child = u64(res, row, 7);
            ASSERT_TRUE(child.has_value());
            const auto observed = read_rows(schema::kSelectRunRefObserverByOrdinalSql, {std::to_string(*child)});
            ASSERT_EQ(PQntuples(observed.get()), 1);
            EXPECT_EQ(bytes(res, row, 12), bytes(observed.get(), 0, 1)) << "the child's run id";
            EXPECT_EQ(boolean(res, row, 11),
                      layout.has_child_row(*owner, mv3::RelationSubject{*parent}, *child, *u64(res, row, 6)));
        }
        expect_window(res, 6, 8, record_v3::StreamKind::Relation, *parent, ref->sequence, layout, "relation head");
    }
    // One child's row: the child's ordinal, its newest index row, and the window that ends at that row's segment.
    for (const std::string child : {"x1", "x2", "x3", "rs-five", "no-such-child"}) {
        const auto rows = read_rows(schema::kReadRelationRowSql, {mv3::kOwner, "rs-par", child, frame});
        PGresult*  res  = rows.get();
        ASSERT_GE(PQntuples(res), 1) << child;
        EXPECT_EQ(u64(res, 0, 0), owner) << child;
        EXPECT_EQ(u64(res, 0, 1), parent) << child;
        EXPECT_EQ(u64(res, 0, 2), std::optional<std::uint64_t>(ref->sequence)) << child;
        const auto ordinal = layout.find_run(*owner, child);
        EXPECT_EQ(u64(res, 0, 12), ordinal) << child;
        const auto newest =
            ordinal ? layout.child_segment(*owner, mv3::RelationSubject{*parent}, *ordinal) : std::nullopt;
        EXPECT_EQ(u64(res, 0, 13), newest) << child;
        EXPECT_EQ(newest.has_value(), child.front() == 'x') << child << ": the fixture";
        for (int row = 0; row < PQntuples(res); ++row) {
            if (PQgetisnull(res, row, 6)) continue;
            EXPECT_EQ(boolean(res, row, 11), layout.has_child_row(*owner, mv3::RelationSubject{*parent},
                                                                  *u64(res, row, 7), *u64(res, row, 6)))
                << child;
        }
        expect_window(res, 6, 8, record_v3::StreamKind::Relation, *parent, newest, layout, "relation row " + child);
    }
    scope->finish();
}

TEST_F(PostgresV3ReadStatements, TheGenerationReadEqualsTheComposedLookups) {
    write_fixture();
    const PostgresLayoutSource layout(conn(), true);
    const auto                 scope = layout.open_read_scope();
    ASSERT_NE(scope, nullptr);
    const std::string frame      = std::to_string(kFrame);
    const std::string lineage_id = program_run_lineage_id(mv3::kOwner, "rs-lin");
    const auto        owner      = layout.find_owner(mv3::kOwner);
    ASSERT_TRUE(owner.has_value());
    for (const std::string id : {lineage_id, std::string("no-such-lineage")}) {
        const auto lineage = layout.find_lineage(*owner, id);
        const auto ref     = lineage ? layout.lineage_ref(*lineage) : std::nullopt;
        if (id == lineage_id) {
            ASSERT_TRUE(ref.has_value());
            EXPECT_GT(ref->sequence, kFrame + 1) << "the fixture's lineage head does not hold the first segment out";
        }
        for (const std::uint64_t g : {1ULL, 2ULL}) {
            const auto rows = read_rows(schema::kReadGenerationSql, {mv3::kOwner, id, std::to_string(g), frame});
            PGresult*  res  = rows.get();
            ASSERT_GE(PQntuples(res), 1) << id;
            EXPECT_EQ(u64(res, 0, 0), owner) << id;
            EXPECT_EQ(u64(res, 0, 1), lineage) << id;
            EXPECT_EQ(u64(res, 0, 3), ref ? std::optional<std::uint64_t>(ref->sequence) : std::nullopt) << id;
            EXPECT_EQ(boolean(res, 0, 6), lineage_stream_presence(conn(), mv3::kOwner, id).v2) << id;
            const auto locator = lineage ? layout.generation(*owner, *lineage, g) : std::nullopt;
            EXPECT_EQ(locator.has_value(), id == lineage_id && g == 1) << id << " " << g << ": the fixture";
            EXPECT_EQ(u64(res, 0, 12), locator ? std::optional(locator->lineage_segment_sequence) : std::nullopt);
            EXPECT_EQ(u64(res, 0, 13), locator ? std::optional(locator->run_ordinal) : std::nullopt);
            EXPECT_EQ(u64(res, 0, 14), locator ? std::optional(locator->run_segment_sequence) : std::nullopt);
            expect_window(res, 7, 9, record_v3::StreamKind::Lineage, lineage.value_or(0),
                          locator ? std::optional(locator->lineage_segment_sequence) : std::nullopt, layout,
                          "generation " + std::to_string(g) + " of " + id);
        }
    }
    scope->finish();
}

// A later generation, whose lineage segment lies past the first frame of the lineage: its window ends at that segment
// and holds the stream's first segment apart from it.
TEST_F(PostgresV3ReadStatements, TheGenerationReadOfAGenerationPastTheFirstFrameEqualsTheComposedLookups) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(kFrame);
    mv3::script_ShapesTheStoreCannotBeGivenReadBackAsWritten(b);
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());  // the older layout's tables the statement reads
    const PostgresLayoutSource       layout(conn(), true);
    const auto                       scope = layout.open_read_scope();
    ASSERT_NE(scope, nullptr);
    const std::string frame      = std::to_string(kFrame);
    const std::string lineage_id = program_run_lineage_id(mv3::kOwner, "lin-1");
    const auto        owner      = layout.find_owner(mv3::kOwner);
    ASSERT_TRUE(owner.has_value());
    const auto lineage = layout.find_lineage(*owner, lineage_id);
    ASSERT_TRUE(lineage.has_value());
    const auto later = layout.generation(*owner, *lineage, 2);
    ASSERT_TRUE(later.has_value()) << "the fixture's lineage has no second generation";
    EXPECT_GT(later->lineage_segment_sequence, kFrame + 1) << "the fixture's second generation lies in the first frame";
    for (const std::uint64_t g : {1ULL, 2ULL, 3ULL}) {
        const auto rows = read_rows(schema::kReadGenerationSql, {mv3::kOwner, lineage_id, std::to_string(g), frame});
        PGresult*  res  = rows.get();
        ASSERT_GE(PQntuples(res), 1) << g;
        EXPECT_EQ(u64(res, 0, 1), lineage) << g;
        const auto locator = layout.generation(*owner, *lineage, g);
        EXPECT_EQ(u64(res, 0, 12), locator ? std::optional(locator->lineage_segment_sequence) : std::nullopt) << g;
        EXPECT_EQ(u64(res, 0, 13), locator ? std::optional(locator->run_ordinal) : std::nullopt) << g;
        EXPECT_EQ(u64(res, 0, 14), locator ? std::optional(locator->run_segment_sequence) : std::nullopt) << g;
        expect_window(res, 7, 9, record_v3::StreamKind::Lineage, *lineage,
                      locator ? std::optional(locator->lineage_segment_sequence) : std::nullopt, layout,
                      "generation " + std::to_string(g));
    }
    scope->finish();
}

// ---------------------------------------------------------------------------------------------------------------------
// The plans of a read's statements: no table is read more than once by one statement, whatever the planner's
// statistics (none, of every row, or of a few rows before the owner grew).
// ---------------------------------------------------------------------------------------------------------------------

// The rows each table gave the scan nodes of a statement's plan (each node's rows and the rows its filters removed,
// times its loops), from EXPLAIN (ANALYZE, FORMAT JSON) with the statement's parameters bound, read as JSON. `plan`
// receives the plan's text.
std::map<std::string, double> rows_read_by_table(PGconn* conn, std::string_view sql,
                                                 const std::vector<std::string>& params, std::string& plan) {
    std::vector<detail::PgParam> wire;
    for (const auto& p : params) wire.push_back(detail::PgParam::text(p));
    const auto res = exec_pg_params(conn, "EXPLAIN (ANALYZE, FORMAT JSON) " + std::string(sql), wire);
    plan = std::string(PQgetvalue(res.get(), 0, 0), static_cast<std::size_t>(PQgetlength(res.get(), 0, 0)));
    std::map<std::string, double>                   read;
    const std::function<void(const neograph::json&)> walk = [&](const neograph::json& node) {
        if (node.contains("Relation Name")) {
            double rows = node["Actual Rows"].get<double>();
            for (const char* removed : {"Rows Removed by Filter", "Rows Removed by Index Recheck"}) {
                if (node.contains(removed)) rows += node[removed].get<double>();
            }
            read[node["Relation Name"].get<std::string>()] += rows * node["Actual Loops"].get<double>();
        }
        if (node.contains("Plans")) {
            const neograph::json children = node["Plans"];
            for (std::size_t i = 0; i < children.size(); ++i) walk(children[i]);
        }
    };
    walk(neograph::json::parse(plan)[0]["Plan"]);
    return read;
}

// Runs `first`..`last` of the owner with ordinal `owner`, each with its own lineage of one generation, written as rows
// into the tables a run's lineage generations are read from (ids content-addressed, as the store's are).
void insert_runs_of_one_generation_each(PGconn* conn, const std::string& owner, std::uint64_t first, std::uint64_t last) {
    const std::string first_text = std::to_string(first);
    const std::string last_text  = std::to_string(last);
    const std::array  params{detail::PgParam::text(owner), detail::PgParam::text(first_text),
                            detail::PgParam::text(last_text)};
    const std::string rows = " FROM generate_series($2::int8, $3::int8) i";
    for (const std::string& sql : {
             "INSERT INTO " + pg_table("lineage") + "(ordinal, owner_ordinal, lineage_id) SELECT i, $1::int8, "
             "'sha256:' || encode(sha256(convert_to('lineage ' || i, 'UTF8')), 'hex')" + rows,
             "INSERT INTO " + pg_table("run") + "(ordinal, owner_ordinal, run_id, lineage_ordinal) SELECT i, $1::int8, "
             "'sha256:' || encode(sha256(convert_to('run ' || i, 'UTF8')), 'hex'), i" + rows,
             "INSERT INTO " + pg_table("run_segment") + "(owner_ordinal, run_ordinal, sequence, header, body, peers) "
             "SELECT $1::int8, i, 1, '\\x01'::bytea, '\\x'::bytea, '\\x'::bytea" + rows,
             "INSERT INTO " + pg_table("lineage_segment") + "(owner_ordinal, lineage_ordinal, sequence, generation_ordinal, "
             "header, body, peers) SELECT $1::int8, i, 1, 1, '\\x01'::bytea, '\\x'::bytea, '\\x'::bytea" + rows,
             "INSERT INTO " + pg_table("generation_index") + "(owner_ordinal, lineage_ordinal, generation_ordinal, "
             "lineage_segment_sequence, run_ordinal, run_segment_sequence) SELECT $1::int8, i, 1, 1, i, 1" + rows}) {
        (void)exec_pg_params(conn, sql, params);
    }
}

// The statement a store sends for the generation list of a run's lineage, from what the store sent: in a read of the
// run's lineage and in the first batch of a write that reads it (a takeover of the run).
std::vector<std::pair<std::string, std::string>> run_lineage_generation_statements_sent(const std::string& url) {
    std::vector<std::pair<std::string, std::string>> out;
    PostgreSQLProgramTransitionStore store(url, v3_store_options());
    PostgresStoreTestAccess::record_v3_reads(store, true);
    auto pub = mv3::first_pub("generations-of", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(pub);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
    (void)store.load_run_lineage_sync(mv3::kOwner, "generations-of");
    (void)store.compare_publish_takeover_sync(mv3::kOwner, "generations-of", pub.journal_record.id, 1);
    const auto take = [&](const std::vector<PostgresSeedLog>& logs, const std::string& what) {
        for (const auto& log : logs) {
            for (std::size_t i = 0; i < log.statements.size(); ++i) {
                if (log.statements[i] == PostgresSeedStatement::RunLineageGenerations) {
                    out.emplace_back(what, std::string(log.sql[i]));
                    return;
                }
            }
        }
        ADD_FAILURE() << what << " sent no generation list of a run's lineage";
    };
    take(PostgresStoreTestAccess::take_v3_read_log(store), "a read");
    take(PostgresStoreTestAccess::take_v3_write_seed_log(store), "a write's first batch");
    return out;
}

// The statements a store sends for the generation list of a run's lineage (in a read and in a write's first batch), on
// an owner scope with more and more runs: for the first run and the newest, no table gives its plan more rows than the
// table holds (a plan that reads every generation row of the owner scope and looks each one up in the run table reads
// that table once per generation row), and the answer is the run's own generation.
TEST_F(PostgresV3StoreDbTest, AReadsGenerationListOfARunsLineageReadsNoTableMoreThanOnceWhateverTheStatistics) {
    const auto statements = run_lineage_generation_statements_sent(url_);
    ASSERT_EQ(statements.size(), 2U);
    for (const auto& [sender, text] : statements) {
    SCOPED_TRACE(sender);
    const std::string_view sql = text;
    const std::string      scope(mv3::kOwner);
    const std::vector<std::string> tables{pg_table("owner"),       pg_table("run"),             pg_table("lineage"),
                                          pg_table("run_segment"), pg_table("lineage_segment"), pg_table("generation_index")};
    std::string analyze = "ANALYZE ";
    for (std::size_t i = 0; i < tables.size(); ++i) analyze += (i ? ", " : "") + tables[i];
    const auto cell = [](PGresult* res, int row, int col) {
        return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
    };
    std::unique_ptr<PostgreSQLProgramTransitionStore> store;  // creates the store's tables, never analyzed
    std::string                                       owner;
    const auto fresh_tables = [&] {
        store.reset();
        reset_all_program_tables(conn());
        store = std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options());
        const auto res = exec_pg_params(conn(), schema::kInsertOwnerSql, std::array{detail::PgParam::text(scope)});
        owner = cell(res.get(), 0, 0);
    };
    const auto expect_no_table_read_twice = [&](std::uint64_t held, const std::string& statistics) {
        for (const std::uint64_t run : {std::uint64_t{1}, held}) {
            const std::string ordinal = std::to_string(run);
            const auto        id_res  = exec_pg_params(conn(), "SELECT run_id FROM " + pg_table("run") + " WHERE ordinal = $1::int8",
                                                       std::array{detail::PgParam::text(ordinal)});
            const std::string id      = cell(id_res.get(), 0, 0);
            const std::string what    = statistics + ", " + std::to_string(held) + " runs, run " + ordinal;
            std::string       plan;
            for (const auto& [table, read] : rows_read_by_table(conn(), sql, {scope, id}, plan)) {
                const auto   count = exec_pg(conn(), "SELECT count(*) FROM " + table);
                const double holds = std::stod(cell(count.get(), 0, 0));
                EXPECT_LE(read, holds) << what << ": the plan read " << read << " rows of " << table << ", which holds "
                                       << holds << "\n" << plan;
            }
            const auto answer = exec_pg_params(conn(), sql, std::array{detail::PgParam::text(scope), detail::PgParam::text(id)});
            ASSERT_EQ(PQntuples(answer.get()), 1) << what;
            EXPECT_EQ(cell(answer.get(), 0, 0), "1") << what << ": the generation";
            EXPECT_EQ(cell(answer.get(), 0, 2), ordinal) << what << ": the generation's run";
        }
    };
    // The runs of the owner scope, in the steps the fixture grows them by.
    const std::array<std::uint64_t, 17> sizes{16, 32, 48, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 512, 768, 1024};
    constexpr std::uint64_t             kFew = 8;

    fresh_tables();
    std::uint64_t held = 0;
    for (const std::uint64_t size : sizes) {
        insert_runs_of_one_generation_each(conn(), owner, held + 1, size);
        held = size;
        expect_no_table_read_twice(held, "no statistics");
    }
    (void)exec_pg(conn(), analyze);
    expect_no_table_read_twice(held, "statistics of every run");

    fresh_tables();
    insert_runs_of_one_generation_each(conn(), owner, 1, kFew);
    (void)exec_pg(conn(), analyze);
    held = kFew;
    for (const std::uint64_t size : sizes) {
        if (size <= held) continue;
        insert_runs_of_one_generation_each(conn(), owner, held + 1, size);
        held = size;
        expect_no_table_read_twice(held, "statistics of " + std::to_string(kFew) + " runs");
    }
    }
}

// The statement a store sends for a run's index rows (in a read of the run and in a write's first batch), on an owner
// scope with more and more runs, each with a ref and one effect index row: for the first run and the newest, the rows
// its plan reads from each table do not grow with the number of runs the owner scope holds (a plan that reads every
// ref of the owner scope and looks each one up reads them all for every run), with or without the planner's
// statistics, and the answer is the run's own row.
TEST_F(PostgresV3StoreDbTest, TheIndexRowsAStoreSendsForARunReadNoMoreRowsAsTheOwnerScopeHoldsMoreRuns) {
    std::vector<std::pair<std::string, std::string>> statements;
    {
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        PostgresStoreTestAccess::record_v3_reads(store, true);
        const auto pub = mv3::first_pub("index-rows-of", mv3::solo_budget(), 10);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        (void)store.load_sync(mv3::kOwner, "index-rows-of");
        for (const auto& [what, logs] : {std::pair{std::string("a read"), PostgresStoreTestAccess::take_v3_read_log(store)},
                                         std::pair{std::string("a write's first batch"),
                                                   PostgresStoreTestAccess::take_v3_write_seed_log(store)}}) {
            bool found = false;
            for (const auto& log : logs) {
                for (std::size_t i = 0; i < log.statements.size() && !found; ++i) {
                    if (log.statements[i] != PostgresSeedStatement::RunIndexRows) continue;
                    statements.emplace_back(what, std::string(log.sql[i]));
                    found = true;
                }
            }
            EXPECT_TRUE(found) << what << " sent no index rows of a run";
        }
    }
    const std::string scope(mv3::kOwner);
    const std::string frame("8");
    const auto cell = [](PGresult* res, int row, int col) {
        return std::string(PQgetvalue(res, row, col), static_cast<std::size_t>(PQgetlength(res, row, col)));
    };
    const std::vector<std::string> tables{pg_table("owner"), pg_table("run"), pg_table("run_ref"),
                                          pg_table("effect_id_index"), pg_table("synthesis_head_index")};
    std::string analyze = "ANALYZE ";
    for (std::size_t i = 0; i < tables.size(); ++i) analyze += (i ? ", " : "") + tables[i];
    // Refs and one effect index row for runs `first`..`last` (their rows inserted by the generation fixture).
    const auto insert_refs_and_effects = [&](const std::string& owner, std::uint64_t first, std::uint64_t last) {
        const std::string first_text = std::to_string(first);
        const std::string last_text  = std::to_string(last);
        const std::array  params{detail::PgParam::text(owner), detail::PgParam::text(first_text),
                                detail::PgParam::text(last_text)};
        const std::string rows = " FROM generate_series($2::int8, $3::int8) i";
        for (const std::string& sql : {
                 "INSERT INTO " + pg_table("run_ref") + "(owner_ordinal, run_ordinal, sequence, fence, head_id) "
                 "SELECT $1::int8, i, 1, 1, 'sha256:' || encode(sha256(convert_to('head ' || i, 'UTF8')), 'hex')" + rows,
                 "INSERT INTO " + pg_table("effect_id_index") + "(owner_ordinal, run_ordinal, digest, sequence) "
                 "SELECT $1::int8, i, sha256(convert_to('effect ' || i, 'UTF8')), 1" + rows}) {
            (void)exec_pg_params(conn(), sql, params);
        }
    };
    const std::vector<std::uint64_t> sizes{64, 256, 1024};
    for (const auto& [sender, text] : statements) {
        SCOPED_TRACE(sender);
        reset_all_program_tables(conn());
        { PostgreSQLProgramTransitionStore tables_of(url_, v3_store_options()); }  // creates the tables, never analyzed
        const auto        owner_res = exec_pg_params(conn(), schema::kInsertOwnerSql, std::array{detail::PgParam::text(scope)});
        const std::string owner     = cell(owner_res.get(), 0, 0);
        // Rows read per table for the first run and the newest, at each size.
        std::map<std::uint64_t, std::map<std::string, double>> first_reads, newest_reads;
        const auto read_at = [&](std::uint64_t held, const std::string& statistics) {
            for (const std::uint64_t run : {std::uint64_t{1}, held}) {
                const std::string ordinal = std::to_string(run);
                const auto id_res = exec_pg_params(conn(), "SELECT run_id FROM " + pg_table("run") + " WHERE ordinal = $1::int8",
                                                   std::array{detail::PgParam::text(ordinal)});
                const std::string id = cell(id_res.get(), 0, 0);
                std::string       plan;
                auto              read = rows_read_by_table(conn(), text, {scope, id, frame}, plan);
                (run == 1 ? first_reads : newest_reads)[held] = read;
                const auto answer = exec_pg_params(conn(), text,
                                                   std::array{detail::PgParam::text(scope), detail::PgParam::text(id),
                                                              detail::PgParam::text(frame)});
                EXPECT_EQ(PQntuples(answer.get()), 1) << statistics << ", " << held << " runs, run " << ordinal << "\n" << plan;
            }
        };
        std::uint64_t held = 0;
        for (const std::uint64_t size : sizes) {
            insert_runs_of_one_generation_each(conn(), owner, held + 1, size);
            insert_refs_and_effects(owner, held + 1, size);
            held = size;
            read_at(held, "no statistics");
        }
        for (const auto* reads : {&first_reads, &newest_reads}) {
            for (const auto& [table, rows] : reads->at(sizes.back())) {
                const double before = reads->at(sizes[sizes.size() - 2]).count(table) ? reads->at(sizes[sizes.size() - 2]).at(table) : 0;
                EXPECT_LE(rows, before) << "no statistics: the plan read " << rows << " rows of " << table << " at "
                                        << sizes.back() << " runs, " << before << " at " << sizes[sizes.size() - 2];
            }
        }
        (void)exec_pg(conn(), analyze);
        first_reads.clear();
        newest_reads.clear();
        read_at(held, "statistics of every run");
        insert_runs_of_one_generation_each(conn(), owner, held + 1, held * 2);
        insert_refs_and_effects(owner, held + 1, held * 2);
        read_at(held * 2, "statistics of half the runs");
        for (const auto* reads : {&first_reads, &newest_reads}) {
            for (const auto& [table, rows] : reads->at(held * 2)) {
                const double before = reads->at(held).count(table) ? reads->at(held).at(table) : 0;
                EXPECT_LE(rows, before) << "statistics: the plan read " << rows << " rows of " << table << " at "
                                        << held * 2 << " runs, " << before << " at " << held;
            }
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// The store's writes of the binary layout.
// ---------------------------------------------------------------------------------------------------------------------

std::string answer_text(ProgramTransitionPublishResult result) { return mv3::result_name(result); }

std::string answer_text(const ProgramChildRelationOutcome& outcome) {
    return "status " + std::to_string(static_cast<int>(outcome.status)) + " refusal " +
           std::to_string(static_cast<int>(outcome.refusal)) + " row " + test_support::text(outcome.relation) + " head " +
           test_support::text(outcome.head);
}

template <class Call>
std::string answer_of(Call&& call) {
    try {
        return answer_text(call());
    } catch (const std::exception& error) {
        return std::string("threw ") + typeid(error).name() + ": " + error.what();
    }
}

// Every store call of a pair, made again on a PostgreSQL store and on an SQLite store, both of write format 3 and of the
// pair's write profile, each on a database of its own for the pair.
class StoreTwins {
public:
    StoreTwins(PGconn* conn, std::string url) : conn_(conn), url_(std::move(url)) {
        saved_      = mv3::both_hooks();
        auto& hooks = mv3::both_hooks();
        hooks.on_store_publish = [this](mv3::Both& b, const std::string& expected, std::uint64_t fence,
                                        const ProgramTransitionPublication&         pub,
                                        const std::optional<ProgramExecutionLease>& expected_lease,
                                        const std::optional<ProgramExecutionLease>& next_lease,
                                        ProgramTransitionPublishResult              answer) {
            ensure_world(b);
            written.runs.insert(pub.run_record.run_id());
            for (const auto* lineage : {&pub.run_lineage, &pub.fork_source_lineage, &pub.recorded_replay_source_lineage}) {
                if (!*lineage) continue;
                written.lineages.insert((*lineage)->lineage_id());
                written.lineage_heads[(*lineage)->lineage_id()].insert((*lineage)->id());
            }
            const auto publish = [&](auto& store) {
                return store.compare_publish_execution_sync(b.owner, expected, fence, pub, expected_lease, next_lease);
            };
            compare(b, "publication " + pub.run_record.run_id(), answer_text(answer),
                    answer_of([&] { return publish(*pg_); }), answer_of([&] { return publish(*sqlite_); }));
        };
        hooks.on_store_takeover = [this](mv3::Both& b, const std::string& run_id, const std::string& expected,
                                         std::uint64_t fence, const std::optional<ProgramExecutionLease>& expected_lease,
                                         ProgramTransitionPublishResult answer) {
            ensure_world(b);
            written.runs.insert(run_id);
            const auto take = [&](auto& store) {
                return expected_lease
                           ? store.compare_publish_takeover_execution_sync(b.owner, run_id, expected, fence, *expected_lease)
                           : store.compare_publish_takeover_sync(b.owner, run_id, expected, fence);
            };
            compare(b, "takeover " + run_id, answer_text(answer), answer_of([&] { return take(*pg_); }),
                    answer_of([&] { return take(*sqlite_); }));
        };
        hooks.on_store_relation = [this](mv3::Both& b, bool insert, const std::string& parent, std::uint64_t fence,
                                         std::optional<std::uint64_t> expected_row_version,
                                         const ProgramChildRecord& child, const ProgramChildRelationOutcome& answer) {
            ensure_world(b);
            written.runs.insert(parent);
            written.runs.insert(child.child_run_id);
            const auto write = [&](auto& store) {
                return insert ? store.insert_child_relation_sync(b.owner, parent, fence, child)
                              : store.update_child_relation_sync(b.owner, parent, fence, expected_row_version, child);
            };
            compare(b, std::string(insert ? "relation insert " : "relation update ") + child.child_run_id,
                    answer_text(answer), answer_of([&] { return write(*pg_); }),
                    answer_of([&] { return write(*sqlite_); }));
        };
        hooks.on_pair_end = [this](const mv3::Both& b) {
            if (&b == active_) active_ = nullptr;
        };
        // Every write of the in-memory layout, the ones a store call made and the ones a script makes without one.
        hooks.on_v3_publication = [this](mv3::Both&, const mv3::PublicationWrite&) { ++layout_writes; };
        hooks.on_v3_takeover    = [this](mv3::Both&, const mv3::TakeoverWrite&) { ++layout_writes; };
        hooks.on_v3_relation    = [this](mv3::Both&, const mv3::RelationWrite&) { ++layout_writes; };
    }
    ~StoreTwins() { mv3::both_hooks() = std::move(saved_); }
    StoreTwins(const StoreTwins&)            = delete;
    StoreTwins& operator=(const StoreTwins&) = delete;

    PgMirror::Written written;
    std::uint64_t     compared      = 0;
    std::uint64_t     published     = 0;
    std::uint64_t     layout_writes = 0;

private:
    void ensure_world(const mv3::Both& b) {
        if (&b == active_) return;
        active_ = &b;
        written = PgMirror::Written{};
        pg_.reset();
        sqlite_.reset();
        dir_.reset();
        reset_all_program_tables(conn_);
        const auto configuration = mv3::config_with_k(*b.v3.codec().write_profile().restart_frame_k);
        pg_ = std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options());
        PostgresStoreTestAccess::reconfigure_v3_codec(*pg_, configuration);
        misses_before_ = PostgresStoreTestAccess::v3_seed_misses(*pg_);
        dir_ = std::make_unique<::neograph::graph::test_support::UniqueTempDir>("ng-pg-v3-store-twin");
        SQLiteProgramTransitionStore::Options sqlite_options;
        sqlite_options.write_format = sv3::schema::kV3WriteFormat;
        sqlite_ = std::make_unique<SQLiteProgramTransitionStore>(dir_->file("twin.db"), sqlite_options);
        detail::SqliteStoreShadowAccess::reconfigure_write_codec(*sqlite_, configuration, true);
    }

    void compare(mv3::Both& b, const std::string& label, const std::string& memory, const std::string& pg,
                 const std::string& sqlite) {
        SCOPED_TRACE("store call: " + label);
        EXPECT_EQ(pg, memory) << "the PostgreSQL store answered otherwise than the in-memory store";
        EXPECT_EQ(sqlite, memory) << "the SQLite store answered otherwise than the in-memory store";
        const std::string pg_rows = logical_layout(postgres_dialect(conn_));
        const std::string sqlite_rows =
            logical_layout(sqlite_dialect(detail::SqliteStoreShadowAccess::database_handle(*sqlite_)));
        EXPECT_TRUE(pg_rows == sqlite_rows) << "the two stores hold other rows\n  PostgreSQL: " << pg_rows.substr(0, 600)
                                            << "\n  SQLite:     " << sqlite_rows.substr(0, 600);
        const std::uint64_t misses = PostgresStoreTestAccess::v3_seed_misses(*pg_);
        EXPECT_EQ(misses, misses_before_) << "the write read " << (misses - misses_before_)
                                          << " time(s) past its seed: " << PostgresStoreTestAccess::v3_last_seed_miss(*pg_);
        test_support::Differences found;
        compare_store_reads(b, written, *pg_, found);
        for (const std::string& entry : found) ADD_FAILURE() << "after " << label << ": " << entry;
        misses_before_ = PostgresStoreTestAccess::v3_seed_misses(*pg_);
        ++compared;
        if (memory == answer_text(ProgramTransitionPublishResult::Published)) ++published;
    }

    PGconn*                                              conn_;
    std::string                                          url_;
    mv3::BothHooks                                       saved_;
    const mv3::Both*                                     active_ = nullptr;
    std::unique_ptr<PostgreSQLProgramTransitionStore>    pg_;
    std::unique_ptr<::neograph::graph::test_support::UniqueTempDir>  dir_;
    std::unique_ptr<SQLiteProgramTransitionStore>        sqlite_;
    std::uint64_t                                        misses_before_ = 0;
};

class PostgresV3StoreWritesDifferentialDbTest : public PostgresV3WriterDbTest,
                                                public ::testing::WithParamInterface<StoreReadsParam> {};

TEST_P(PostgresV3StoreWritesDifferentialDbTest, EveryScriptWritesTheSameRowsThroughThePostgresStoreAsTheSqliteStore) {
    const auto [frame_k, script_index] = GetParam();
    const auto                     scripts = mv3::differential_scripts();
    const mv3::DifferentialScript& script  = scripts.at(script_index);
    StoreTwins                     twins(conn(), url_);
    std::unique_ptr<mv3::ScopedSimulatedClock> clock;
    if (script.needs_simulated_clock) clock = std::make_unique<mv3::ScopedSimulatedClock>();
    script.run(frame_k);
    ASSERT_GT(twins.layout_writes, 0U) << "the script wrote nothing";
    if (twins.compared == 0) {
        // A script that writes the layout only in shapes no store call is given (its writes are made on the layout
        // directly) has nothing to make on a store.
        std::cout << "[postgres-v3-store] " << script.name << ": no store call, " << twins.layout_writes
                  << " layout writes made without one\n";
    }
}

INSTANTIATE_TEST_SUITE_P(
    Scripts, PostgresV3StoreWritesDifferentialDbTest,
    ::testing::Combine(::testing::Values(1ULL, 2ULL, 8ULL),
                       ::testing::Range<std::size_t>(0, mv3::differential_scripts().size())),
    [](const ::testing::TestParamInfo<StoreReadsParam>& info) {
        return "k" + std::to_string(std::get<0>(info.param)) + "_" +
               std::string(mv3::differential_scripts().at(std::get<1>(info.param)).name);
    });

// A store whose writes take the owner scope's lock after the transaction's snapshot (the order of the older layout's writers).
void lock_after_snapshot(PostgreSQLProgramTransitionStore& store) {
    auto hooks                       = std::make_shared<detail::PublicationTestHooks>();
    hooks->owner_lock_after_snapshot = true;
    store.set_publication_test_hooks(hooks);
}

// Whether the binary layout holds the run's stream.
bool binary_layout_holds_run(PGconn* conn, const std::string& run_id) {
    return run_stream_presence(conn, mv3::kOwner, run_id).v3;
}

TEST_F(PostgresV3StoreDbTest, AStoreOfTheV3FormatLazilySeedsStreamsOfTheOlderLayoutAndPreservesHistory) {
    PostgreSQLProgramTransitionStore older(url_, v2_store_options());
    const auto                       old_run = mv3::first_pub("old-run", mv3::parent_budget(), 10);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, old_run), ProgramTransitionPublishResult::Published);

    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       next = mv3::next_pub(old_run, 20);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, old_run.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto run_presence = run_stream_presence(conn(), mv3::kOwner, "old-run");
    EXPECT_TRUE(run_presence.v2);
    EXPECT_TRUE(run_presence.v3);
    EXPECT_TRUE(run_presence.v3_from_v2);
    EXPECT_TRUE(binary_layout_holds_run(conn(), "old-run"));
    const auto latest = store.latest_sync(mv3::kOwner, "old-run");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, next.journal_record.id);
    const auto events = store.load_events_sync(mv3::kOwner, "old-run", 0);
    ASSERT_EQ(events.size(), 1U);
    EXPECT_EQ(events[0].sequence, 1U);
    try {
        (void)older.compare_publish_sync(mv3::kOwner, old_run.journal_record.id, 1, mv3::next_pub(old_run, 30));
        ADD_FAILURE() << "older write_format=2 writer succeeded on lazily seeded run stream";
    } catch (const PostgresV3Error& error) {
        EXPECT_EQ(error.reason(), PostgresV3ErrorReason::V3StreamUnderWriteFormat2);
    }

    const auto old_tk = mv3::first_pub("old-takeover", mv3::parent_budget(), 10);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, old_tk), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.compare_publish_takeover_sync(mv3::kOwner, "old-takeover", old_tk.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
    const auto tk_presence = run_stream_presence(conn(), mv3::kOwner, "old-takeover");
    EXPECT_TRUE(tk_presence.v2);
    EXPECT_TRUE(tk_presence.v3);
    EXPECT_TRUE(tk_presence.v3_from_v2);
    try {
        (void)older.compare_publish_takeover_sync(mv3::kOwner, "old-takeover", old_tk.journal_record.id, 1);
        ADD_FAILURE() << "older write_format=2 takeover succeeded on lazily seeded run stream";
    } catch (const PostgresV3Error& error) {
        EXPECT_EQ(error.reason(), PostgresV3ErrorReason::V3StreamUnderWriteFormat2);
    }

    const auto old_rel = mv3::first_pub("old-rel", mv3::parent_budget(), 10);
    ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, old_rel), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(older.insert_child_relation_sync(
                  mv3::kOwner, "old-rel", 1,
                  mv3::child_record("old-kid-v2", mv3::leaf_grant(), "old-rel", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    EXPECT_EQ(store.insert_child_relation_sync(
                  mv3::kOwner, "old-rel", 1,
                  mv3::child_record("old-kid-v3", mv3::leaf_grant(), "old-rel", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    const auto rel_presence = relation_stream_presence(conn(), mv3::kOwner, "old-rel");
    EXPECT_TRUE(rel_presence.v2);
    EXPECT_TRUE(rel_presence.v3);
    EXPECT_TRUE(rel_presence.v3_from_v2);
    const auto relations = store.load_child_relations_sync(mv3::kOwner, "old-rel", false);
    ASSERT_EQ(relations.size(), 2U);
    EXPECT_EQ(relations[0].child_run_id(), "old-kid-v2");
    EXPECT_EQ(relations[1].child_run_id(), "old-kid-v3");
    try {
        (void)older.insert_child_relation_sync(
            mv3::kOwner, "old-rel", 1,
            mv3::child_record("old-kid-v2-late", mv3::leaf_grant(), "old-rel", 1, ProgramChildState::Publishing));
        ADD_FAILURE() << "older write_format=2 relation insert succeeded on lazily seeded relation stream";
    } catch (const PostgresV3Error& error) {
        EXPECT_EQ(error.reason(), PostgresV3ErrorReason::V3StreamUnderWriteFormat2);
    }
}

// A store's sessions carry an application name of their test's role and this process, so that a poll of the server's
// activity looks only at this test's sessions, whatever else the server runs.
std::string role_name(const std::string& role) {
    // One tag per test process, unique across runs (a process id alone may be reused by a later run's process).
    static const std::string tag = ::neograph::graph::test_support::unique_temp_name("ngv3-");
    return tag + "-" + role;
}
// The connection string `url` (a URI or keywords) with the session's application name, and server options when given,
// built from libpq's own parse of it.
std::string role_url(const std::string& url, const std::string& role, const std::string& options = {}) {
    char*             error  = nullptr;
    PQconninfoOption* parsed = PQconninfoParse(url.c_str(), &error);
    if (!parsed) {
        const std::string message = error ? error : "the test connection string does not parse";
        PQfreemem(error);
        throw std::runtime_error(message);
    }
    const auto quoted = [](const std::string& value) {
        std::string out = "'";
        for (const char ch : value) {
            if (ch == '\\' || ch == '\'') out.push_back('\\');
            out.push_back(ch);
        }
        return out + "'";
    };
    std::string out;
    for (const PQconninfoOption* option = parsed; option->keyword; ++option) {
        const std::string keyword(option->keyword);
        if (keyword == "application_name" || (keyword == "options" && !options.empty()) || !option->val) continue;
        out += keyword + "=" + quoted(option->val) + " ";
    }
    PQconninfoFree(parsed);
    out += "application_name=" + quoted(role_name(role));
    if (!options.empty()) out += " options=" + quoted(options);
    return out;
}

// Sessions of the given roles that wait for (granted false) or hold (granted true) the owner scope's own advisory lock in
// this database: the lock's key from its typed pg_locks columns, the session from pg_stat_activity.
int owner_lock_sessions(PGconn* c, const std::vector<std::string>& roles, bool granted) {
    std::string names = "{";
    for (std::size_t i = 0; i < roles.size(); ++i) names += (i == 0 ? "\"" : ",\"") + role_name(roles[i]) + "\"";
    names += "}";
    const std::string owner(mv3::kOwner);
    const std::string held = granted ? "true" : "false";
    const auto        res  = exec_pg_params(
        c,
        "SELECT count(*) FROM pg_locks l JOIN pg_stat_activity a ON a.pid = l.pid "
        "WHERE l.locktype = 'advisory' AND l.granted = $3::bool AND l.objsubid = 1 "
        "AND l.database = (SELECT oid FROM pg_database WHERE datname = current_database()) "
        "AND l.classid = ((hashtextextended($1, 0) >> 32) & 4294967295)::oid "
        "AND l.objid = (hashtextextended($1, 0) & 4294967295)::oid AND a.application_name = ANY($2::text[])",
        std::array{detail::PgParam::text(owner), detail::PgParam::text(names), detail::PgParam::text(held)});
    return std::stoi(PQgetvalue(res.get(), 0, 0));
}

// The owner scope's advisory lock, held by a third session until released.
class OwnerLockHolder {
public:
    explicit OwnerLockHolder(const std::string& url) : conn_(PQconnectdb(url.c_str())) {
        if (PQstatus(conn_) != CONNECTION_OK) throw std::runtime_error("the lock holder could not connect");
        exec("BEGIN");
        const std::string                    owner(mv3::kOwner);
        const std::array<detail::PgParam, 1> params{detail::PgParam::text(owner)};
        (void)exec_pg_params(conn_, "SELECT pg_advisory_xact_lock(hashtextextended($1, 0))", params);
    }
    ~OwnerLockHolder() {
        if (held_) exec("ROLLBACK");
        PQfinish(conn_);
    }
    OwnerLockHolder(const OwnerLockHolder&)            = delete;
    OwnerLockHolder& operator=(const OwnerLockHolder&) = delete;

    // The sessions of `roles` that wait for the owner scope's lock.
    [[nodiscard]] int waiters(const std::vector<std::string>& roles) const { return owner_lock_sessions(conn_, roles, false); }
    void release() {
        exec("COMMIT");
        held_ = false;
    }

private:
    void exec(const char* sql) const {
        PGresult* res = PQexec(conn_, sql);
        const bool ok = PQresultStatus(res) == PGRES_COMMAND_OK;
        PQclear(res);
        if (!ok) throw std::runtime_error(std::string("the lock holder failed: ") + sql);
    }
    PGconn* conn_;
    bool    held_ = true;
};

TEST_F(PostgresV3StoreDbTest, TwoFirstPublicationsOfOneRunRacingPublishOnceAndTheOtherIsAnsweredFromTheStoredRun) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
    // The retry path: both stores take the owner scope's lock after their snapshot, as a writer without the lock order does.
    lock_after_snapshot(first);
    lock_after_snapshot(second);
    // The owner exists before the race, so that the race is about the run alone.
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("race-before", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    const auto one   = mv3::first_pub("race-run", mv3::solo_budget(), 10);
    const auto other = mv3::first_pub("race-run", mv3::solo_budget(), 11);
    ASSERT_NE(one.journal_record.id, other.journal_record.id);
    std::array<ProgramTransitionPublishResult, 2> answers{};
    {
        OwnerLockHolder holder(url_);
        auto            a = std::async(std::launch::async, [&] { return first.compare_publish_sync(mv3::kOwner, {}, 1, one); });
        auto            b = std::async(std::launch::async, [&] { return second.compare_publish_sync(mv3::kOwner, {}, 1, other); });
        // Both publications began their transactions and wait for the owner scope's lock: each one's snapshot is older than
        // whatever the other commits.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (holder.waiters({"first", "second"}) < 2) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the two publications did not both wait for the lock";
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        holder.release();
        answers = {a.get(), b.get()};
    }
    const auto published = std::count(answers.begin(), answers.end(), ProgramTransitionPublishResult::Published);
    const auto conflicts = std::count(answers.begin(), answers.end(), ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(published, 1) << mv3::result_name(answers[0]) << " / " << mv3::result_name(answers[1]);
    EXPECT_EQ(conflicts, 1) << mv3::result_name(answers[0]) << " / " << mv3::result_name(answers[1]);
    const PostgreSQLProgramTransitionStore& loser = answers[0] == ProgramTransitionPublishResult::Published ? second : first;
    const PostgreSQLProgramTransitionStore& winner = answers[0] == ProgramTransitionPublishResult::Published ? first : second;
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(winner), 0U);
    EXPECT_GE(PostgresStoreTestAccess::v3_write_retries(loser), 1U)
        << "the publication that lost was not started again on a newer snapshot";
    const auto& won = answers[0] == ProgramTransitionPublishResult::Published ? one : other;
    EXPECT_EQ(first.latest_sync(mv3::kOwner, "race-run")->id, won.journal_record.id);
    EXPECT_TRUE(binary_layout_holds_run(conn(), "race-run"));
    std::cout << "[postgres-v3-store] race: the second publication started again "
              << PostgresStoreTestAccess::v3_write_retries(loser) << " time(s), after: "
              << PostgresStoreTestAccess::v3_last_retry_cause(loser) << "\n";
}

// Runs two writes on two stores while a third session holds the owner scope's lock, so that both begin their transactions
// (and take their snapshots) before either is granted the lock; returns their answers.
template <class First, class Second>
auto race_under_the_owner_lock(const std::string& url, First&& first, Second&& second) {
    OwnerLockHolder holder(url);
    auto            a        = std::async(std::launch::async, std::forward<First>(first));
    auto            b        = std::async(std::launch::async, std::forward<Second>(second));
    const auto      deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (holder.waiters({"first", "second"}) < 2) {
        if (std::chrono::steady_clock::now() > deadline) {
            ADD_FAILURE() << "the two writes did not both wait for the owner scope's lock";
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    holder.release();
    return std::pair{a.get(), b.get()};
}

TEST_F(PostgresV3StoreDbTest, TwoIncrementsOfOneRunRacingPublishOnceAndTheOtherIsAConflictAfterItsCommitIsRefused) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
    // The retry path: both stores take the owner scope's lock after their snapshot, as a writer without the lock order does.
    lock_after_snapshot(first);
    lock_after_snapshot(second);
    const auto                       start = mv3::first_pub("race-increments", mv3::solo_budget(), 10);
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto one   = mv3::next_pub(start, 20);
    const auto other = mv3::next_pub(start, 21);
    ASSERT_NE(one.journal_record.id, other.journal_record.id);
    const auto [a, b] = race_under_the_owner_lock(
        url_, [&] { return first.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, one); },
        [&] { return second.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, other); });
    ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
        << mv3::result_name(a) << " / " << mv3::result_name(b);
    const bool                              first_won = a == ProgramTransitionPublishResult::Published;
    const PostgreSQLProgramTransitionStore& loser     = first_won ? second : first;
    EXPECT_EQ(first_won ? b : a, ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(loser), 1U);
    EXPECT_EQ(first.latest_sync(mv3::kOwner, "race-increments")->id,
              (first_won ? one : other).journal_record.id);
    std::cout << "[postgres-v3-store] increment race: the other increment started again after: "
              << PostgresStoreTestAccess::v3_last_retry_cause(loser) << "\n";
}

TEST_F(PostgresV3StoreDbTest, TwoChildrenOfOneParentInsertedTogetherAreBothAppliedTheLaterOnANewerSnapshot) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
    // The retry path: both stores take the owner scope's lock after their snapshot, as a writer without the lock order does.
    lock_after_snapshot(first);
    lock_after_snapshot(second);
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("race-parent", mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    const auto [a, b] = race_under_the_owner_lock(
        url_,
        [&] {
            return first.insert_child_relation_sync(
                mv3::kOwner, "race-parent", 1,
                mv3::child_record("race-kid-1", mv3::leaf_grant(), "race-parent", 1, ProgramChildState::Publishing));
        },
        [&] {
            return second.insert_child_relation_sync(
                mv3::kOwner, "race-parent", 1,
                mv3::child_record("race-kid-2", mv3::leaf_grant(), "race-parent", 1, ProgramChildState::Publishing));
        });
    EXPECT_EQ(a.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(b.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(first) + PostgresStoreTestAccess::v3_write_retries(second), 1U)
        << "the later insert did not start again on a newer snapshot, or started again more than once";
    std::set<std::string> kids;
    for (const auto& row : first.load_child_relations_sync(mv3::kOwner, "race-parent", false))
        kids.insert(row.child_run_id());
    EXPECT_EQ(kids, (std::set<std::string>{"race-kid-1", "race-kid-2"}));
    const auto head = first.load_child_relation_head_sync(mv3::kOwner, "race-parent");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->data().epoch, 2U) << "the two inserts are not two epochs of the parent's set";
    const PostgreSQLProgramTransitionStore& later =
        PostgresStoreTestAccess::v3_write_retries(first) > 0 ? first : second;
    std::cout << "[postgres-v3-store] child race: the later insert started again after: "
              << PostgresStoreTestAccess::v3_last_retry_cause(later) << "\n";
}

// The absent-ref case: the run is named (a parent's child row made its identity row) and has no ref, so both first
// publications find its ordinal and plan from a snapshot without a ref; what holds the later one back is its commit.
TEST_F(PostgresV3StoreDbTest, TwoFirstPublicationsOfANamedRunWithoutARefRacingPublishOnceTheOtherRefusedAtCommit) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
    // The retry path: both stores take the owner scope's lock after their snapshot, as a writer without the lock order does.
    lock_after_snapshot(first);
    lock_after_snapshot(second);
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("named-parent", mv3::parent_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(first
                  .insert_child_relation_sync(mv3::kOwner, "named-parent", 1,
                                              mv3::child_record("named-run", mv3::leaf_grant(), "named-parent", 1,
                                                                ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    const std::string run_id = "named-run";
    const auto        named  = exec_pg_params(conn(), "SELECT count(*) FROM neograph_program_v3_run WHERE run_id = $1",
                                              std::array{detail::PgParam::text(run_id)});
    ASSERT_EQ(std::string(PQgetvalue(named.get(), 0, 0)), "1") << "the run has no identity row";
    ASSERT_FALSE(binary_layout_holds_run(conn(), run_id)) << "the run has a ref";
    const auto one   = mv3::first_pub(run_id, mv3::solo_budget(), 20);
    const auto other = mv3::first_pub(run_id, mv3::solo_budget(), 21);
    const auto [a, b] = race_under_the_owner_lock(
        url_, [&] { return first.compare_publish_sync(mv3::kOwner, {}, 1, one); },
        [&] { return second.compare_publish_sync(mv3::kOwner, {}, 1, other); });
    ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
        << mv3::result_name(a) << " / " << mv3::result_name(b);
    const bool                              first_won = a == ProgramTransitionPublishResult::Published;
    const PostgreSQLProgramTransitionStore& loser     = first_won ? second : first;
    EXPECT_EQ(first_won ? b : a, ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(loser), 1U);
    EXPECT_EQ(first.latest_sync(mv3::kOwner, run_id)->id, (first_won ? one : other).journal_record.id);
    std::cout << "[postgres-v3-store] named-run race: the other first publication started again after: "
              << PostgresStoreTestAccess::v3_last_retry_cause(loser) << "\n";
}

TEST_F(PostgresV3StoreDbTest, APublicationWhoseCommitAnswerIsLostIsAnsweredFromTheStoredRun) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       pub   = mv3::first_pub("lost-commit", mv3::solo_budget(), 10);
    auto                             hooks = std::make_shared<detail::PublicationTestHooks>();
    hooks->after_send                      = [](int socket) { (void)::shutdown(socket, SHUT_RDWR); };
    store.set_publication_test_hooks(hooks);
    const int old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
    store.set_publication_test_hooks(nullptr);
    EXPECT_NE(PostgresStoreTestAccess::recorded_session_pid(store), old_pid) << "the store kept the lost session";
    EXPECT_TRUE(binary_layout_holds_run(conn(), "lost-commit"));
    EXPECT_EQ(store.latest_sync(mv3::kOwner, "lost-commit")->id, pub.journal_record.id);
    // The same publication again is already present.
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::AlreadyPresent);
}

// What one publication of each kind costs: the four shapes the writer's own count test writes (a first publication with
// a lineage, an increment, a child first publication with its spawn row, the child's end with its completion row), at
// k = 2. The store's write sends exactly the statements the writer sends for the same plan, in one pipeline; the rest of
// what the store sends are the reads of its validation and planning. A store of the older format, for comparison.
TEST_F(PostgresV3StoreDbTest, AStorePublicationOfEachKindWritesWhatTheWriterWritesInOnePipeline) {
    const auto pc = parent_and_child();
    const std::array<std::pair<const char*, const ProgramTransitionPublication*>, 4> writes{{
        {"first publication with a lineage", &pc.parent},
        {"increment", &pc.increment},
        {"child first publication with its spawn row", &pc.child},
        {"child end with its completion row", &pc.child_end},
    }};
    const auto expected_head = [&](std::size_t i) {
        return i == 1 ? pc.parent.journal_record.id : i == 3 ? pc.child.journal_record.id : std::string();
    };
    std::vector<detail::PgWireCounters> writer;
    {
        PgMirror  mirror(conn(), std::nullopt);
        mv3::Both b(2);
        for (const auto& [label, pub] : writes) mv3::step_publish(b, label, *pub);
        ASSERT_EQ(mirror.records.size(), writes.size());
        for (const WriteRecord& record : mirror.records) writer.push_back(record.spent);
    }
    const auto run = [&](PostgreSQLProgramTransitionStore& store, bool v3) {
        PGconn* const store_conn = PostgresStoreTestAccess::connection_handle(store);
        std::vector<std::pair<detail::PgWireCounters, detail::PgWireCounters>> spent;
        for (std::size_t i = 0; i < writes.size(); ++i) {
            const auto& pub   = *writes[i].second;
            const auto  wire0 = detail::wire_counters_of(store_conn);
            EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, expected_head(i), pub.run_record.continuation().fence, pub),
                      ProgramTransitionPublishResult::Published)
                << writes[i].first;
            spent.emplace_back(detail::wire_counters_of(store_conn) - wire0,
                               v3 ? PostgresStoreTestAccess::v3_last_commit_spent(store) : detail::PgWireCounters{});
        }
        return spent;
    };
    reset_all_program_tables(conn());
    std::vector<std::pair<detail::PgWireCounters, detail::PgWireCounters>> binary;
    {
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));
        // The store's first write raises the store header's write format: a write of its own, before the four.
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("cost-first", mv3::solo_budget(), 5)),
                  ProgramTransitionPublishResult::Published);
        binary = run(store, true);
        EXPECT_TRUE(binary_layout_holds_run(conn(), "child-1"));
    }
    reset_all_program_tables(conn());
    std::vector<std::pair<detail::PgWireCounters, detail::PgWireCounters>> older;
    {
        PostgreSQLProgramTransitionStore store(url_, v2_store_options());
        older = run(store, false);
    }
    for (std::size_t i = 0; i < writes.size(); ++i) {
        const auto& [total, commit] = binary[i];
        EXPECT_EQ(commit.statements, writer[i].statements) << writes[i].first << ": the store's write is not the writer's";
        EXPECT_EQ(commit.pipeline_syncs, 1U) << writes[i].first;
        EXPECT_EQ(commit.round_trips, 1U) << writes[i].first;
        std::cout << "[postgres-v3-store] " << writes[i].first << ": binary layout " << total.statements
                  << " statements / " << total.round_trips << " round trips (the write " << commit.statements
                  << " statements, 1 round trip; the writer's " << writer[i].statements << "); older layout "
                  << older[i].first.statements << " / " << older[i].first.round_trips << "\n";
    }
}


// ---------------------------------------------------------------------------------------------------------------------
// The seeded reads of a write: one batch that begins the transaction, takes the owner scope's lock and reads every stream of
// the write, and the write's own pipeline.
// ---------------------------------------------------------------------------------------------------------------------

// The statements of a write's first batch under Slice 11 (READ COMMITTED + shared owner advisory xact lock +
// Rule-6 per-stream FOR SHARE/UPDATE locks, with committed ordinal caching and optional Round 1a->1b split).
struct SeedShape {
    std::set<std::string>                           runs;
    std::set<std::string>                           lineages;
    std::set<std::string>                           relation_parents;
    std::set<std::pair<std::string, std::string>>   relation_rows;
    std::vector<detail::transition::StreamLock>     lineage_locks;
    std::vector<detail::transition::StreamLock>     run_locks;
    std::vector<detail::transition::StreamLock>     relation_locks;
    std::set<std::string>                           new_runs;
    std::set<std::string>                           new_lineages;
    std::uint64_t                                   effect_runs                  = 0;
    std::uint64_t                                   run_lineages                 = 0;
    bool                                            needs_active_generation_runs = false;
    bool                                            needs_source_logical_run     = false;

    std::uint64_t expected_statements(PGconn* c, std::set<std::string>& cached_runs,
                                      std::set<std::string>& cached_lineages,
                                      std::set<std::string>& cached_run_lineages,
                                      std::set<std::string>& cached_active_lineages,
                                      std::uint64_t&         expected_seed_round_trips,
                                      bool*                  expected_folded_inserts = nullptr) const {
        const auto lookup_ordinal = [&](const char* table, const std::string& col,
                                        const std::string& id) -> std::optional<std::uint64_t> {
            const std::string sql = "SELECT ordinal FROM " + std::string(table) + " WHERE " + col + " = $1";
            const auto        res = exec_pg_params(c, sql, std::array{detail::PgParam::text(id)});
            if (PQntuples(res.get()) == 0 || PQgetisnull(res.get(), 0, 0)) return std::nullopt;
            return std::stoull(PQgetvalue(res.get(), 0, 0));
        };
        const auto count_lock_batches = [&](const char* table, const std::string& col,
                                            const std::set<std::string>&                       ids,
                                            const std::vector<detail::transition::StreamLock>& explicit_locks,
                                            std::uint64_t&                                     existing_count) {
            std::map<std::string, detail::transition::LockMode, std::less<>> merged;
            for (const auto& id : ids) merged.emplace(id, detail::transition::LockMode::Share);
            for (const auto& lk : explicit_locks) {
                auto [it, inserted] = merged.emplace(lk.id, lk.mode);
                if (!inserted && lk.mode == detail::transition::LockMode::Update) {
                    it->second = detail::transition::LockMode::Update;
                }
            }
            struct OrderedLock {
                std::uint64_t                ord;
                std::string                  id;
                detail::transition::LockMode mode;
            };
            std::vector<OrderedLock> existing;
            existing.reserve(merged.size());
            for (const auto& [id, mode] : merged) {
                if (const auto ord = lookup_ordinal(table, col, id)) existing.push_back({*ord, id, mode});
            }
            existing_count = existing.size();
            std::sort(existing.begin(), existing.end(), [](const OrderedLock& a, const OrderedLock& b) {
                if (a.ord != b.ord) return a.ord < b.ord;
                return a.id < b.id;
            });
            std::uint64_t batches = 0;
            std::size_t   idx     = 0;
            while (idx < existing.size()) {
                ++batches;
                std::size_t run_end = idx + 1;
                while (run_end < existing.size() && existing[run_end].mode == existing[idx].mode) ++run_end;
                idx = run_end;
            }
            return batches;
        };
        std::set<std::string> uncached_runs;
        for (const auto& id : runs) {
            if (!cached_runs.count(id) && !(new_runs.count(id) && run_lineages == 0)) uncached_runs.insert(id);
        }
        for (const auto& id : relation_parents) {
            if (!cached_runs.count(id) && !(new_runs.count(id) && run_lineages == 0)) uncached_runs.insert(id);
        }
        std::set<std::string> uncached_lineages;
        for (const auto& id : lineages) {
            if (!cached_lineages.count(id) && !new_lineages.count(id)) uncached_lineages.insert(id);
        }
        const bool need_round0 = !uncached_runs.empty() || !uncached_lineages.empty() ||
                                 (run_lineages > 0 && cached_run_lineages.empty());
        std::uint64_t total = 4;  // BEGIN, LockOwnerSharedXact, Profiles, TransactionId
        if (need_round0) {
            total += uncached_runs.size() + uncached_lineages.size() +
                     (run_lineages > 0 && cached_run_lineages.empty() ? 1U : 0U);
        }
        std::uint64_t       existing_lineages   = 0;
        std::uint64_t       existing_runs       = 0;
        std::uint64_t       existing_relations  = 0;
        const std::uint64_t lineage_lock_stmts  = count_lock_batches(
            "neograph_program_v3_lineage", "lineage_id", lineages, lineage_locks, existing_lineages);
        const std::uint64_t run_lock_stmts      = count_lock_batches(
            "neograph_program_v3_run", "run_id", runs, run_locks, existing_runs);
        const std::uint64_t relation_lock_stmts = count_lock_batches(
            "neograph_program_v3_run", "run_id", relation_parents, relation_locks, existing_relations);
        std::set<std::string> child_filtered_parents;
        for (const auto& row : relation_rows) child_filtered_parents.insert(row.first);
        total += lineage_lock_stmts + run_lock_stmts + relation_lock_stmts + run_lineages;
        total += (runs.empty() ? 0U : 2U) + (lineages.empty() ? 0U : 2U) + (relation_parents.empty() ? 0U : 1U) +
                 child_filtered_parents.size() + effect_runs + 2 * run_lineages;
        bool warm_active_cached = !need_round0 && !needs_source_logical_run && !lineages.empty();
        for (const auto& id : lineages) {
            if (!cached_active_lineages.count(id) && !new_lineages.count(id)) warm_active_cached = false;
        }
        const bool two_rounds = needs_active_generation_runs && existing_lineages > 0 && !warm_active_cached;
        if (expected_folded_inserts) {
            *expected_folded_inserts =
                !need_round0 && !needs_source_logical_run && !two_rounds &&
                (!needs_active_generation_runs || existing_lineages == 0 || warm_active_cached);
        }
        expected_seed_round_trips = (need_round0 ? 1U : 0U) + (two_rounds ? 2U : 1U);
        return total;
    }
};

SeedShape publication_seed(const std::string& expected_head, const ProgramTransitionPublication& pub) {
    const std::uint64_t fence   = pub.run_record.continuation().fence;
    const auto          vouched = detail::transition::prepare_vouched_transition(mv3::kOwner, expected_head, fence, pub,
                                                                        nullptr, nullptr, nullptr, nullptr);
    EXPECT_TRUE(vouched.has_value());
    const detail::transition::TransitionRequest request{
        mv3::kOwner, expected_head, fence, pub, vouched->text(), nullptr, nullptr, nullptr, nullptr, false, &*vouched};
    const auto locks = detail::transition::plan_publication_locks(request);
    SeedShape  shape;
    const std::string run_id = pub.run_record.run_id();
    shape.runs.insert(locks.run_ids.begin(), locks.run_ids.end());
    shape.runs.insert(run_id);
    for (const auto& r : locks.run_locks) shape.runs.insert(r.id);
    shape.lineages.insert(locks.lineage_ids.begin(), locks.lineage_ids.end());
    for (const auto& l : locks.lineage_locks) shape.lineages.insert(l.id);
    shape.relation_parents.insert(locks.relation_parent_ids.begin(), locks.relation_parent_ids.end());
    for (const auto& rel : locks.relation_locks) shape.relation_parents.insert(rel.id);
    shape.lineage_locks  = locks.lineage_locks;
    shape.run_locks      = locks.run_locks;
    shape.relation_locks = locks.relation_locks;
    for (const auto& row : locks.relation_rows) {
        shape.relation_parents.insert(row.first);
        shape.relation_rows.insert(row);
    }
    shape.effect_runs                  = pub.effects.empty() ? 0U : 1U;
    shape.needs_active_generation_runs = locks.needs_active_generation_runs;
    shape.needs_source_logical_run     = locks.needs_source_logical_run;
    shape.new_runs.insert(run_id);
    for (const auto& p : locks.relation_parent_ids) shape.new_runs.insert(p);
    if (pub.run_lineage) shape.new_lineages.insert(pub.run_lineage->lineage_id());
    if (pub.fork_source_lineage) shape.new_lineages.insert(pub.fork_source_lineage->lineage_id());
    if (pub.recorded_replay_source_lineage) shape.new_lineages.insert(pub.recorded_replay_source_lineage->lineage_id());
    return shape;
}

SeedShape relation_seed(const std::string& parent, const ProgramChildRecord& child) {
    const auto locks = detail::transition::plan_relation_locks(
        mv3::kOwner, parent, child.child_run_id, child.terminal_generation, {});
    SeedShape shape;
    shape.lineages.insert(program_run_lineage_id(mv3::kOwner, parent));
    shape.runs.insert(parent);
    shape.runs.insert(child.child_run_id);
    shape.relation_parents.insert(parent);
    shape.relation_rows.insert({parent, child.child_run_id});
    if (child.terminal_generation != 0) shape.lineages.insert(program_run_lineage_id(mv3::kOwner, child.child_run_id));
    shape.lineage_locks                = locks.lineage_locks;
    shape.run_locks                    = locks.run_locks;
    shape.relation_locks               = locks.relation_locks;
    shape.needs_active_generation_runs = true;
    shape.new_runs.insert(parent);
    if (!child.child_run_id.empty()) shape.new_runs.insert(child.child_run_id);
    return shape;
}

TEST_F(PostgresV3StoreDbTest, AStoreWriteOfEachKindSendsItsSeedItsIdentityRowsAndItsWriteInAPipelineEach) {
    const auto pc = parent_and_child();
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("seed-first", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);
    PGconn* const store_conn = PostgresStoreTestAccess::connection_handle(store);
    // The identity rows a write inserts (its run or child, its new lineage): one more pipeline.
    const auto absent = [&](const char* table, const std::string& id) {
        const std::string sql = std::string("SELECT count(*) FROM ") + table + " WHERE " +
                                (std::string(table) == "neograph_program_v3_run" ? "run_id" : "lineage_id") + " = $1";
        const auto res = exec_pg_params(conn(), sql, std::array{detail::PgParam::text(id)});
        return std::string(PQgetvalue(res.get(), 0, 0)) == "0" ? 1U : 0U;
    };
    const auto new_entities = [&](const ProgramTransitionPublication& pub) {
        std::uint64_t n = absent("neograph_program_v3_run", pub.run_record.run_id());
        if (pub.run_lineage) n += absent("neograph_program_v3_lineage", pub.run_lineage->lineage_id());
        return n;
    };
    std::uint64_t inserts = 0;
    // The streams a parent's relation segments name as peers that the write does not seed (as a parent's spawn and
    // completion rows name the child's run segment): prefetched by `pb.peer_bundle` in Pipeline 1 when `edge_kind = 2`
    // is present, requiring 0 extra statements in the second batch.
    std::uint64_t peer_reads = 0;
    std::set<std::string> cached_runs{"seed-first"};
    std::set<std::string> cached_lineages;
    std::set<std::string> cached_run_lineages;
    std::set<std::string> cached_active_lineages;
    const auto measure = [&](const std::string& kind, const SeedShape& shape, std::optional<std::uint64_t> expect_rts,
                             const std::function<void()>& write) {
        std::uint64_t       seed_rts       = 0;
        bool                folded_inserts = false;
        const std::uint64_t seed_stmts     = shape.expected_statements(
            conn(), cached_runs, cached_lineages, cached_run_lineages, cached_active_lineages, seed_rts,
            &folded_inserts);
        const auto wire0    = detail::wire_counters_of(store_conn);
        const auto misses0  = PostgresStoreTestAccess::v3_seed_misses(store);
        const auto history0 = PostgresStoreTestAccess::v3_history_reads(store);
        write();
        const auto spent  = detail::wire_counters_of(store_conn) - wire0;
        const auto commit = PostgresStoreTestAccess::v3_last_commit_spent(store);
        EXPECT_EQ(store.late_lock_count(), 0U) << kind << ": late lock issued";
        EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(store), misses0)
            << kind << ": read past its seed: " << PostgresStoreTestAccess::v3_last_seed_miss(store);
        EXPECT_EQ(PostgresStoreTestAccess::v3_history_reads(store), history0) << kind << ": read a history";
        const std::uint64_t second     = inserts + (peer_reads == 0 ? 0U : 1U + peer_reads);
        EXPECT_EQ(spent.statements, seed_stmts + second + commit.statements) << kind;
        const std::uint64_t second_rts =
            (peer_reads == 0 && (folded_inserts || inserts == 0)) ? 0U : 1U;
        const std::uint64_t expected_total_rts = seed_rts + second_rts + 1U;
        EXPECT_EQ(spent.round_trips, expected_total_rts)
            << kind << ": the seed, the identity rows and the write did not match expected round trips";
        if (expect_rts) EXPECT_EQ(spent.round_trips, *expect_rts) << kind;
        for (const auto& r : shape.runs) cached_runs.insert(r);
        for (const auto& r : shape.relation_parents) cached_runs.insert(r);
        for (const auto& l : shape.lineages) {
            cached_lineages.insert(l);
            cached_active_lineages.insert(l);
        }
        if (shape.run_lineages > 0) cached_run_lineages.insert("parent");
        std::cout << "[postgres-v3-seed] " << kind << ": " << spent.statements << " statements ("
                  << seed_stmts << " in the seed, " << inserts << " identity rows, " << commit.statements
                  << " in the write), " << spent.round_trips << " round trips\n";
    };
    inserts = new_entities(pc.parent);
    measure("first publication with a lineage", publication_seed({}, pc.parent), std::nullopt, [&] {
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pc.parent), ProgramTransitionPublishResult::Published);
    });
    cached_run_lineages.insert("parent");
    inserts = new_entities(pc.increment);
    measure("increment", publication_seed(pc.parent.journal_record.id, pc.increment), 2U, [&] {
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, pc.parent.journal_record.id, 1, pc.increment),
                  ProgramTransitionPublishResult::Published);
    });
    // Same-generation lineage increment preserves `lineage_active_runs` in `v3_ordinal_cache`
    // (`src/program/postgres_transition_store.cpp`), so the next child spawn stays on `warm_fast_path` (2 RTs).
    inserts = new_entities(pc.child);
    measure("child first publication with its spawn row", publication_seed({}, pc.child), 2U, [&] {
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pc.child), ProgramTransitionPublishResult::Published);
    });
    inserts = new_entities(pc.child_end);
    measure("child end with its completion row", publication_seed(pc.child.journal_record.id, pc.child_end), std::nullopt, [&] {
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, pc.child.journal_record.id, 1, pc.child_end),
                  ProgramTransitionPublishResult::Published);
    });
    const auto kid = mv3::child_record("seed-kid", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing);
    inserts    = absent("neograph_program_v3_run", kid.child_run_id);
    peer_reads = 0;
    measure("standalone relation write", relation_seed("parent", kid), std::nullopt, [&] {
        EXPECT_EQ(store.insert_child_relation_sync(mv3::kOwner, "parent", 1, kid).status,
                  ProgramChildRelationStatus::Applied);
    });
    SeedShape takeover;
    takeover.runs.insert("parent");
    takeover.run_lineages = 1;
    inserts    = 0;
    peer_reads = 0;
    measure("takeover", takeover, 2U, [&] {
        EXPECT_EQ(store.compare_publish_takeover_sync(mv3::kOwner, "parent", pc.increment.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
    });
}

TEST_F(PostgresV3StoreDbTest, TwoFirstPublicationsOfOneRunRacingDoNotStartAgainWhenTheLockPrecedesTheSnapshot) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
    const auto existing = mv3::first_pub("ordered-existing", mv3::solo_budget(), 10);
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, existing), ProgramTransitionPublishResult::Published);
    {
        const auto inc1 = mv3::next_pub(existing, 20);
        const auto inc2 = mv3::next_pub(existing, 21);
        const auto [a, b] = race_under_the_owner_lock(
            url_, [&] { return first.compare_publish_sync(mv3::kOwner, existing.journal_record.id, 1, inc1); },
            [&] { return second.compare_publish_sync(mv3::kOwner, existing.journal_record.id, 1, inc2); });
        ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
            << mv3::result_name(a) << " / " << mv3::result_name(b);
        EXPECT_EQ((a == ProgramTransitionPublishResult::Published) ? b : a, ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(first) + PostgresStoreTestAccess::v3_write_retries(second), 0U)
            << "a writer that waited for the row lock read a snapshot older than the commit it waited for";
        EXPECT_EQ(PostgresStoreTestAccess::v3_commit_refusals(first) + PostgresStoreTestAccess::v3_commit_refusals(second), 0U);
        EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(first) + PostgresStoreTestAccess::v3_seed_misses(second), 0U);
    }
    const auto one   = mv3::first_pub("ordered-run", mv3::solo_budget(), 10);
    const auto other = mv3::first_pub("ordered-run", mv3::solo_budget(), 11);
    const auto [a, b] = race_under_the_owner_lock(
        url_, [&] { return first.compare_publish_sync(mv3::kOwner, {}, 1, one); },
        [&] { return second.compare_publish_sync(mv3::kOwner, {}, 1, other); });
    ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
        << mv3::result_name(a) << " / " << mv3::result_name(b);
    EXPECT_EQ((a == ProgramTransitionPublishResult::Published) ? b : a, ProgramTransitionPublishResult::Conflict);
    EXPECT_LE(PostgresStoreTestAccess::v3_write_retries(first) + PostgresStoreTestAccess::v3_write_retries(second), 1U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_commit_refusals(first) + PostgresStoreTestAccess::v3_commit_refusals(second), 0U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(first) + PostgresStoreTestAccess::v3_seed_misses(second), 0U)
        << PostgresStoreTestAccess::v3_last_seed_miss(first) << PostgresStoreTestAccess::v3_last_seed_miss(second);
    // The owner scope's lock is free again: a third store writes at once.
    PostgreSQLProgramTransitionStore third(url_, v3_store_options());
    EXPECT_EQ(third.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("ordered-after", mv3::solo_budget(), 12)),
              ProgramTransitionPublishResult::Published);
}

TEST_F(PostgresV3StoreDbTest, AStoreWriteWithoutItsSeedAnswersTheSameFromItsStatements) {
    const auto pc = parent_and_child();
    std::array<std::string, 2> rows;
    std::array<std::uint64_t, 2> misses{};
    for (int seeded = 0; seeded < 2; ++seeded) {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));
        PostgresStoreTestAccess::set_v3_seeding(store, seeded == 1);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pc.parent), ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, pc.parent.journal_record.id, 1, pc.increment),
                  ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pc.child), ProgramTransitionPublishResult::Published);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pc.child), ProgramTransitionPublishResult::AlreadyPresent);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::next_pub(pc.child, 99)),
                  ProgramTransitionPublishResult::Conflict);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, pc.child.journal_record.id, 1, pc.child_end),
                  ProgramTransitionPublishResult::Published);
        rows[seeded]   = logical_layout(postgres_dialect(conn()));
        misses[seeded] = PostgresStoreTestAccess::v3_seed_misses(store);
    }
    EXPECT_EQ(rows[0], rows[1]) << "the writes without their seed stored other rows";
    EXPECT_GT(misses[0], 0U) << "a write without its seed read nothing past it";
    EXPECT_EQ(misses[1], 0U);
}

TEST_F(PostgresV3StoreDbTest, AStoreOfTheV3FormatRefusesTheFaultHooksItCannotHonourAndRunsTheOthers) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto refused = [&](const std::string& hook, const std::function<void(detail::PublicationTestHooks&)>& set) {
        auto hooks = std::make_shared<detail::PublicationTestHooks>();
        set(*hooks);
        store.set_publication_test_hooks(hooks);
        const std::string rows_before = logical_layout(postgres_dialect(conn()));
        try {
            (void)store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("hooked-" + hook, mv3::solo_budget(), 10));
            ADD_FAILURE() << hook << ": a fault hook the binary layout's write does not honour was accepted";
        } catch (const PostgresV3Error& error) {
            EXPECT_EQ(error.reason(), PostgresV3ErrorReason::UnsupportedTestHook) << hook;
        }
        EXPECT_EQ(logical_layout(postgres_dialect(conn())), rows_before) << hook << " wrote rows";
        store.set_publication_test_hooks(nullptr);
    };
    refused("fail_write", [](detail::PublicationTestHooks& h) { h.fail_write = true; });
    refused("fail_commit_send", [](detail::PublicationTestHooks& h) { h.fail_commit_send = true; });
    refused("extra_write_statements", [](detail::PublicationTestHooks& h) { h.extra_write_statements = {"SELECT 1"}; });
    refused("fail_pipeline_leave", [](detail::PublicationTestHooks& h) { h.fail_pipeline_leave = true; });
    // after_reads runs once per write, after the seed and before the validation.
    auto hooks  = std::make_shared<detail::PublicationTestHooks>();
    int  called = 0;
    hooks->after_reads = [&] { ++called; };
    store.set_publication_test_hooks(hooks);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("hooked-reads", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    EXPECT_EQ(called, 1);
    store.set_publication_test_hooks(nullptr);
}

// ---------------------------------------------------------------------------------------------------------------------
// Writers of one owner, one waiting for the other's lock.
// ---------------------------------------------------------------------------------------------------------------------

// Waits (from a connection of its own) until a session of `role` waits for a lock (advisory, relation, or tuple).
void wait_for_lock_waiter(const std::string& url, const std::string& role) {
    PgConnPtr         c        = connect_pg(url.c_str());
    const std::string name     = role_name(role);
    const auto        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;) {
        const auto res = exec_pg_params(
            c.get(),
            "SELECT count(*) FROM pg_locks l JOIN pg_stat_activity a ON a.pid = l.pid "
            "WHERE NOT l.granted AND a.application_name = $1",
            std::array{detail::PgParam::text(name)});
        if (std::stoi(PQgetvalue(res.get(), 0, 0)) >= 1) return;
        if (std::chrono::steady_clock::now() > deadline) {
            ADD_FAILURE() << "no session of " << role << " waited for a lock";
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// Ends the server session `pid` and waits until the server no longer lists it.
void end_backend(const std::string& url, int pid) {
    PgConnPtr         c = connect_pg(url.c_str());
    const std::string pid_text = std::to_string(pid);
    const std::array  params{detail::PgParam::text(pid_text)};
    (void)exec_pg_params(c.get(), "SELECT pg_terminate_backend($1::int4)", params);
    for (;;) {
        const auto res = exec_pg_params(c.get(), "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4", params);
        if (PQntuples(res.get()) == 0) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// `writer` holds its locks in its before_commit hook until `waiter` waits for one, then commits; returns the waiter's
// answer, which is decided after the writer's commit.
template <class Write, class Wait>
auto while_waiting_for_a_commit(const std::string& url, PostgreSQLProgramTransitionStore& writer,
                                const std::string& waiter_role, Write&& write, Wait&& wait) {
    std::promise<void> holding;
    auto               held  = holding.get_future();
    auto               hooks = std::make_shared<detail::PublicationTestHooks>();
    hooks->before_commit     = [&] {
        holding.set_value();
        wait_for_lock_waiter(url, waiter_role);
    };
    writer.set_publication_test_hooks(hooks);
    auto written = std::async(std::launch::async, std::forward<Write>(write));
    held.wait();
    auto answer = wait();
    auto first  = written.get();
    writer.set_publication_test_hooks(nullptr);
    return std::pair{std::move(first), std::move(answer)};
}

TEST_F(PostgresV3StoreDbTest, AParentPublicationExpectingNoChildrenIsNotAdmittedAfterAChildInsertItWaitedFor) {
    PostgreSQLProgramTransitionStore a(role_url(url_, "a"), v3_store_options());
    PostgreSQLProgramTransitionStore b(url_, v3_store_options());
    const auto                       parent = mv3::first_pub("skew-parent", mv3::parent_budget(), 10);
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    auto expecting_none                            = mv3::next_pub(parent, 20);
    expecting_none.child_relations                 = ProgramChildRelationPart{};
    expecting_none.child_relations->expected_epoch = 0;
    const auto [inserted, answer] = while_waiting_for_a_commit(
        url_, b, "a",
        [&] {
            return b.insert_child_relation_sync(
                mv3::kOwner, "skew-parent", 1,
                mv3::child_record("skew-kid", mv3::leaf_grant(), "skew-parent", 1, ProgramChildState::Publishing));
        },
        [&] { return a.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, expecting_none); });
    EXPECT_EQ(inserted.status, ProgramChildRelationStatus::Applied);
    EXPECT_EQ(answer, ProgramTransitionPublishResult::Conflict)
        << "a publication that expects no children was answered " << mv3::result_name(answer)
        << " after a child was inserted while it waited";
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(a), 0U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_commit_refusals(a), 0U) << "the validation did not see the child it waited for";
}

TEST_F(PostgresV3StoreDbTest, AFirstOrNextPublicationThatWaitedForAnOlderFormatWriterConvergesOrSeedsCleanly) {
    PostgreSQLProgramTransitionStore a(role_url(url_, "a"), v3_store_options());
    PostgreSQLProgramTransitionStore older(url_, v2_store_options());
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("mixed-before", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);

    const auto pub = mv3::first_pub("mixed-run", mv3::solo_budget(), 10);
    const auto [older_first, a_first] = while_waiting_for_a_commit(
        url_, older, "a", [&] { return older.compare_publish_sync(mv3::kOwner, {}, 1, pub); },
        [&] { return a.compare_publish_sync(mv3::kOwner, {}, 1, pub); });
    EXPECT_EQ(older_first, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(a_first, ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_FALSE(binary_layout_holds_run(conn(), "mixed-run"));

    const auto pub2 = mv3::first_pub("mixed-run-next", mv3::solo_budget(), 15);
    const auto next2 = mv3::next_pub(pub2, 20);
    const auto [older_second, a_second] = while_waiting_for_a_commit(
        url_, older, "a", [&] { return older.compare_publish_sync(mv3::kOwner, {}, 1, pub2); },
        [&] { return a.compare_publish_sync(mv3::kOwner, pub2.journal_record.id, 1, next2); });
    EXPECT_EQ(older_second, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(a_second, ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(binary_layout_holds_run(conn(), "mixed-run-next"));
    EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "mixed-run-next").v3_from_v2);
}

#ifndef _WIN32
TEST_F(PostgresV3StoreDbTest, ALostCommitAnswerIsPublishedWhenItsOwnTransactionCommittedThoughATakeoverFollowed) {
    PostgreSQLProgramTransitionStore a(url_, v3_store_options());
    PostgreSQLProgramTransitionStore b(url_, v3_store_options());
    PostgreSQLProgramTransitionStore reader(url_, v3_store_options());
    const auto                       start = mv3::first_pub("lost-then-taken", mv3::solo_budget(), 10);
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto next  = mv3::next_pub(start, 20);
    auto       hooks = std::make_shared<detail::PublicationTestHooks>();
    hooks->after_send = [&](int socket) {
        // The COMMIT has committed (the head is the publication), a takeover of another store follows it, and then
        // the answer is lost.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        for (;;) {
            const auto latest = reader.latest_sync(mv3::kOwner, "lost-then-taken");
            if (latest && latest->id == next.journal_record.id) break;
            if (std::chrono::steady_clock::now() > deadline) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_EQ(b.compare_publish_takeover_sync(mv3::kOwner, "lost-then-taken", next.journal_record.id, 1),
                  ProgramTransitionPublishResult::Published);
        (void)::shutdown(socket, SHUT_RDWR);
    };
    a.set_publication_test_hooks(hooks);
    EXPECT_EQ(a.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published)
        << "a publication whose own transaction committed was answered from the state another writer left";
    a.set_publication_test_hooks(nullptr);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(a), "stored");
}
#endif

TEST_F(PostgresV3StoreDbTest, ALostCommitThatDidNotCommitIsNotPublishedWhenAnotherStorePublishedTheSame) {
    PostgreSQLProgramTransitionStore a(url_, v3_store_options());
    PostgreSQLProgramTransitionStore b(url_, v3_store_options());
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("lost-before", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);
    const auto pub   = mv3::first_pub("lost-and-retried", mv3::solo_budget(), 10);
    auto       hooks = std::make_shared<detail::PublicationTestHooks>();
    ProgramTransitionPublishResult other{};
    bool                           ended = false;
    hooks->before_commit = [&] {
        if (ended) return;
        ended = true;
        // The write's session ends before its COMMIT is sent; the same publication is published by another store.
        end_backend(url_, PostgresStoreTestAccess::recorded_session_pid(a));
        other = b.compare_publish_sync(mv3::kOwner, {}, 1, pub);
    };
    a.set_publication_test_hooks(hooks);
    const auto answer = a.compare_publish_sync(mv3::kOwner, {}, 1, pub);
    a.set_publication_test_hooks(nullptr);
    EXPECT_EQ(other, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(answer, ProgramTransitionPublishResult::AlreadyPresent)
        << "two stores were both answered Published for one publication";
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(a), "not stored");
}

// The write's session ends before its COMMIT is sent and another store publishes the same increment: the same bytes
// at the same keys are then stored, by a transaction that is not this write's. The write is not answered Published
// for them (it starts again and is answered AlreadyPresent, or the outcome is unknown).
TEST_F(PostgresV3StoreDbTest, ALostCommitWhoseSameIncrementAnotherStorePublishedIsNotTakenAsItsOwn) {
    PostgreSQLProgramTransitionStore a(url_, v3_store_options());
    PostgreSQLProgramTransitionStore b(url_, v3_store_options());
    const auto                       start = mv3::first_pub("same-increment", mv3::solo_budget(), 10);
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const auto                     next  = mv3::next_pub(start, 20);
    auto                           hooks = std::make_shared<detail::PublicationTestHooks>();
    ProgramTransitionPublishResult other{};
    bool                           ended = false;
    hooks->before_commit_statement = [&] {
        if (ended) return;
        ended = true;
        end_backend(url_, PostgresStoreTestAccess::recorded_session_pid(a));
        other = b.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
    };
    a.set_publication_test_hooks(hooks);
    std::optional<ProgramTransitionPublishResult> answer;
    try {
        answer = a.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
    } catch (const ProgramTransitionOutcomeUnknown&) {
    }
    a.set_publication_test_hooks(nullptr);
    EXPECT_EQ(other, ProgramTransitionPublishResult::Published);
    EXPECT_NE(answer, std::optional<ProgramTransitionPublishResult>(ProgramTransitionPublishResult::Published))
        << "two stores were both answered Published for one increment";
    std::cout << "[postgres-v3-store] same increment from another store: "
              << (answer ? mv3::result_name(*answer) : "outcome unknown") << ", decision "
              << PostgresStoreTestAccess::v3_last_lost_commit_status(a) << "\n";
}

TEST_F(PostgresV3StoreDbTest, ACommitRefusedAgainByTheSameStoredRowsIsRefusedNotTriedForEver) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       start = mv3::first_pub("held-key", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    // A segment after the run's head that its ref does not name: the next segment's key is held.
    const std::string run_id = "held-key";
    (void)exec_pg_params(conn(),
                         "INSERT INTO neograph_program_v3_run_segment(owner_ordinal, run_ordinal, sequence, header, "
                         "body, peers) SELECT s.owner_ordinal, s.run_ordinal, s.sequence + 1, s.header, s.body, s.peers "
                         "FROM neograph_program_v3_run_segment s JOIN neograph_program_v3_run r ON r.ordinal = "
                         "s.run_ordinal AND r.run_id = $1 ORDER BY s.sequence DESC LIMIT 1",
                         std::array{detail::PgParam::text(run_id)});
    try {
        (void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, mv3::next_pub(start, 20));
        ADD_FAILURE() << "a write over a held segment key was answered";
    } catch (const PostgresStageRefused& refused) {
        EXPECT_EQ(refused.verdict().kind, mv3::VerdictKind::SegmentKeyTaken);
    }
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(store), 1U)
        << "the write started again from the state it was refused at";
}

TEST_F(PostgresV3StoreDbTest, ALostCommitThatRepeatsAsNotStoredThrowsInsteadOfLoopingForever) {
    if (!detail::pipeline_mode_supported()) GTEST_SKIP() << "libpq pipeline mode is unavailable";
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       start = mv3::first_pub("repeat-lost-not-stored", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    struct TriggerGuard {
        PGconn* connection = nullptr;
        bool    dropped    = false;
        void    drop() {
            if (dropped || !connection) return;
            dropped = true;
            (void)exec_pg(connection,
                          "DROP TRIGGER IF EXISTS test_v3_repeat_lost_disconnect ON neograph_program_v3_run_segment; "
                          "DROP FUNCTION IF EXISTS test_v3_repeat_lost_disconnect_fn();");
        }
        ~TriggerGuard() {
            try {
                drop();
            } catch (...) {
            }
        }
    } trigger_guard{conn()};

    (void)exec_pg(conn(),
                  "CREATE FUNCTION test_v3_repeat_lost_disconnect_fn() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
                  "PERFORM pg_terminate_backend(pg_backend_pid()); RETURN NEW; END $$; "
                  "CREATE TRIGGER test_v3_repeat_lost_disconnect BEFORE INSERT ON neograph_program_v3_run_segment "
                  "FOR EACH ROW EXECUTE FUNCTION test_v3_repeat_lost_disconnect_fn();");

    const auto next                = mv3::next_pub(start, 20);
    bool       threw_runtime_error = false;
    try {
        (void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
        ADD_FAILURE() << "a persistent server disconnect during pipelined write returned instead of throwing";
    } catch (const ProgramTransitionOutcomeUnknown&) {
        ADD_FAILURE() << "a write proven not stored was reported as outcome unknown";
    } catch (const std::runtime_error&) {
        threw_runtime_error = true;
    }
    EXPECT_TRUE(threw_runtime_error);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(store), 1U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored");

    trigger_guard.drop();
    const auto latest = store.latest_sync(mv3::kOwner, "repeat-lost-not-stored");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, start.journal_record.id);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto after = store.latest_sync(mv3::kOwner, "repeat-lost-not-stored");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->id, next.journal_record.id);
}

TEST_F(PostgresV3StoreDbTest, ADisconnectWithoutAPipelineThatRepeatsThrowsAndLeavesReadsUsable) {
    auto opts         = v3_store_options();
    opts.use_pipeline = false;
    PostgreSQLProgramTransitionStore store(url_, opts);
    const auto                       start = mv3::first_pub("repeat-lost-no-pipeline", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

    struct TriggerGuard {
        PGconn* connection = nullptr;
        bool    dropped    = false;
        void    drop() {
            if (dropped || !connection) return;
            dropped = true;
            (void)exec_pg(
                connection,
                "DROP TRIGGER IF EXISTS test_v3_repeat_lost_nopipe_disconnect ON neograph_program_v3_run_segment; "
                "DROP FUNCTION IF EXISTS test_v3_repeat_lost_nopipe_disconnect_fn();");
        }
        ~TriggerGuard() {
            try {
                drop();
            } catch (...) {
            }
        }
    } trigger_guard{conn()};

    (void)exec_pg(
        conn(),
        "CREATE FUNCTION test_v3_repeat_lost_nopipe_disconnect_fn() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN "
        "PERFORM pg_terminate_backend(pg_backend_pid()); RETURN NEW; END $$; "
        "CREATE TRIGGER test_v3_repeat_lost_nopipe_disconnect BEFORE INSERT ON neograph_program_v3_run_segment "
        "FOR EACH ROW EXECUTE FUNCTION test_v3_repeat_lost_nopipe_disconnect_fn();");

    const auto next                = mv3::next_pub(start, 20);
    bool       threw_runtime_error = false;
    try {
        (void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
        ADD_FAILURE() << "a persistent server disconnect without a pipeline returned instead of throwing";
    } catch (const ProgramTransitionOutcomeUnknown&) {
        ADD_FAILURE() << "a non-pipelined pre-commit disconnect was reported as outcome unknown";
    } catch (const std::invalid_argument&) {
        ADD_FAILURE() << "a non-pipelined pre-commit disconnect was reported as invalid_argument";
    } catch (const std::runtime_error&) {
        threw_runtime_error = true;
    }
    EXPECT_TRUE(threw_runtime_error);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(store), 1U);

    trigger_guard.drop();
    const auto latest = store.latest_sync(mv3::kOwner, "repeat-lost-no-pipeline");
    ASSERT_TRUE(latest.has_value());
    EXPECT_EQ(latest->id, start.journal_record.id);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    const auto after = store.latest_sync(mv3::kOwner, "repeat-lost-no-pipeline");
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->id, next.journal_record.id);
}

TEST_F(PostgresV3StoreDbTest, AChildRowWhoseParentMovedBeforeItsCommitStartsAgainOnTheParentsNewHead) {
    PostgreSQLProgramTransitionStore a(url_, v3_store_options());
    PostgreSQLProgramTransitionStore peer(url_, v3_store_options());
    const auto                       parent = mv3::first_pub("guard-parent", mv3::parent_budget(), 10);
    ASSERT_EQ(a.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    // A peer without the owner scope's lock moves the parent's head between the insert's validation and its commit: the
    // insert read that head (the parent's fence) and does not move it.
    auto peer_hooks             = std::make_shared<detail::PublicationTestHooks>();
    peer_hooks->skip_owner_lock = true;
    peer.set_publication_test_hooks(peer_hooks);
    auto hooks             = std::make_shared<detail::PublicationTestHooks>();
    hooks->skip_owner_lock = true;
    bool moved             = false;
    hooks->before_commit = [&] {
        if (moved) return;
        moved = true;
        EXPECT_EQ(peer.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, mv3::next_pub(parent, 30)),
                  ProgramTransitionPublishResult::Published);
    };
    a.set_publication_test_hooks(hooks);
    EXPECT_EQ(a.insert_child_relation_sync(
                      mv3::kOwner, "guard-parent", 1,
                      mv3::child_record("guard-kid", mv3::leaf_grant(), "guard-parent", 1, ProgramChildState::Publishing))
                  .status,
              ProgramChildRelationStatus::Applied);
    a.set_publication_test_hooks(nullptr);
    EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(a), 1U)
        << "the insert committed over a parent head that moved after it was read";
    std::cout << "[postgres-v3-store] moved read ref: " << PostgresStoreTestAccess::v3_last_retry_cause(a) << "\n";
}

#ifndef _WIN32
// The COMMIT answer is lost while the write's transaction is still at work on the server (its ref update waits for a
// row another session holds): the re-check ends that session and waits for its transaction to end before it reads the
// transaction's status, which is then aborted; the write starts again and publishes.
TEST_F(PostgresV3StoreDbTest, ALostCommitWhoseTransactionWasStillAtWorkIsEndedAndStartedAgain) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       start = mv3::first_pub("lost-at-work", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    PgConnPtr         holder = connect_pg(url_.c_str());
    const std::string run_id = "lost-at-work";
    (void)exec_pg(holder.get(), "BEGIN");
    (void)exec_pg(holder.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");
    const int  old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
    std::atomic<bool> released{false};
    // Releases the row once the write's old session is gone, or after a while if it never goes.
    std::thread releaser([&] {
        PgConnPtr         c        = connect_pg(url_.c_str());
        const std::string pid_text = std::to_string(old_pid);
        const auto        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        bool              lost     = false;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto res = exec_pg_params(c.get(), "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4",
                                            std::array{detail::PgParam::text(pid_text)});
            // the session is lost once the client gave up on it and the server ended it
            if (PQntuples(res.get()) == 0) {
                lost = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        (void)lost;
        (void)exec_pg(holder.get(), "COMMIT");
        released = true;
    });
    auto hooks        = std::make_shared<detail::PublicationTestHooks>();
    bool shut         = false;
    hooks->after_send = [&](int socket) {
        if (shut) return;
        shut = true;
        (void)::shutdown(socket, SHUT_RDWR);
    };
    store.set_publication_test_hooks(hooks);
    const auto answer = store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, mv3::next_pub(start, 20));
    store.set_publication_test_hooks(nullptr);
    releaser.join();
    EXPECT_EQ(answer, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored")
        << "the re-check read the status of a transaction it did not end";
    EXPECT_TRUE(released.load());
}
#endif

#ifndef _WIN32
// The old session is not ended (as when its end has not happened yet): the re-check's lock alone waits until the old
// transaction is over, and its status is then read. Here the old transaction commits once the row it waits for is
// released, which happens when the re-check waits for the lock.
TEST_F(PostgresV3StoreDbTest, ALostCommitIsCheckedOnlyAfterItsOldTransactionReleasedTheOwnersLock) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "store"), v3_store_options());
    const auto                       start = mv3::first_pub("lost-waited", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    PgConnPtr         holder = connect_pg(url_.c_str());
    const std::string run_id = "lost-waited";
    (void)exec_pg(holder.get(), "BEGIN");
    (void)exec_pg(holder.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");
    // Releases the row once the re-check waits for the locked ref (the old transaction still holds it).
    std::thread releaser([&] {
        wait_for_lock_waiter(url_, "store");
        (void)exec_pg(holder.get(), "COMMIT");
    });
    auto hooks                    = std::make_shared<detail::PublicationTestHooks>();
    hooks->recheck_skip_terminate = true;
    bool shut                     = false;
    hooks->after_send             = [&](int socket) {
        if (shut) return;
        shut = true;
        (void)::shutdown(socket, SHUT_RDWR);
    };
    store.set_publication_test_hooks(hooks);
    const auto next   = mv3::next_pub(start, 20);
    const auto answer = store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
    store.set_publication_test_hooks(nullptr);
    releaser.join();
    EXPECT_EQ(answer, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "stored")
        << "the status was read before the old transaction ended";
    EXPECT_EQ(store.latest_sync(mv3::kOwner, run_id)->id, next.journal_record.id);
}
#endif
// ---------------------------------------------------------------------------------------------------------------------
// The session-level hold, the server a lost COMMIT is checked on, and the store without a pipeline.
// ---------------------------------------------------------------------------------------------------------------------

// Whether another session takes the owner scope's lock at once, and releases it.
bool owner_lock_is_free(const std::string& url) {
    PgConnPtr         c = connect_pg(url.c_str());
    const std::string owner(mv3::kOwner);
    const auto        res = exec_pg_params(c.get(), "SELECT pg_try_advisory_lock(hashtextextended($1, 0))",
                                           std::array{detail::PgParam::text(owner)});
    const bool        got = std::string(PQgetvalue(res.get(), 0, 0)) == "t";
    if (got) (void)exec_pg_params(c.get(), "SELECT pg_advisory_unlock(hashtextextended($1, 0))",
                                  std::array{detail::PgParam::text(owner)});
    return got;
}

// The pid of a session of `role` whose typed wait columns are `type`/`event`; 0 when none.
int session_waiting(PGconn* c, const std::string& role, const std::string& type, const std::string& event) {
    const std::string name = role_name(role);
    const auto        res  = exec_pg_params(
        c, "SELECT pid FROM pg_stat_activity WHERE application_name = $1 AND wait_event_type = $2 AND wait_event = $3",
        std::array{detail::PgParam::text(name), detail::PgParam::text(type), detail::PgParam::text(event)});
    return PQntuples(res.get()) == 0 ? 0 : std::stoi(PQgetvalue(res.get(), 0, 0));
}

TEST_F(PostgresV3StoreDbTest, AFirstBatchThatFailsAfterTheSessionHoldReleasesTheHold) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "failing"), v3_store_options());
    auto                             hooks = std::make_shared<detail::PublicationTestHooks>();
    hooks->first_batch_after_session_hold = {"SELECT 1 / 0"};
    store.set_publication_test_hooks(hooks);
    EXPECT_ANY_THROW((void)store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("held", mv3::solo_budget(), 10)));
    store.set_publication_test_hooks(nullptr);
    EXPECT_EQ(owner_lock_sessions(conn(), {"failing"}, true), 0) << "the store's session still holds the owner scope's lock";
    EXPECT_TRUE(owner_lock_is_free(url_)) << "another session could not take the owner scope's lock";
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("held", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
}

TEST_F(PostgresV3StoreDbTest, AFirstBatchWhoseSessionIsLostAfterTheSessionHoldLeavesNoHold) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "lost"), v3_store_options());
    auto                             hooks = std::make_shared<detail::PublicationTestHooks>();
    hooks->first_batch_after_session_hold = {"SELECT pg_sleep(60)"};
    store.set_publication_test_hooks(hooks);
    std::atomic<bool> done{false};
    auto call = std::async(std::launch::async, [&] {
        try {
            (void)store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("lost-hold", mv3::solo_budget(), 10));
        } catch (const std::exception&) {
        }
        done = true;
    });
    // Each session the write opens holds the owner scope's lock and sleeps: it is ended while it holds it.
    PgConnPtr  watcher  = connect_pg(url_.c_str());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    int        ended    = 0;
    while (!done && std::chrono::steady_clock::now() < deadline) {
        if (const int pid = session_waiting(watcher.get(), "lost", "Timeout", "PgSleep")) {
            EXPECT_EQ(owner_lock_sessions(watcher.get(), {"lost"}, true), 1) << "the sleeping session held no hold";
            end_backend(url_, pid);
            ++ended;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    call.get();
    store.set_publication_test_hooks(nullptr);
    EXPECT_GE(ended, 1);
    EXPECT_EQ(owner_lock_sessions(conn(), {"lost"}, true), 0);
    EXPECT_TRUE(owner_lock_is_free(url_));
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("lost-hold", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
}

#ifndef _WIN32
// The status of the old transaction says "committed" while the stored head is the one the write started from: what
// is stored decides, so the write is started again and its answer agrees with the stored head.
TEST_F(PostgresV3StoreDbTest, ALostCommitIsDecidedByTheStoredHeadsNotByTheTransactionsStatus) {
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    const auto                       start = mv3::first_pub("status-not-proof", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    auto hooks                        = std::make_shared<detail::PublicationTestHooks>();
    hooks->recheck_transaction_status = "committed";
    bool ended                        = false;
    hooks->before_commit_statement    = [&] {
        if (ended) return;
        ended = true;
        end_backend(url_, PostgresStoreTestAccess::recorded_session_pid(store));
    };
    store.set_publication_test_hooks(hooks);
    const auto next   = mv3::next_pub(start, 20);
    const auto answer = store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next);
    store.set_publication_test_hooks(nullptr);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored");
    EXPECT_EQ(answer, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.latest_sync(mv3::kOwner, "status-not-proof")->id, next.journal_record.id)
        << "the write was answered Published while the stored head is the one it started from";
}

// The old session is seen waiting for a synchronous standby: it is not ended, and the owner scope's lock is waited for
// within the session's lock_timeout. Here the old transaction cannot end (its ref update waits for a row another
// session holds), so the bound passes and the outcome is unknown; the old session is still there afterwards.
TEST_F(PostgresV3StoreDbTest, ALostCommitWaitingForASynchronousStandbyIsNotEndedAndIsUnknownAfterTheBound) {
    PgConnPtr probe = connect_pg(url_.c_str());
    {
        const auto settings = exec_pg(
            probe.get(),
            "SELECT current_setting('synchronous_standby_names'), "
            "(SELECT rolsuper FROM pg_roles WHERE rolname = current_user), "
            "(SELECT string_agg(proname || '=' || coalesce(proacl::text, 'default'), ' ') FROM pg_proc "
            "WHERE proname IN ('pg_control_system', 'pg_control_checkpoint', 'pg_postmaster_start_time', "
            "'pg_xact_status', 'pg_current_xact_id')), current_setting('server_version_num')");
        std::cout << "[postgres-v3-store] server: synchronous_standby_names='" << PQgetvalue(settings.get(), 0, 0)
                  << "', superuser=" << PQgetvalue(settings.get(), 0, 1) << ", acl " << PQgetvalue(settings.get(), 0, 2)
                  << ", version " << PQgetvalue(settings.get(), 0, 3) << "\n";
    }
    PostgreSQLProgramTransitionStore store(role_url(url_, "syncrep") + " connect_timeout=1", v3_store_options());
    const auto start = mv3::first_pub("sync-wait", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    PgConnPtr         holder = connect_pg(url_.c_str());
    const std::string run_id = "sync-wait";
    (void)exec_pg(holder.get(), "BEGIN");
    (void)exec_pg(holder.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");
    const int old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
    auto      hooks   = std::make_shared<detail::PublicationTestHooks>();
    hooks->recheck_old_session_waits_for_sync_replication = true;
    // The writing session itself waits without a bound, so that it outlasts the check's bound.
    hooks->first_batch_after_session_hold = {"SET lock_timeout = 0"};
    bool shut                                             = false;
    hooks->after_send                                     = [&](int socket) {
        if (shut) return;
        shut = true;
        (void)::shutdown(socket, SHUT_RDWR);
    };
    store.set_publication_test_hooks(hooks);
    EXPECT_THROW((void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, mv3::next_pub(start, 20)),
                 ProgramTransitionOutcomeUnknown);
    store.set_publication_test_hooks(nullptr);
    const std::string pid_text = std::to_string(old_pid);
    const auto still = exec_pg_params(conn(), "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4",
                                      std::array{detail::PgParam::text(pid_text)});
    EXPECT_EQ(PQntuples(still.get()), 1) << "the session waiting for its standby was ended";
    (void)exec_pg(holder.get(), "COMMIT");
    end_backend(url_, old_pid);
}

// The check reads the status while the old transaction is still at work (the test hooks skip its end and its lock):
// "in progress" is not an answer, and the write is not started again over it.
TEST_F(PostgresV3StoreDbTest, ALostCommitWhoseTransactionIsStillInProgressIsAnUnknownOutcome) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "inprogress"), v3_store_options());
    const auto                       start = mv3::first_pub("in-progress", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    PgConnPtr         holder = connect_pg(url_.c_str());
    const std::string run_id = "in-progress";
    (void)exec_pg(holder.get(), "BEGIN");
    (void)exec_pg(holder.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");
    const int         old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
    std::atomic<bool> returned{false};
    // The row is released when the call returned, or when a new session of the store waits for the owner scope's lock.
    std::thread releaser([&] {
        PgConnPtr  watcher  = connect_pg(url_.c_str());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!returned && owner_lock_sessions(watcher.get(), {"inprogress"}, false) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        (void)exec_pg(holder.get(), "COMMIT");
    });
    auto hooks                    = std::make_shared<detail::PublicationTestHooks>();
    hooks->recheck_skip_terminate = true;
    hooks->recheck_skip_lock      = true;
    bool shut                     = false;
    hooks->after_send             = [&](int socket) {
        if (shut) return;
        shut = true;
        (void)::shutdown(socket, SHUT_RDWR);
    };
    store.set_publication_test_hooks(hooks);
    bool unknown = false;
    try {
        (void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, mv3::next_pub(start, 20));
    } catch (const ProgramTransitionOutcomeUnknown&) {
        unknown = true;
    }
    returned = true;
    store.set_publication_test_hooks(nullptr);
    releaser.join();
    EXPECT_TRUE(unknown) << "a transaction still in progress was taken as an answer";
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "in progress");
    end_backend(url_, old_pid);
}
#endif

PostgreSQLProgramTransitionStore::Options without_pipeline() {
    auto options         = v3_store_options();
    options.use_pipeline = false;
    return options;
}

TEST_F(PostgresV3StoreDbTest, AStoreWithoutAPipelineWritesOnANewSessionAfterItsSessionWasLostWhileIdle) {
    PostgreSQLProgramTransitionStore store(url_, without_pipeline());
    const auto                       start = mv3::first_pub("no-pipeline", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    const int old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
    end_backend(url_, old_pid);
    const auto next = mv3::next_pub(start, 20);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    EXPECT_NE(PostgresStoreTestAccess::recorded_session_pid(store), old_pid);
    EXPECT_EQ(store.latest_sync(mv3::kOwner, "no-pipeline")->id, next.journal_record.id);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, next.journal_record.id, 1, mv3::next_pub(next, 30)),
              ProgramTransitionPublishResult::Published);
}

TEST_F(PostgresV3StoreDbTest, AStoreWithoutAPipelineWhoseSessionEndsBeforeItsCommitStartsAgainAndPublishes) {
    PostgreSQLProgramTransitionStore store(url_, without_pipeline());
    const auto                       start = mv3::first_pub("no-pipeline-lost", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    // The session ends after the rows were sent and before the COMMIT is.
    auto hooks                     = std::make_shared<detail::PublicationTestHooks>();
    bool ended                     = false;
    hooks->before_commit_statement = [&] {
        if (ended) return;
        ended = true;
        end_backend(url_, PostgresStoreTestAccess::recorded_session_pid(store));
    };
    store.set_publication_test_hooks(hooks);
    const auto next = mv3::next_pub(start, 20);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, next),
              ProgramTransitionPublishResult::Published);
    store.set_publication_test_hooks(nullptr);
    EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored");
    EXPECT_EQ(store.latest_sync(mv3::kOwner, "no-pipeline-lost")->id, next.journal_record.id);
}

TEST_F(PostgresV3StoreDbTest, TwoStoresWithoutAPipelineRacingDoNotStartAgainWhenTheLockPrecedesTheSnapshot) {
    PostgreSQLProgramTransitionStore first(role_url(url_, "first"), without_pipeline());
    PostgreSQLProgramTransitionStore second(role_url(url_, "second"), without_pipeline());
    const auto existing = mv3::first_pub("np-before", mv3::solo_budget(), 10);
    ASSERT_EQ(first.compare_publish_sync(mv3::kOwner, {}, 1, existing), ProgramTransitionPublishResult::Published);
    {
        const auto inc1 = mv3::next_pub(existing, 20);
        const auto inc2 = mv3::next_pub(existing, 21);
        const auto [a, b] = race_under_the_owner_lock(
            url_, [&] { return first.compare_publish_sync(mv3::kOwner, existing.journal_record.id, 1, inc1); },
            [&] { return second.compare_publish_sync(mv3::kOwner, existing.journal_record.id, 1, inc2); });
        ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
            << mv3::result_name(a) << " / " << mv3::result_name(b);
        EXPECT_EQ(PostgresStoreTestAccess::v3_write_retries(first) + PostgresStoreTestAccess::v3_write_retries(second), 0U);
        EXPECT_EQ(PostgresStoreTestAccess::v3_commit_refusals(first) + PostgresStoreTestAccess::v3_commit_refusals(second), 0U);
        EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(first) + PostgresStoreTestAccess::v3_seed_misses(second), 0U);
    }
    const auto one    = mv3::first_pub("np-run", mv3::solo_budget(), 10);
    const auto other  = mv3::first_pub("np-run", mv3::solo_budget(), 11);
    const auto [a, b] = race_under_the_owner_lock(
        url_, [&] { return first.compare_publish_sync(mv3::kOwner, {}, 1, one); },
        [&] { return second.compare_publish_sync(mv3::kOwner, {}, 1, other); });
    ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
        << mv3::result_name(a) << " / " << mv3::result_name(b);
    EXPECT_LE(PostgresStoreTestAccess::v3_write_retries(first) + PostgresStoreTestAccess::v3_write_retries(second), 1U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_commit_refusals(first) + PostgresStoreTestAccess::v3_commit_refusals(second), 0U);
    EXPECT_EQ(PostgresStoreTestAccess::v3_seed_misses(first) + PostgresStoreTestAccess::v3_seed_misses(second), 0U);
}

#ifndef _WIN32
// The check waits for the lock of the owner scope only within the store's bound (here the connection string's
// connect_timeout): another session holds that lock across the check, and the outcome is unknown when the bound passes.
TEST_F(PostgresV3StoreDbTest, ALostCommitCheckWaitsForTheOwnerScopesLockOnlyWithinTheStoresBound) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "bounded") + " connect_timeout=1", v3_store_options());
    const auto                       start = mv3::first_pub("bounded-check", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);
    PgConnPtr         holder = connect_pg(role_url(url_, "holder").c_str());
    const std::string owner(mv3::kOwner);
    std::future<void> held;
    auto              hooks = std::make_shared<detail::PublicationTestHooks>();
    bool              shut  = false;
    hooks->after_send       = [&](int socket) {
        if (shut) return;
        shut = true;
        // A session-level hold queued behind the write's transaction: it is granted once that transaction ends, and
        // kept while the check waits.
        held = std::async(std::launch::async, [&] {
            (void)exec_pg_params(holder.get(), "SELECT pg_advisory_lock(hashtextextended($1, 0))",
                                 std::array{detail::PgParam::text(owner)});
        });
        // Queued behind the write's transaction, or granted once it ended: either way the holder keeps the lock.
        PgConnPtr  watcher  = connect_pg(url_.c_str());
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (owner_lock_sessions(watcher.get(), {"holder"}, false) + owner_lock_sessions(watcher.get(), {"holder"}, true) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        (void)::shutdown(socket, SHUT_RDWR);
    };
    store.set_publication_test_hooks(hooks);
    const auto started = std::chrono::steady_clock::now();
    EXPECT_THROW((void)store.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, mv3::next_pub(start, 20)),
                 ProgramTransitionOutcomeUnknown);
    const auto waited = std::chrono::steady_clock::now() - started;
    store.set_publication_test_hooks(nullptr);
    held.get();
    EXPECT_EQ(owner_lock_sessions(conn(), {"holder"}, true), 1) << "the holder did not hold the lock across the check";
    (void)exec_pg_params(holder.get(), "SELECT pg_advisory_unlock(hashtextextended($1, 0))",
                         std::array{detail::PgParam::text(owner)});
    std::cout << "[postgres-v3-store] bounded check answered after "
              << std::chrono::duration_cast<std::chrono::milliseconds>(waited).count() << " ms\n";
}

// The old session is seen waiting for a synchronous standby: on either layout the check does not end it.
TEST_F(PostgresV3StoreDbTest, ALostCommitWhoseOldSessionWaitsForAStandbyIsNotEndedOnEitherLayout) {
    for (const bool binary : {true, false}) {
        SCOPED_TRACE(binary ? "binary layout" : "older layout");
        reset_all_program_tables(conn());
        std::unique_ptr<PostgreSQLProgramTransitionStore> store =
            binary ? std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options())
                   : std::make_unique<PostgreSQLProgramTransitionStore>(url_, v2_store_options());
        const auto pub   = mv3::first_pub(binary ? "standby-binary" : "standby-older", mv3::solo_budget(), 10);
        auto       hooks = std::make_shared<detail::PublicationTestHooks>();
        hooks->recheck_old_session_waits_for_sync_replication = true;
        bool shut                                             = false;
        hooks->after_send                                     = [&](int socket) {
            if (shut) return;
            shut = true;
            (void)::shutdown(socket, SHUT_RDWR);
        };
        store->set_publication_test_hooks(hooks);
        EXPECT_EQ(store->compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        store->set_publication_test_hooks(nullptr);
        EXPECT_FALSE(PostgresStoreTestAccess::recheck_ended_old_session(*store))
            << "the check ended a session it saw waiting for its standby";
    }
}

TEST_F(PostgresV3StoreDbTest, GenerationLoadAboveSignedInt64RangeReturnsAbsentOnEitherLayout) {
    const std::uint64_t above = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) + 1ULL;
    const std::uint64_t umax  = std::numeric_limits<std::uint64_t>::max();
    for (const bool binary : {true, false}) {
        SCOPED_TRACE(binary ? "binary layout" : "older layout");
        reset_all_program_tables(conn());
        std::unique_ptr<PostgreSQLProgramTransitionStore> store =
            binary ? std::make_unique<PostgreSQLProgramTransitionStore>(url_, v3_store_options())
                   : std::make_unique<PostgreSQLProgramTransitionStore>(url_, v2_store_options());
        auto pub = mv3::first_pub(binary ? "gen-binary" : "gen-older", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(pub);
        ASSERT_EQ(store->compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        const std::string lineage_id = pub.run_lineage->lineage_id();
        EXPECT_TRUE(store->load_generation_sync(mv3::kOwner, lineage_id, 1).has_value());
        EXPECT_TRUE(store->load_generation_initial_publication_sync(mv3::kOwner, lineage_id, 1).has_value());
        for (const std::uint64_t big : {above, umax}) {
            EXPECT_EQ(store->load_generation_sync(mv3::kOwner, lineage_id, big), std::nullopt);
            EXPECT_EQ(store->load_generation_initial_publication_sync(mv3::kOwner, lineage_id, big), std::nullopt);
        }
        if (binary) {
            const PgConnPtr            c = connect_pg(url_.c_str());
            PostgresV3Codec            codec(c.get());
            const PostgresLayoutSource layout(c.get(), codec.layout_serial(), true);
            const auto                 owner   = layout.find_owner(mv3::kOwner);
            const auto                 lineage = owner ? layout.find_lineage(*owner, lineage_id) : std::nullopt;
            ASSERT_TRUE(owner.has_value() && lineage.has_value());
            PostgresReadRequest req;
            for (const std::uint64_t big : {above, umax}) req.generations.push_back({lineage_id, big});
            PostgresSeededLayout seed(layout, mv3::kOwner);
            seed.read_snapshot(c.get(), codec, req, PostgresReadForm::Closed, {}, true);
            for (const std::uint64_t big : {above, umax}) {
                EXPECT_EQ(seed.generation(*owner, *lineage, big), std::nullopt);
            }
            EXPECT_EQ(seed.misses(), 0U);
        }
    }
}

TEST_F(PostgresV3StoreDbTest, StoreMethodCountersTrackPostgresStoreOperations) {
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    detail::StoreMethodCountScope    scope;
    const auto                       pub = mv3::first_pub("pg-counters", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub),
              ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store.load_sync(mv3::kOwner, "pg-counters").has_value());
    EXPECT_TRUE(store.latest_sync(mv3::kOwner, "pg-counters").has_value());
    store.verify_stored_history_sync(mv3::kOwner, "pg-counters");
    (void)store.load_effective_runtime_state_sync(mv3::kOwner, "pg-counters");

    const auto counts = scope.elapsed();
    EXPECT_EQ(counts.compare_publish, 1U);
    EXPECT_GE(counts.load, 2U);  // direct load_sync + inside load_effective_runtime_state_sync
    EXPECT_EQ(counts.latest, 1U);
    EXPECT_EQ(counts.verify_stored_history, 1U);
    EXPECT_EQ(counts.load_effective_runtime_state, 1U);
}
#endif

TEST_F(PostgresV3StoreDbTest, WriteFormat2RefusesV3StreamsWithZeroExtraRttsEvenWhenOpenedBeforeV3) {
    // 1. Open write_format=2 stores BEFORE v3 tables exist and measure warm write wire cost.
    PostgreSQLProgramTransitionStore::Options seq_opts;
    seq_opts.write_format        = schema::kV2WriteFormat;
    seq_opts.batched_publication = false;

    PostgreSQLProgramTransitionStore::Options batch_opts;
    batch_opts.write_format        = schema::kV2WriteFormat;
    batch_opts.batched_publication = true;

    PostgreSQLProgramTransitionStore older_before_v3(url_, seq_opts);
    PostgreSQLProgramTransitionStore older_before_v3_batch(url_, batch_opts);
    EXPECT_FALSE(PostgresStoreTestAccess::has_v3_bootstrap(older_before_v3));
    EXPECT_FALSE(PostgresStoreTestAccess::has_v3_bootstrap(older_before_v3_batch));

    const auto measure_publish_wire = [&](PostgreSQLProgramTransitionStore& store,
                                          const ProgramTransitionPublication& pub) {
        PGconn* const sc = PostgresStoreTestAccess::connection_handle(store);
        const auto    w0 = detail::wire_counters_of(sc);
        const auto    s0 = store.statements_sent();
        const auto    p0 = store.pipeline_syncs_sent();
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        return std::tuple{detail::wire_counters_of(sc) - w0, store.statements_sent() - s0,
                          store.pipeline_syncs_sent() - p0};
    };

    ASSERT_EQ(older_before_v3.compare_publish_sync(mv3::kOwner, {}, 1,
                                                   mv3::first_pub("v2-warm-before-seq", mv3::solo_budget(), 10)),
              ProgramTransitionPublishResult::Published);
    const auto [before_seq_wire, before_seq_stmts, before_seq_syncs] =
        measure_publish_wire(older_before_v3, mv3::first_pub("v2-wire-before-seq", mv3::solo_budget(), 11));

    ASSERT_EQ(older_before_v3_batch.compare_publish_sync(
                  mv3::kOwner, {}, 1, mv3::first_pub("v2-warm-before-batch", mv3::solo_budget(), 12)),
              ProgramTransitionPublishResult::Published);
    const auto [before_batch_wire, before_batch_stmts, before_batch_syncs] =
        measure_publish_wire(older_before_v3_batch, mv3::first_pub("v2-wire-before-batch", mv3::solo_budget(), 13));

    // 2. Initialize v3 tables (installing neograph_guard_02_v2_v3_stream) and publish v3 runs & child relation.
    PostgreSQLProgramTransitionStore v3_store(url_, v3_store_options());
    {
        auto v3_parent = mv3::first_pub("v3-parent", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(v3_parent);
        ASSERT_EQ(v3_store.compare_publish_sync(mv3::kOwner, {}, 1, v3_parent),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            v3_store.insert_child_relation_sync(
                        mv3::kOwner, "v3-parent", 1,
                        mv3::child_record("v3-child", mv3::leaf_grant(), "v3-parent", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);
        const auto v3_child_pub = mv3::with_run_data(
            mv3::first_pub("v3-child", mv3::leaf_grant(), 10), [](ProgramRunRecordData& data) {
                auto inv          = data.invocation;
                inv.parent_run_id = "v3-parent";
                data.invocation   = std::move(inv);
                data.child_depth  = 1;
            });
        ASSERT_EQ(v3_store.compare_publish_sync(mv3::kOwner, {}, 1, v3_child_pub),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v3_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v3-solo", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    }
    const std::string stream_trig(schema::kV2V3StreamGuardTriggerName);
    EXPECT_EQ(std::string(PQgetvalue(
                  exec_pg_params(conn(),
                                 "SELECT COUNT(*)::text FROM pg_catalog.pg_trigger t "
                                 "JOIN pg_catalog.pg_class c ON c.oid = t.tgrelid "
                                 "JOIN pg_catalog.pg_namespace n ON n.oid = c.relnamespace "
                                 "WHERE n.nspname = current_schema() AND NOT t.tgisinternal AND t.tgname = $1::text",
                                 std::array{detail::PgParam::text(stream_trig)})
                      .get(),
                  0, 0)),
              "4");

    // 3. Re-open write_format=2 stores after v3 tables exist; verify zero extra RTTs / statements for valid v2 writes.
    PostgreSQLProgramTransitionStore older_after_seq(url_, seq_opts);
    PostgreSQLProgramTransitionStore older_after_batch(url_, batch_opts);
    ASSERT_EQ(older_after_seq.compare_publish_sync(mv3::kOwner, {}, 1,
                                                   mv3::first_pub("v2-warm-after-seq", mv3::solo_budget(), 14)),
              ProgramTransitionPublishResult::Published);
    const auto [after_seq_wire, after_seq_stmts, after_seq_syncs] =
        measure_publish_wire(older_after_seq, mv3::first_pub("v2-wire-after-seq", mv3::solo_budget(), 15));
    EXPECT_EQ(after_seq_wire.statements, before_seq_wire.statements);
    EXPECT_EQ(after_seq_wire.round_trips, before_seq_wire.round_trips);
    EXPECT_EQ(after_seq_stmts, before_seq_stmts);
    EXPECT_EQ(after_seq_syncs, before_seq_syncs);

    ASSERT_EQ(older_after_batch.compare_publish_sync(mv3::kOwner, {}, 1,
                                                     mv3::first_pub("v2-warm-after-batch", mv3::solo_budget(), 16)),
              ProgramTransitionPublishResult::Published);
    const auto [after_batch_wire, after_batch_stmts, after_batch_syncs] =
        measure_publish_wire(older_after_batch, mv3::first_pub("v2-wire-after-batch", mv3::solo_budget(), 17));
    EXPECT_EQ(after_batch_wire.statements, before_batch_wire.statements);
    EXPECT_EQ(after_batch_wire.round_trips, before_batch_wire.round_trips);
    EXPECT_EQ(after_batch_stmts, before_batch_stmts);
    EXPECT_EQ(after_batch_syncs, before_batch_syncs);

    // The already-open write_format=2 store opened before v3 also pays zero extra statements/RTTs and sees the trigger.
    const auto [pre_after_wire, pre_after_stmts, pre_after_syncs] =
        measure_publish_wire(older_before_v3, mv3::first_pub("v2-wire-preopen-after-v3", mv3::solo_budget(), 18));
    EXPECT_EQ(pre_after_wire.statements, before_seq_wire.statements);
    EXPECT_EQ(pre_after_wire.round_trips, before_seq_wire.round_trips);
    EXPECT_EQ(pre_after_stmts, before_seq_stmts);
    EXPECT_EQ(pre_after_syncs, before_seq_syncs);

    ASSERT_EQ(
        older_after_seq.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v2-parent", mv3::parent_budget(), 19)),
        ProgramTransitionPublishResult::Published);
    ASSERT_EQ(older_after_seq.compare_publish_sync(mv3::kOwner, {}, 1,
                                                   mv3::first_pub("v2-rel-target", mv3::parent_budget(), 20)),
              ProgramTransitionPublishResult::Published);

    // Seed single-stream v3 lineage and relation refs for covering the remaining two guarded v2 tables.
    const auto scalar = [](const detail::PipelineResult& r) { return std::string(PQgetvalue(r.get(), 0, 0)); };
    const std::string owner_lval(mv3::kOwner);
    const std::string owner_ord =
        scalar(exec_pg_params(conn(), schema::kSelectOwnerOrdinalByScopeSql,
                              std::array{detail::PgParam::text(owner_lval)}));
    {
        const std::string v3_lin_id = program_run_lineage_id(mv3::kOwner, "v2-fresh-v3-lin");
        const std::string lin_ord =
            scalar(exec_pg_params(conn(), schema::kInsertLineageSql,
                                  std::array{detail::PgParam::text(owner_ord), detail::PgParam::text(v3_lin_id)}));
        (void)exec_pg(conn(), "INSERT INTO " + pg_table("lineage_segment") +
                                  "(owner_ordinal, lineage_ordinal, sequence, header, body) VALUES(" + owner_ord +
                                  ", " + lin_ord + ", 1, E'\\\\x01'::bytea, E''::bytea)");
        (void)exec_pg(conn(), "INSERT INTO " + pg_table("lineage_ref") +
                                  "(owner_ordinal, lineage_ordinal, sequence, head_id, from_v2) VALUES(" + owner_ord +
                                  ", " + lin_ord + ", 1, 'sha256:v3-lin-only', 0)");

        const std::string rel_target("v2-rel-target");
        const std::string rel_run_ord =
            scalar(exec_pg_params(conn(), schema::kInsertRunSql,
                                  std::array{detail::PgParam::text(owner_ord),
                                             detail::PgParam::text(rel_target), detail::PgParam::null()}));
        (void)exec_pg(conn(), "INSERT INTO " + pg_table("relation_segment") +
                                  "(owner_ordinal, parent_run_ordinal, sequence, header, body) VALUES(" + owner_ord +
                                  ", " + rel_run_ord + ", 1, E'\\\\x01'::bytea, E''::bytea)");
        (void)exec_pg(conn(), "INSERT INTO " + pg_table("relation_ref") +
                                  "(owner_ordinal, parent_run_ordinal, sequence, head_id, from_v2) VALUES(" + owner_ord +
                                  ", " + rel_run_ord + ", 1, 'sha256:v3-rel-only', 0)");
    }

    const auto expect_v3_under_v2 = [&](std::string_view label, auto&& fn) {
        const std::string rows_before = logical_layout(postgres_dialect(conn()));
        try {
            (void)fn();
            ADD_FAILURE() << label << ": expected PostgresV3Error(V3StreamUnderWriteFormat2), succeeded";
        } catch (const PostgresV3Error& error) {
            EXPECT_EQ(error.reason(), PostgresV3ErrorReason::V3StreamUnderWriteFormat2) << label << ": " << error.what();
        }
        EXPECT_EQ(logical_layout(postgres_dialect(conn())), rows_before) << label;
    };

    int recover_idx = 0;
    for (const auto& [label, store_ptr] :
         {std::pair{"pre-v3 seq", &older_before_v3}, std::pair{"pre-v3 batch", &older_before_v3_batch},
          std::pair{"post-v3 seq", &older_after_seq}, std::pair{"post-v3 batch", &older_after_batch}}) {
        expect_v3_under_v2(std::string(label) + " v3-solo", [&] {
            return store_ptr->compare_publish_sync(mv3::kOwner, {}, 1,
                                                   mv3::first_pub("v3-solo", mv3::solo_budget(), 30));
        });
        expect_v3_under_v2(std::string(label) + " v3-parent", [&] {
            return store_ptr->compare_publish_sync(mv3::kOwner, {}, 1,
                                                   mv3::first_pub("v3-parent", mv3::parent_budget(), 31));
        });
        const std::string ok_id = "v2-after-refusal-" + std::to_string(++recover_idx);
        EXPECT_EQ(
            store_ptr->compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub(ok_id, mv3::solo_budget(), 32)),
            ProgramTransitionPublishResult::Published)
            << label;
    }

    for (const auto& [label, store_ptr] :
         {std::pair{"seq", &older_after_seq}, std::pair{"batch", &older_after_batch}}) {
        auto lin_pub = mv3::first_pub("v2-fresh-v3-lin", mv3::solo_budget(), 40);
        mv3::attach_initial_lineage(lin_pub);
        expect_v3_under_v2(std::string(label) + " v3-only lineage head", [&] {
            return store_ptr->compare_publish_sync(mv3::kOwner, {}, 1, lin_pub);
        });
    }

    expect_v3_under_v2("v2 parent inserting relation targeting v3 child", [&] {
        return older_after_seq.insert_child_relation_sync(
            mv3::kOwner, "v2-parent", 1,
            mv3::child_record("v3-child", mv3::leaf_grant(), "v2-parent", 1, ProgramChildState::Publishing));
    });
    expect_v3_under_v2("v2 parent with v3 relation_ref inserting child relation", [&] {
        return older_after_seq.insert_child_relation_sync(
            mv3::kOwner, "v2-rel-target", 1,
            mv3::child_record("v2-ok-kid", mv3::leaf_grant(), "v2-rel-target", 1, ProgramChildState::Publishing));
    });

    // 4. Trigger priority: writer-generation guard (01 -> P0001) fires before v2/v3 stream guard (02 -> P0002).
    EXPECT_LT(std::string_view(schema::kV2WriteGuardTriggerName),
              std::string_view(schema::kV2V3StreamGuardTriggerName));
    {
        PgConnPtr         raw = connect_pg(url_.c_str());
        const std::string owner_str(mv3::kOwner);
        const char*       params[1] = {owner_str.c_str()};
        const std::unique_ptr<PGresult, decltype(&PQclear)> res(
            PQexecParams(raw.get(),
                         "INSERT INTO neograph_program_transition_run_heads_v2("
                         "owner_scope, run_id, run_record_bytes, journal_record_bytes, last_publication_bytes) "
                         "VALUES($1::text, 'v3-solo', '\\x01'::bytea, '\\x01'::bytea, '\\x01'::bytea)",
                         1, nullptr, params, nullptr, nullptr, 0),
            &PQclear);
        ASSERT_NE(res.get(), nullptr);
        EXPECT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR);
        const char* code = PQresultErrorField(res.get(), PG_DIAG_SQLSTATE);
        EXPECT_EQ(std::string_view(code ? code : ""), "P0001") << PQresultErrorMessage(res.get());
    }
}

TEST_F(PostgresV3StoreDbTest, DmlOnlyRoleInMixedV2AndV3SchemaOpensWithoutDdlAndRefusesV3Streams) {
    PgConnPtr  admin = connect_pg(url_.c_str());
    const auto priv = exec_pg(
        admin.get(),
        "SELECT (rolcreaterole OR rolsuper)::text FROM pg_catalog.pg_roles WHERE rolname = current_user");
    const std::string_view priv_val(PQgetvalue(priv.get(), 0, 0),
                                    static_cast<std::size_t>(PQgetlength(priv.get(), 0, 0)));
    if (priv_val != "t" && priv_val != "true") {
        GTEST_SKIP() << "the connecting PostgreSQL user has neither CREATEROLE nor superuser";
    }

    auto sanitize_ident = [](std::string raw) {
        for (char& ch : raw) {
            if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_')) ch = '_';
        }
        return raw;
    };
    const std::string suffix     = sanitize_ident(role_name("dml"));
    const std::string dml_role   = "ng_v2v3_role_" + suffix.substr(0, std::min<std::size_t>(suffix.size(), 40));
    const std::string dml_schema = "ng_v2v3_schema_" + suffix.substr(0, std::min<std::size_t>(suffix.size(), 40));
    auto quote_ident = [&](const std::string& id) {
        char*       q   = PQescapeIdentifier(admin.get(), id.c_str(), id.size());
        std::string out = q ? q : id;
        if (q) PQfreemem(q);
        return out;
    };
    const std::string role_sql   = quote_ident(dml_role);
    const std::string schema_sql = quote_ident(dml_schema);

    struct Cleanup {
        PGconn*     conn = nullptr;
        std::string schema_sql;
        std::string role_sql;
        ~Cleanup() {
            if (!conn || PQstatus(conn) != CONNECTION_OK) return;
            PQclear(PQexec(conn, ("DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;").c_str()));
            PQclear(PQexec(conn, ("DROP ROLE IF EXISTS " + role_sql + ";").c_str()));
        }
    } cleanup{admin.get(), schema_sql, role_sql};

    (void)exec_pg(admin.get(), "DROP SCHEMA IF EXISTS " + schema_sql + " CASCADE;");
    (void)exec_pg(admin.get(), "DROP ROLE IF EXISTS " + role_sql + ";");
    (void)exec_pg(admin.get(), "CREATE SCHEMA " + schema_sql + ";");

    const std::string admin_schema_url = role_url(url_, "admin", "-c search_path=" + dml_schema);
    {
        PostgreSQLProgramTransitionStore v3_seed(admin_schema_url, v3_store_options());
        ASSERT_EQ(v3_seed.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v3-solo", mv3::solo_budget(), 10)),
                  ProgramTransitionPublishResult::Published);
    }

    (void)exec_pg(admin.get(), "CREATE ROLE " + role_sql + " NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE;");
    (void)exec_pg(admin.get(), "GRANT " + role_sql + " TO CURRENT_USER;");
    (void)exec_pg(admin.get(), "GRANT USAGE ON SCHEMA " + schema_sql + " TO " + role_sql + ";");
    (void)exec_pg(admin.get(),
                  "GRANT SELECT, INSERT, UPDATE, DELETE ON ALL TABLES IN SCHEMA " + schema_sql + " TO " + role_sql +
                      ";");
    (void)exec_pg(admin.get(), "GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA " + schema_sql + " TO " + role_sql + ";");

    const std::string dml_url =
        role_url(url_, "dml", "-c search_path=" + dml_schema + " -c role=" + dml_role);
    PostgreSQLProgramTransitionStore dml_store(dml_url, v2_store_options());
    ASSERT_EQ(
        dml_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v2-dml-ok", mv3::solo_budget(), 20)),
        ProgramTransitionPublishResult::Published);

    try {
        (void)dml_store.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("v3-solo", mv3::solo_budget(), 21));
        FAIL() << "Expected PostgresV3Error(V3StreamUnderWriteFormat2) for DML-only role";
    } catch (const PostgresV3Error& error) {
        EXPECT_EQ(error.reason(), PostgresV3ErrorReason::V3StreamUnderWriteFormat2) << error.what();
    }
    EXPECT_TRUE(dml_store.load_sync(mv3::kOwner, "v2-dml-ok").has_value());
}

namespace {

RunBudget large_parent_budget_pg() { return {100000, 10000, 10000, 100, 1000, 1000, 20, 10, 20}; }

ProgramTransitionPublication interrupted_effect_with_id_pg(const ProgramTransitionPublication& prev,
                                                           std::string                         effect_id,
                                                           std::int64_t                        time) {
    const auto& prev_run = prev.run_record;
    const auto  kept     = prev_run.remaining_budget();
    ProgramPendingEffectData pd;
    pd.operation_id         = "root";
    pd.call_id              = "call-" + effect_id;
    pd.effect_id            = std::move(effect_id);
    pd.payload              = json{{"effect", 1}};
    pd.effect_mode          = EffectMode::Brokered;
    pd.idempotency          = ProgramEffectIdempotency::Idempotent;
    pd.core_node            = "effect-node";
    pd.core_interrupt_value = json{{"call", pd.call_id}};
    pd.state                = ProgramPendingState::Awaiting;
    const ProgramPendingEffect pending(std::move(pd));
    const auto                 cp = mv3::checkpoint_of(prev_run.run_id());
    auto                       journal = ProgramJournalRecord::create(
        {prev.journal_record.id, prev_run.run_id(), prev_run.program_version_id(), prev_run.bundle_id(),
         prev.journal_record.sequence + 1, {"root", ContinuationState::Interrupted, prev_run.continuation().attempt, prev_run.continuation().fence},
         kept, {}, cp, time});
    ProgramResultData result_data;
    result_data.status             = ProgramTerminalStatus::Interrupted;
    result_data.run_id             = prev_run.run_id();
    result_data.program_version_id = prev_run.program_version_id();
    result_data.bundle_id          = prev_run.bundle_id();
    result_data.attempt            = prev_run.continuation().attempt;
    result_data.output             = json::object();
    result_data.remaining_budget   = kept;
    result_data.checkpoint         = cp;
    result_data.interrupt          = ProgramInterrupt{
        pending.core_node(), pending.core_interrupt_value(), std::nullopt, pending};

    auto data             = mv3::copy_run_record_data(prev_run);
    data.continuation     = journal.continuation;
    data.exact_checkpoint = cp;
    data.pending_effect   = pending;
    data.terminal_result  = ProgramResult::create(std::move(result_data));
    data.journal_head     = journal.id;
    data.event_sequence   = prev_run.event_sequence() + 1;
    data.effect_sequence  = prev_run.effect_sequence() + 1;
    data.updated_at_ms    = time;
    return {ProgramRunRecord::create(std::move(data)),
            std::move(journal),
            {mv3::make_event(prev_run.run_id(), data.event_sequence, ProgramEventKind::Terminal,
                             ProgramTerminalEvent{ProgramTerminalStatus::Interrupted}, time,
                             prev_run.continuation().attempt)},
            {ProgramEffectOutboxEntry(data.effect_sequence, pending)}};
}

ProgramTransitionPublication resume_after_effect_pg(const ProgramTransitionPublication& interrupted, std::int64_t time) {
    const auto&               prev = interrupted.run_record;
    const ProgramContinuation cont{"root", ContinuationState::Running, prev.continuation().attempt + 1,
                                   prev.continuation().fence};
    auto                      journal = ProgramJournalRecord::create(
        {interrupted.journal_record.id, prev.run_id(), prev.program_version_id(), prev.bundle_id(),
         interrupted.journal_record.sequence + 1, cont, prev.remaining_budget(), {}, prev.exact_checkpoint(), time});
    auto data            = mv3::copy_run_record_data(prev);
    data.continuation    = journal.continuation;
    data.pending_effect  = std::nullopt;
    data.terminal_result = std::nullopt;
    data.journal_head    = journal.id;
    data.updated_at_ms   = time;
    return {ProgramRunRecord::create(std::move(data)), std::move(journal), {}, {}};
}

ProgramContextPublication make_pg_context_pub(const std::string&         run_id,
                                              std::uint64_t              sequence,
                                              std::optional<std::string> predecessor_id = std::nullopt) {
    neograph::ContextArtifactData ad;
    ad.kind          = neograph::ContextArtifactKind::RequiredSkill;
    ad.producer_id   = "skill-loader";
    ad.source_digest = mv3::digest('1');
    ad.media_type    = "text/markdown";
    ad.placement     = neograph::ContextPlacement::BeforeHistory;
    ad.priority      = 100;
    ad.required      = true;
    ad.content       = neograph::json{{"skill", "review"}, {"text", "check"}};
    const auto art   = neograph::ContextArtifact::create(std::move(ad));

    neograph::ContextEpochData ed;
    ed.run_id               = run_id;
    ed.sequence             = sequence;
    ed.predecessor_id       = std::move(predecessor_id);
    ed.feed_id              = "feed-main";
    ed.raw_from_sequence    = 1;
    ed.raw_through_sequence = sequence;
    ed.raw_window_digest    = mv3::digest('5');
    ed.artifact_ids         = {art.id()};
    const auto epoch        = neograph::ContextEpoch::create(std::move(ed));

    neograph::ContextAssemblyReceiptData rd;
    rd.context_epoch_id            = epoch.id();
    rd.normalized_request_digest   = mv3::digest('a');
    rd.message_window_digest       = mv3::digest('b');
    rd.artifact_ids                = epoch.artifact_ids();
    rd.required_skill_artifact_ids = {art.id()};
    rd.raw_from_sequence           = epoch.raw_from_sequence();
    rd.raw_through_sequence        = epoch.raw_through_sequence();
    rd.estimated_input_tokens      = 1500;
    rd.mandatory_input_tokens      = 120;
    const auto receipt             = neograph::ContextAssemblyReceipt::create(std::move(rd), epoch, {art});
    return ProgramContextPublication{epoch, {art}, receipt};
}

HookOutboxEntry make_pg_hook_entry(std::string_view owner_scope, std::string_view run_id) {
    const auto event = neograph::RuntimeEvent::create(
        {{}, 1, neograph::HookPhase::BeforeTerminalPublication, "program_terminal",
         std::string(owner_scope), std::string(run_id), json{{"step", 1}}});
    const auto invocation = neograph::HookInvocation::create(
        {{}, mv3::digest('f'), event.id(), "audit", neograph::HookPhase::BeforeTerminalPublication,
         neograph::HookDelivery::BlockingMandatory, neograph::HookFailureMode::FailClosed,
         neograph::HookIdempotency::NonIdempotent, neograph::ToolEffectClass::ExternalWrite, {}, {}, json::object()});
    neograph::InMemoryHookJournal journal;
    return journal.enqueue(invocation, event, 2,
                           std::chrono::system_clock::time_point(std::chrono::milliseconds(1000000)));
}

ProgramJavaScriptCommandJournalEntry make_pg_checkpoint_entry(std::uint64_t sequence, bool completed,
                                                              const json& handoff) {
    std::optional<json> result;
    if (completed) {
        result = json{{"status", "completed"},
                      {"output", handoff},
                      {"failure", nullptr},
                      {"execution_trace", json::array()},
                      {"usage",
                       json{{"wall_time_ms", 0},
                            {"model_tokens", 0},
                            {"monetary_microunits", 0},
                            {"program_operations", 0},
                            {"core_steps", 0},
                            {"peak_concurrency", 0}}}};
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        sequence, mv3::digest('2'), 1, JavaScriptCommand::checkpoint("replacement:checkpoint", handoff), mv3::digest('8'),
        std::move(result), std::nullopt, std::nullopt});
}

ProgramChildRecord make_pg_cancelled_child(const std::string& child_id, const RunBudget& grant,
                                           const std::string& parent_id, std::uint32_t depth) {
    auto rec            = mv3::child_record(child_id, grant, parent_id, depth, ProgramChildState::Cancelled);
    rec.terminal_result = record_v3_cases::relation_child_result(child_id, ProgramTerminalStatus::Cancelled);
    return rec;
}

template <std::size_t N>
void exec_pg_v2_guarded(PGconn* conn, std::string_view sql, const std::array<detail::PgParam, N>& params) {
    const std::string setting(schema::kWriterGenerationSetting);
    const std::string gen = std::to_string(schema::kWriterGeneration);
    exec_pg(conn, "BEGIN");
    try {
        (void)exec_pg_params(conn, "SELECT pg_catalog.set_config($1::text, $2::text, true)",
                             std::array{detail::PgParam::text(setting), detail::PgParam::text(gen)});
        (void)exec_pg_params(conn, sql, params);
        exec_pg(conn, "COMMIT");
    } catch (...) {
        (void)PQexec(conn, "ROLLBACK");
        throw;
    }
}

void exec_pg_insert_v2_capsule(PGconn* conn, const GraphMigrationCapsule& capsule) {
    const std::string owner = capsule.owner_scope();
    const std::string run   = capsule.source_run_id();
    const std::string head  = capsule.source_lineage_head_id();
    const std::string cid   = capsule.id();
    const std::string bytes = capsule.serialize_canonical();
    exec_pg_v2_guarded(
        conn,
        "INSERT INTO neograph_program_graph_migration_capsules_v1"
        "(owner_scope, source_run_id, source_lineage_head_id, capsule_id, capsule_bytes) "
        "VALUES($1::text, $2::text, $3::text, $4::text, $5::text)",
        std::array{detail::PgParam::text(owner), detail::PgParam::text(run), detail::PgParam::text(head),
                   detail::PgParam::text(cid), detail::PgParam::text(bytes)});
}

}  // namespace

TEST_F(PostgresV3StoreDbTest, LazySeedingFullSeamReadAndSpliceParityAcrossReopen) {
    auto main1 = mv3::with_run_data(mv3::first_pub("pg-mix-main", large_parent_budget_pg(), 10),
                                    [](ProgramRunRecordData& d) { d.recorded_binding_set_fingerprint = mv3::digest('4'); });
    mv3::attach_initial_lineage(main1);
    const auto main_lease1 = mv3::lease_for(main1, mv3::digest('6'));

    const auto ctx1 = make_pg_context_pub("pg-mix-main", 1);
    auto       hd   = make_pg_hook_entry(mv3::kOwner, "pg-mix-main").data();
    hd.state        = HookExecutionState::Pending;
    const auto hook1_p = HookOutboxEntry::create(hd);
    hd.state           = HookExecutionState::Dispatched;
    hd.attempt_count   = 1;
    hd.fencing_token   = 1;
    hd.lease_expires_at = hd.deadline;
    const auto hook1_d  = HookOutboxEntry::create(hd);
    hd.state            = HookExecutionState::Succeeded;
    hd.lease_expires_at = {};
    hd.receipt          = HookExecutionReceipt::create(
        {hd.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
    const auto hook1_s = HookOutboxEntry::create(hd);

    auto main2                = interrupted_effect_with_id_pg(main1, "eff-v2-1", 20);
    main2.commands            = {mv3::command_for("pg-mix-main", 1)};
    main2.context_publication = ctx1;
    main2.hook_outbox_entries = {hook1_p};
    mv3::attach_same_generation_lineage(main2, *main1.run_lineage);

    const auto kid_v2_closed =
        mv3::child_record("pg-kid-v2-closed", mv3::leaf_grant(), "pg-mix-main", 1, ProgramChildState::Dispatched);
    const auto kid_v2_open =
        mv3::child_record("pg-kid-v2-open", mv3::leaf_grant(), "pg-mix-main", 1, ProgramChildState::Dispatched);

    auto fork_src1 = mv3::first_pub("pg-mix-fork-src", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(fork_src1);
    auto fork_src2 = mv3::interrupted_effect_pub(fork_src1, 15);
    mv3::attach_same_generation_lineage(fork_src2, *fork_src1.run_lineage);
    auto fork_child1 = mv3::first_pub("pg-mix-fork-child", mv3::solo_budget(), 30);
    {
        auto       data    = mv3::copy_run_record_data(fork_child1.run_record);
        const auto pending = mv3::pending_effect();
        const auto applied = pending.submit(pending.call_id(), pending.effect_id(), json{{"result", "recorded"}}, 30);
        ASSERT_EQ(applied.disposition, ProgramPendingDisposition::Applied);
        data.pending_effect                 = applied.value;
        data.fork_source_run_id             = "pg-mix-fork-src";
        data.fork_source_program_version_id = mv3::digest('1');
        data.fork_source_checkpoint_id      = "checkpoint-1";
        data.fork_receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                         std::string(mv3::kOwner), "pg-mix-fork-src", mv3::digest('1'), "checkpoint-1",
                                         mv3::digest('1'), ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding(std::string("effect-call"), json{{"result", "recorded"}});
        fork_child1.run_record     = ProgramRunRecord::create(std::move(data));
        fork_child1.migration_plan = MigrationPlan::create(
            MigrationPlanData{mv3::digest('1'), mv3::digest('1'), std::string(mv3::kOwner),
                              MigrationCompatibility::ForkCompatible, {}, {}, {}});
        mv3::attach_initial_lineage(fork_child1);
        RunBudget        rem       = fork_src2.run_lineage->remaining_budget();
        const RunBudget& allocated = fork_child1.journal_record.remaining_budget;
        rem.wall_time_ms -= allocated.wall_time_ms;
        rem.model_tokens -= allocated.model_tokens;
        rem.monetary_microunits -= allocated.monetary_microunits;
        rem.max_program_operations -= allocated.max_program_operations;
        rem.max_core_steps -= allocated.max_core_steps;
        rem.max_dynamic_compiles -= allocated.max_dynamic_compiles;
        rem.max_child_depth -= allocated.max_child_depth;
        rem.max_total_children -= allocated.max_total_children;
        const auto& src_lin             = *fork_src2.run_lineage;
        fork_child1.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            src_lin.owner_scope(), src_lin.lineage_id(), src_lin.root_run_id(), src_lin.active_generation(),
            src_lin.active_generation_id(), src_lin.active_run_record_id(), src_lin.active_journal_head(), rem,
            src_lin.inflight_reservation(), src_lin.id(), src_lin.created_at_ms(),
            fork_child1.run_record.updated_at_ms(), src_lin.committed_descendant_budget()});
    }

    const json handoff{{"step", 1}};
    auto       gen1_p1 = mv3::first_pub("pg-mix-gen-1", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(gen1_p1);
    auto gen1_p2     = mv3::next_pub(gen1_p1, 20);
    gen1_p2.commands = {make_pg_checkpoint_entry(1, false, handoff)};
    mv3::attach_same_generation_lineage(gen1_p2, *gen1_p1.run_lineage);
    const auto ckpt_done = make_pg_checkpoint_entry(2, true, handoff);
    auto       gen1_p3   = mv3::next_pub(gen1_p2, 25);
    gen1_p3.commands     = {ckpt_done};
    mv3::attach_same_generation_lineage(gen1_p3, *gen1_p2.run_lineage);

    const RegistrySnapshot  synth_registry = RegistrySnapshotBuilder{}.build();
    AdmissionProfileBuilder synth_adm_builder;
    synth_adm_builder.id("adm-pg-mix-synth")
        .semantic_version("1.0.0")
        .registry(synth_registry)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(1)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    const AdmissionProfile synth_adm = std::move(synth_adm_builder).build();
    PolicySnapshotBuilder  synth_pol_builder;
    synth_pol_builder.id("pol-pg-mix-synth")
        .semantic_version("1.0.0")
        .owner_scope(std::string(mv3::kOwner))
        .admission_profile(synth_adm)
        .budget_ceiling(BudgetLimits{100000, 1000, 1000, 4, 100, 100, 4, 3, 8});
    const PolicySnapshot synth_pol = std::move(synth_pol_builder).build();
    const ProgramVersion synth_version(
        ProgramVersionData(mv3::digest('b'), synth_adm, synth_pol, {}, std::string(mv3::kOwner),
                           CoreMaterializationReceipt{
                               "compiler:test", synth_registry.fingerprint(), {CorePlanIdentity{"main", mv3::digest('4')}}}));
    const auto synth_js = ProgramSource::from_javascript("child.js", "export function* main() {}");
    const auto synth_j1 = ProgramJournalRecord::create(
        {{}, "pg-mix-synth", synth_version.id(), synth_version.bundle_id(), 1,
         {"root", ContinuationState::Running, 1}, large_parent_budget_pg(), {}, std::nullopt, 12});
    auto synth_seed = mv3::with_run_data(mv3::first_pub("pg-mix-synth", large_parent_budget_pg(), 12),
                                         [&](ProgramRunRecordData& d) {
                                             d.program_version_id            = synth_version.id();
                                             d.bundle_id                     = synth_version.bundle_id();
                                             d.invocation.program_version_id = synth_version.id();
                                             d.journal_head                  = synth_j1.id;
                                         });
    synth_seed.journal_record = synth_j1;
    {
        ProgramEvent synth_ev1;
        synth_ev1.sequence           = 1;
        synth_ev1.timestamp_ms       = 12;
        synth_ev1.run_id             = "pg-mix-synth";
        synth_ev1.program_version_id = synth_version.id();
        synth_ev1.bundle_id          = synth_version.bundle_id();
        synth_ev1.operation_id       = "root";
        synth_ev1.core_generation_id = mv3::digest('4');
        synth_ev1.core_run_id        = program_root_core_thread_id("pg-mix-synth", mv3::digest('4'));
        synth_ev1.trace_id           = "trace-pg-mix-synth";
        synth_ev1.kind               = ProgramEventKind::Started;
        synth_ev1.payload            = ProgramStartedEvent{large_parent_budget_pg()};
        synth_ev1.attempt            = 1;
        synth_seed.events            = {ProgramEvent::create(std::move(synth_ev1))};
    }
    mv3::attach_initial_lineage(synth_seed);

    const auto& capsule  = record_v3_cases::graph_migration_capsule();
    auto        cap_seed = mv3::with_run_data(mv3::first_pub(capsule.source_run_id(), mv3::solo_budget(), 10),
                                              [&](ProgramRunRecordData& d) {
                                                  d.owner_scope            = capsule.owner_scope();
                                                  d.invocation.owner_scope = capsule.owner_scope();
                                              });
    mv3::attach_initial_lineage(cap_seed);

    const auto rel_then_run1 = mv3::first_pub("pg-rel-then-run", mv3::parent_budget(), 10);

    {
        PostgreSQLProgramTransitionStore v2_store(url_, v2_store_options());
        ASSERT_EQ(v2_store.compare_publish_execution_sync(mv3::kOwner, {}, 1, main1, std::nullopt, main_lease1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(mv3::kOwner, "pg-mix-main", 1, kid_v2_closed).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.update_child_relation_sync(
                      mv3::kOwner, "pg-mix-main", 1, std::nullopt,
                      make_pg_cancelled_child("pg-kid-v2-closed", mv3::leaf_grant(), "pg-mix-main", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.insert_child_relation_sync(mv3::kOwner, "pg-mix-main", 1, kid_v2_open).status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v2_store.compare_publish_execution_sync(mv3::kOwner, main1.journal_record.id, 1, main2, main_lease1,
                                                          std::nullopt),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, fork_src1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, fork_src1.journal_record.id, 1, fork_src2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, fork_child1),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, gen1_p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, gen1_p1.journal_record.id, 1, gen1_p2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, gen1_p2.journal_record.id, 1, gen1_p3),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, synth_seed),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(capsule.owner_scope(), {}, 1, cap_seed),
                  ProgramTransitionPublishResult::Published);
        exec_pg_insert_v2_capsule(conn(), capsule);

        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, rel_then_run1),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            v2_store.insert_child_relation_sync(
                mv3::kOwner, "pg-rel-then-run", 1,
                mv3::child_record("pg-rel-kid-v2", mv3::leaf_grant(), "pg-rel-then-run", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);
    }

    const auto  ctx2 = make_pg_context_pub("pg-mix-main", 2, ctx1.epoch.id());
    std::string expected_synth_id;
    std::string gen2_lineage_id;
    std::string gen2_run_id;
    std::string main5_head;

    {
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());

        // Seed pg-mix-main without a new command first so load_command_publication_head_sync falls back to v2 seq 1.
        auto main3 = mv3::with_run_data(resume_after_effect_pg(main2, 30),
                                        [](ProgramRunRecordData& d) { d.event_sequence = 3; });
        main3.events = {mv3::make_event("pg-mix-main", 3, ProgramEventKind::Started,
                                        ProgramStartedEvent{large_parent_budget_pg()}, 30,
                                        main3.run_record.continuation().attempt)};
        mv3::attach_same_generation_lineage(main3, *main2.run_lineage);
        const auto main_lease2 = mv3::lease_for(main3, mv3::digest('6'));
        ASSERT_EQ(store.compare_publish_execution_sync(mv3::kOwner, main2.journal_record.id, 1, main3, std::nullopt,
                                                       main_lease2),
                  ProgramTransitionPublishResult::Published);
        const auto v2_cmd_head = store.load_command_publication_head_sync(mv3::kOwner, "pg-mix-main");
        ASSERT_TRUE(v2_cmd_head.has_value());
        EXPECT_EQ(v2_cmd_head->journal_record.id, main3.journal_record.id);
        ASSERT_TRUE(v2_cmd_head->latest_command.has_value());
        EXPECT_EQ(v2_cmd_head->latest_command->sequence(), 1U);

        // Next v3 pub adds command 2, effect 2, context 2, hook Dispatched, releasing lease.
        auto main4                = interrupted_effect_with_id_pg(main3, "eff-v3-2", 35);
        main4.commands            = {mv3::await_for(2)};
        main4.context_publication = ctx2;
        main4.hook_outbox_entries = {hook1_d};
        mv3::attach_same_generation_lineage(main4, *main3.run_lineage);
        ASSERT_EQ(store.compare_publish_execution_sync(mv3::kOwner, main3.journal_record.id, 1, main4, main_lease2,
                                                       std::nullopt),
                  ProgramTransitionPublishResult::Published);
        const auto v3_cmd_head = store.load_command_publication_head_sync(mv3::kOwner, "pg-mix-main");
        ASSERT_TRUE(v3_cmd_head.has_value());
        ASSERT_TRUE(v3_cmd_head->latest_command.has_value());
        EXPECT_EQ(v3_cmd_head->latest_command->sequence(), 2U);

        // Next v3 pub resumes Running and closes hook to Succeeded without adding events.
        auto main5                = resume_after_effect_pg(main4, 40);
        main5.hook_outbox_entries = {hook1_s};
        mv3::attach_same_generation_lineage(main5, *main4.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, main4.journal_record.id, 1, main5),
                  ProgramTransitionPublishResult::Published);
        main5_head = main5.journal_record.id;

        // Child synthesis record across seam.
        RunBudget after_budget = large_parent_budget_pg();
        after_budget.max_dynamic_compiles -= 1;
        const auto synth_j2 = ProgramJournalRecord::create(
            {synth_seed.journal_record.id, "pg-mix-synth", synth_version.id(), synth_version.bundle_id(), 2,
             {"root", ContinuationState::Running, 1}, after_budget, {}, std::nullopt, 22});
        auto synth2_data             = mv3::copy_run_record_data(synth_seed.run_record);
        synth2_data.remaining_budget = after_budget;
        synth2_data.journal_head     = synth_j2.id;
        synth2_data.updated_at_ms    = 22;
        ProgramTransitionPublication synth2{ProgramRunRecord::create(std::move(synth2_data)), synth_j2, {}, {}};
        mv3::attach_same_generation_lineage(synth2, *synth_seed.run_lineage);
        const auto proposal = ProgramSynthesisProposal::create(
            {std::string(mv3::kOwner), synth_seed.run_lineage->lineage_id(), "pg-mix-synth", std::nullopt, synth_js, {},
             {}, mv3::child_grant(), 22});
        const auto grant = ProgramChildSynthesisGrant::create(
            {std::string(mv3::kOwner), "pg-mix-synth", synth_version.id(), synth_version.policy_snapshot().fingerprint(),
             synth_seed.run_lineage->lineage_id(), synth_seed.run_lineage->id(), mv3::digest('a'),
             program_synthesis_source_identity(synth_js), mv3::digest('b'), mv3::digest('c'), {}, {},
             mv3::child_grant(), ExecutionGuarantee::Strict});
        const auto reservation = ProgramSynthesisReservation::create(
            {proposal.id(), synth_seed.run_lineage->lineage_id(), synth_seed.run_lineage->id(), synth2.run_lineage->id(),
             large_parent_budget_pg(), after_budget});
        const auto synth_rec = ProgramChildSynthesisRecord::create(
            {proposal, grant,
             {synth_version, synth_seed.run_record, *synth_seed.run_lineage, *synth_seed.run_generation, RunBudget{}},
             reservation, "child_0", 1, "", ProgramChildSynthesisState::Reserved, json::object(), ""});
        expected_synth_id              = synth_rec.id();
        synth2.child_synthesis_records = {synth_rec};
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, synth_seed.journal_record.id, 1, synth2),
                  ProgramTransitionPublishResult::Published);

        // Seed capsule-run and fork child.
        auto cap2 = mv3::next_pub(cap_seed, 25);
        mv3::attach_same_generation_lineage(cap2, *cap_seed.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(capsule.owner_scope(), cap_seed.journal_record.id, 1, cap2),
                  ProgramTransitionPublishResult::Published);

        auto fork_child2 = mv3::next_pub(fork_child1, 35);
        mv3::attach_same_generation_lineage(fork_child2, *fork_child1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, fork_child1.journal_record.id, 1, fork_child2),
                  ProgramTransitionPublishResult::Published);

        // Seed pg-mix-main relation set across seam: insert new child and close v2 open child.
        ASSERT_EQ(
            store.insert_child_relation_sync(
                     mv3::kOwner, "pg-mix-main", 1,
                     mv3::child_record("pg-kid-v3", mv3::leaf_grant(), "pg-mix-main", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);
        ASSERT_EQ(store.update_child_relation_sync(
                      mv3::kOwner, "pg-mix-main", 1, std::nullopt,
                      make_pg_cancelled_child("pg-kid-v2-open", mv3::leaf_grant(), "pg-mix-main", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);

        // Leave pg-mix-gen-1 run in v2 while successor pg-mix-gen-2 lazily seeds the shared lineage to gen 2.
        const auto gen2_budget =
            program_replacement_remaining_budget(gen1_p3.run_record, *gen1_p3.run_lineage, 30);
        auto gen2_pub = mv3::with_run_data(mv3::first_pub("pg-mix-gen-2", gen2_budget, 30),
                                           [&](ProgramRunRecordData& d) {
                                               d.invocation.input =
                                                   json{{"handoff", handoff}, {"previous_run_id", "pg-mix-gen-1"}};
                                           });
        {
            const auto& prev_lin = *gen1_p3.run_lineage;
            const auto& prev_gen = *gen1_p1.run_generation;
            const auto& src_run  = gen1_p3.run_record;
            const auto& tgt_run  = gen2_pub.run_record;
            const auto  next_gen = prev_lin.active_generation() + 1;
            ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
                src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(), prev_lin.id(),
                src_run.run_id(), src_run.id(), src_run.journal_head(), src_run.program_version_id(),
                src_run.bundle_id(), ckpt_done.coordinate_id(), ckpt_done.id(),
                program_replacement_handoff_identity(handoff), next_gen, tgt_run.run_id(),
                tgt_run.program_version_id(), tgt_run.bundle_id(),
                program_replacement_input_identity(tgt_run.invocation().input),
                tgt_run.invocation().canonical_identity(), tgt_run.binding_fingerprint(), tgt_run.id(),
                gen2_pub.journal_record.id});
            auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
                tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(),
                tgt_run.program_version_id(), tgt_run.bundle_id(), tgt_run.id(), gen2_pub.journal_record.id,
                prev_gen.id(), tgt_run.created_at_ms(), tgt_run.child_depth(), std::move(rep)});
            gen2_pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
                prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
                generation.id(), tgt_run.id(), gen2_pub.journal_record.id, gen2_pub.journal_record.remaining_budget,
                gen2_pub.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
                tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
            gen2_pub.run_generation = std::move(generation);
        }
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, gen2_pub), ProgramTransitionPublishResult::Published);
        gen2_lineage_id = gen2_pub.run_lineage->id();
        gen2_run_id     = gen2_pub.run_record.id();

        // Seed relation_ref first on pg-rel-then-run, then lazily seed its run_ref via publication.
        ASSERT_EQ(store.insert_child_relation_sync(
                      mv3::kOwner, "pg-rel-then-run", 1,
                      mv3::child_record("pg-rel-kid-v3", mv3::leaf_grant(), "pg-rel-then-run", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_TRUE(relation_stream_presence(conn(), mv3::kOwner, "pg-rel-then-run").v3_from_v2);
        ASSERT_FALSE(binary_layout_holds_run(conn(), "pg-rel-then-run"));
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, rel_then_run1.journal_record.id, 1,
                                             mv3::next_pub(rel_then_run1, 20)),
                  ProgramTransitionPublishResult::Published);
        ASSERT_TRUE(binary_layout_holds_run(conn(), "pg-rel-then-run"));
        ASSERT_TRUE(run_stream_presence(conn(), mv3::kOwner, "pg-rel-then-run").v3_from_v2);
    }

    // Reopen fresh v3 store and verify full seam read/splice parity.
    PostgreSQLProgramTransitionStore reopened(url_, v3_store_options());
    EXPECT_EQ(reopened.latest_sync(mv3::kOwner, "pg-mix-main")->id, main5_head);
    EXPECT_EQ(reopened.load_events_sync(mv3::kOwner, "pg-mix-main", 0).size(), 4U);
    EXPECT_EQ(reopened.load_events_sync(mv3::kOwner, "pg-mix-main", 1).size(), 3U);
    EXPECT_EQ(reopened.load_events_sync(mv3::kOwner, "pg-mix-main", 2).size(), 2U);
    EXPECT_EQ(reopened.load_events_sync(mv3::kOwner, "pg-mix-main", 3).size(), 1U);
    EXPECT_TRUE(reopened.load_events_sync(mv3::kOwner, "pg-mix-main", 4).empty());

    EXPECT_EQ(reopened.load_effects_sync(mv3::kOwner, "pg-mix-main", 0).size(), 2U);
    EXPECT_EQ(reopened.load_effects_sync(mv3::kOwner, "pg-mix-main", 1).size(), 1U);
    EXPECT_TRUE(reopened.load_effects_sync(mv3::kOwner, "pg-mix-main", 2).empty());

    EXPECT_EQ(reopened.load_javascript_commands_sync(mv3::kOwner, "pg-mix-main", 0).size(), 2U);
    EXPECT_EQ(reopened.load_javascript_commands_sync(mv3::kOwner, "pg-mix-main", 1).size(), 1U);
    EXPECT_TRUE(reopened.load_javascript_commands_sync(mv3::kOwner, "pg-mix-main", 2).empty());

    EXPECT_EQ(reopened.load_context_publications_sync(mv3::kOwner, "pg-mix-main", 0).size(), 2U);
    EXPECT_EQ(reopened.load_context_publications_sync(mv3::kOwner, "pg-mix-main", 1).size(), 1U);
    EXPECT_TRUE(reopened.load_context_publications_sync(mv3::kOwner, "pg-mix-main", 2).empty());

    const auto cmd_head = reopened.load_command_publication_head_sync(mv3::kOwner, "pg-mix-main");
    ASSERT_TRUE(cmd_head.has_value());
    ASSERT_TRUE(cmd_head->latest_command.has_value());
    EXPECT_EQ(cmd_head->latest_command->sequence(), 2U);

    const auto hooks = reopened.load_hook_outbox_entries_sync(mv3::kOwner, "pg-mix-main");
    ASSERT_EQ(hooks.size(), 1U);
    EXPECT_EQ(hooks[0].id(), hook1_s.id());

    const auto synths = reopened.load_child_syntheses_sync(mv3::kOwner, "pg-mix-synth");
    ASSERT_EQ(synths.size(), 1U);
    EXPECT_EQ(synths[0].id(), expected_synth_id);

    EXPECT_TRUE(reopened.load_migration_plan_sync(mv3::kOwner, "pg-mix-fork-child").has_value());
    EXPECT_TRUE(reopened.load_graph_migration_capsule_sync(capsule.owner_scope(), capsule.source_run_id(),
                                                           capsule.source_lineage_head_id())
                    .has_value());

    const std::string gen_lin_id = gen1_p1.run_lineage->lineage_id();
    // Cross-layout: pg-mix-gen-1 (v2) points to lineage gen-2 (V3Seeded).
    EXPECT_EQ(run_stream_presence(conn(), mv3::kOwner, "pg-mix-gen-1").v3, false);
    EXPECT_TRUE(lineage_stream_presence(conn(), mv3::kOwner, gen_lin_id).v3_from_v2);
    const auto cross_lin = reopened.load_run_lineage_sync(mv3::kOwner, "pg-mix-gen-1");
    ASSERT_TRUE(cross_lin.has_value());
    EXPECT_EQ(cross_lin->id(), gen2_lineage_id);
    EXPECT_TRUE(reopened.load_lineage_head_sync(mv3::kOwner, gen_lin_id, gen1_p1.run_lineage->id()).has_value());
    EXPECT_TRUE(reopened.load_lineage_head_sync(mv3::kOwner, gen_lin_id, gen2_lineage_id).has_value());
    EXPECT_TRUE(reopened.load_generation_sync(mv3::kOwner, gen_lin_id, 1).has_value());
    EXPECT_TRUE(reopened.load_generation_sync(mv3::kOwner, gen_lin_id, 2).has_value());
    const auto g1_init = reopened.load_generation_initial_publication_sync(mv3::kOwner, gen_lin_id, 1);
    const auto g2_init = reopened.load_generation_initial_publication_sync(mv3::kOwner, gen_lin_id, 2);
    ASSERT_TRUE(g1_init.has_value());
    ASSERT_TRUE(g2_init.has_value());
    EXPECT_EQ(g1_init->run_record.id(), gen1_p1.run_record.id());
    EXPECT_EQ(g2_init->run_record.id(), gen2_run_id);

    EXPECT_TRUE(reopened.load_child_relation_sync(mv3::kOwner, "pg-mix-main", "pg-kid-v2-closed").has_value());
    EXPECT_EQ(reopened.load_child_relation_sync(mv3::kOwner, "pg-mix-main", "pg-kid-v2-open")->child().state,
              ProgramChildState::Cancelled);
    EXPECT_TRUE(reopened.load_child_relation_sync(mv3::kOwner, "pg-mix-main", "pg-kid-v3").has_value());
    EXPECT_EQ(reopened.load_child_relations_sync(mv3::kOwner, "pg-mix-main", false).size(), 3U);
    EXPECT_EQ(reopened.load_child_relations_sync(mv3::kOwner, "pg-mix-main", true).size(), 1U);
    EXPECT_EQ(reopened.load_child_relations_sync(mv3::kOwner, "pg-rel-then-run", false).size(), 2U);
    EXPECT_NO_THROW(reopened.verify_stored_history_sync(mv3::kOwner, "pg-mix-main"));
}

TEST_F(PostgresV3StoreDbTest, LazySeedingCorruptionAndDualStreamRefusals) {
    // 1. Seeded v3 run/lineage/relation corrupted to from_v2=0 while v2 head exists -> DualStreamLayout.
    {
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        auto                             r1 = mv3::first_pub("dup-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(r1);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, r1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            older.insert_child_relation_sync(
                     mv3::kOwner, "dup-run", 1,
                     mv3::child_record("dup-kid-1", mv3::leaf_grant(), "dup-run", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);

        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        auto                             r2 = mv3::next_pub(r1, 20);
        mv3::attach_same_generation_lineage(r2, *r1.run_lineage);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, r1.journal_record.id, 1, r2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            store.insert_child_relation_sync(
                     mv3::kOwner, "dup-run", 1,
                     mv3::child_record("dup-kid-2", mv3::leaf_grant(), "dup-run", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);

        // Corrupt run_ref.from_v2 -> 0
        (void)exec_pg(conn(), "UPDATE " + pg_table("run_ref") + " SET from_v2 = 0");
        EXPECT_THROW(
            {
                try {
                    (void)store.latest_sync(mv3::kOwner, "dup-run");
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);
        (void)exec_pg(conn(), "UPDATE " + pg_table("run_ref") + " SET from_v2 = 1");

        // Corrupt lineage_ref.from_v2 -> 0
        (void)exec_pg(conn(), "UPDATE " + pg_table("lineage_ref") + " SET from_v2 = 0");
        EXPECT_THROW(
            {
                try {
                    (void)store.load_lineage_sync(mv3::kOwner, r1.run_lineage->lineage_id());
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);
        (void)exec_pg(conn(), "UPDATE " + pg_table("lineage_ref") + " SET from_v2 = 1");

        // Corrupt relation_ref.from_v2 -> 0
        (void)exec_pg(conn(), "UPDATE " + pg_table("relation_ref") + " SET from_v2 = 0");
        EXPECT_THROW(
            {
                try {
                    (void)store.load_child_relation_head_sync(mv3::kOwner, "dup-run");
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);
    }

    // 2. Unseeded v3 run/lineage/relation corrupted to from_v2=1 without v2 head -> DualStreamLayout
    //    (including load_child_relations_sync and unseeded v3 run loading a corrupt lineage).
    {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        auto                             r1 = mv3::first_pub("miss-v2-run", mv3::parent_budget(), 10);
        mv3::attach_initial_lineage(r1);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, r1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(
            store.insert_child_relation_sync(
                     mv3::kOwner, "miss-v2-run", 1,
                     mv3::child_record("miss-kid", mv3::leaf_grant(), "miss-v2-run", 1, ProgramChildState::Publishing))
                .status,
            ProgramChildRelationStatus::Applied);

        // Corrupt lineage_ref.from_v2 = 1 while miss-v2-run stays unseeded (from_v2 = 0): validate_loaded_presences
        // refuses load_run_lineage_sync with 0 extra RTTs.
        (void)exec_pg(conn(), "UPDATE " + pg_table("lineage_ref") + " SET from_v2 = 1");
        EXPECT_THROW(
            {
                try {
                    (void)store.load_run_lineage_sync(mv3::kOwner, "miss-v2-run");
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);
        (void)exec_pg(conn(), "UPDATE " + pg_table("lineage_ref") + " SET from_v2 = 0");

        // Corrupt relation_ref.from_v2 = 1 without v2 head.
        (void)exec_pg(conn(), "UPDATE " + pg_table("relation_ref") + " SET from_v2 = 1");
        EXPECT_THROW(
            {
                try {
                    (void)store.load_child_relations_sync(mv3::kOwner, "miss-v2-run", false);
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);

        // Corrupt run_ref.from_v2 = 1 without v2 head.
        (void)exec_pg(conn(), "UPDATE " + pg_table("run_ref") + " SET from_v2 = 1");
        EXPECT_THROW(
            {
                try {
                    (void)store.latest_sync(mv3::kOwner, "miss-v2-run");
                } catch (const PostgresV3Error& e) {
                    EXPECT_EQ(e.reason(), PostgresV3ErrorReason::DualStreamLayout);
                    throw;
                }
            },
            PostgresV3Error);
    }

    // 3. Seam history corruption (event, effect, command, hook transition, child relation row_version <= v2).
    {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        const auto                       s1     = mv3::first_pub("seam-hist", mv3::parent_budget(), 10);
        const auto                       hook_p = make_pg_hook_entry(mv3::kOwner, "seam-hist");
        auto                             hd_p   = hook_p.data();
        hd_p.state                              = HookExecutionState::Pending;
        const auto hook_pending                 = HookOutboxEntry::create(hd_p);
        auto       hd_s                         = hd_p;
        hd_s.state                              = HookExecutionState::Dispatched;
        hd_s.attempt_count                      = 1;
        hd_s.fencing_token                      = 1;
        hd_s.lease_expires_at                   = hd_s.deadline;
        const auto hook_dispatched              = HookOutboxEntry::create(hd_s);
        auto       hd_done                      = hd_s;
        hd_done.state                           = HookExecutionState::Succeeded;
        hd_done.lease_expires_at                = {};
        hd_done.receipt                         = HookExecutionReceipt::create(
            {hd_done.invocation.id(), 1, HookExecutionState::Succeeded, {"eff", true, true, {}}, {}});
        const auto hook_succeeded = HookOutboxEntry::create(hd_done);

        auto s2                = interrupted_effect_with_id_pg(s1, "seam-eff-1", 20);
        s2.commands            = {mv3::command_for("seam-hist", 1)};
        s2.hook_outbox_entries = {hook_pending};
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, s1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(older.insert_child_relation_sync(
                           mv3::kOwner, "seam-hist", 1,
                           mv3::child_record("seam-kid", mv3::leaf_grant(), "seam-hist", 1, ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, s1.journal_record.id, 1, s2),
                  ProgramTransitionPublishResult::Published);

        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        auto                             s3 = resume_after_effect_pg(s2, 30);
        s3.events                           = {mv3::make_event("seam-hist", 3, ProgramEventKind::Started,
                                                              ProgramStartedEvent{mv3::parent_budget()}, 30,
                                                              s3.run_record.continuation().attempt)};
        auto s3_data                        = mv3::copy_run_record_data(s3.run_record);
        s3_data.event_sequence              = 3;
        s3.run_record                       = ProgramRunRecord::create(std::move(s3_data));
        s3.hook_outbox_entries              = {hook_dispatched};
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, s2.journal_record.id, 1, s3),
                  ProgramTransitionPublishResult::Published);
        auto s3_mod                         = interrupted_effect_with_id_pg(s3, "seam-eff-2", 35);
        s3_mod.commands                     = {mv3::await_for(2)};
        s3_mod.hook_outbox_entries          = {hook_succeeded};
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, s3.journal_record.id, 1, s3_mod),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(store.update_child_relation_sync(
                           mv3::kOwner, "seam-hist", 1, std::nullopt,
                           make_pg_cancelled_child("seam-kid", mv3::leaf_grant(), "seam-hist", 1))
                      .status,
                  ProgramChildRelationStatus::Applied);

        const std::string owner_str(mv3::kOwner);
        const std::string run_str("seam-hist");
        const std::string kid_str("seam-kid");

        // Corrupt v2 hook outbox to already Succeeded -> invalid Succeeded->Succeeded transition across seam.
        const std::string bad_hook_bytes = hook_succeeded.serialize_canonical();
        exec_pg_v2_guarded(conn(),
                           "UPDATE neograph_program_transition_hook_outbox_log_v1 SET canonical_bytes = $1::text "
                           "WHERE owner_scope = $2::text AND run_id = $3::text",
                           std::array{detail::PgParam::text(bad_hook_bytes), detail::PgParam::text(owner_str),
                                      detail::PgParam::text(run_str)});
        EXPECT_THROW((void)store.verify_stored_history_sync(mv3::kOwner, "seam-hist"), std::invalid_argument);

        // Corrupt v2 child relation row_version >= v3 row_version -> std::invalid_argument.
        auto rel_v3 = store.load_child_relation_sync(mv3::kOwner, "seam-hist", "seam-kid");
        ASSERT_TRUE(rel_v3.has_value());
        ProgramChildRelationData rel_data = rel_v3->data();
        rel_data.row_version              = rel_v3->row_version() + 1;
        const std::string bad_rel_bytes   = ProgramChildRelation::create(std::move(rel_data)).serialize_canonical();
        const std::string stream_trig(schema::kV2V3StreamGuardTriggerName);
        exec_pg(conn(), "ALTER TABLE neograph_program_child_relations_v1 DISABLE TRIGGER " + stream_trig);
        try {
            exec_pg_v2_guarded(conn(),
                               "UPDATE neograph_program_child_relations_v1 SET row_bytes = $1::text "
                               "WHERE owner_scope = $2::text AND parent_run_id = $3::text AND child_run_id = $4::text",
                               std::array{detail::PgParam::text(bad_rel_bytes), detail::PgParam::text(owner_str),
                                          detail::PgParam::text(run_str), detail::PgParam::text(kid_str)});
        } catch (...) {
            (void)PQexec(conn(), ("ALTER TABLE neograph_program_child_relations_v1 ENABLE TRIGGER " + stream_trig).c_str());
            throw;
        }
        exec_pg(conn(), "ALTER TABLE neograph_program_child_relations_v1 ENABLE TRIGGER " + stream_trig);
        EXPECT_THROW((void)store.load_child_relations_sync(mv3::kOwner, "seam-hist", false), std::invalid_argument);

        // Corrupt v2 command sequence -> HistoryCorrupt
        exec_pg_v2_guarded(conn(),
                           "DELETE FROM neograph_program_transition_javascript_command_log_v2 "
                           "WHERE owner_scope = $1::text AND run_id = $2::text",
                           std::array{detail::PgParam::text(owner_str), detail::PgParam::text(run_str)});
        EXPECT_THROW((void)store.load_javascript_commands_sync(mv3::kOwner, "seam-hist", 0), mv3::HistoryCorrupt);

        // Corrupt v2 effect count -> HistoryCorrupt
        exec_pg_v2_guarded(conn(),
                           "DELETE FROM neograph_program_transition_effect_log_v2 "
                           "WHERE owner_scope = $1::text AND run_id = $2::text",
                           std::array{detail::PgParam::text(owner_str), detail::PgParam::text(run_str)});
        EXPECT_THROW((void)store.load_effects_sync(mv3::kOwner, "seam-hist", 0), mv3::HistoryCorrupt);

        // Corrupt v2 event count -> HistoryCorrupt
        exec_pg_v2_guarded(conn(),
                           "DELETE FROM neograph_program_transition_event_log_v2 "
                           "WHERE owner_scope = $1::text AND run_id = $2::text AND sequence = 1",
                           std::array{detail::PgParam::text(owner_str), detail::PgParam::text(run_str)});
        EXPECT_THROW((void)store.load_events_sync(mv3::kOwner, "seam-hist", 0), mv3::HistoryCorrupt);
    }
}

TEST_F(PostgresV3StoreDbTest, LazySeedingConcurrencyAndLostCommit) {
    // 1. Two v3 stores racing to seed the same v2 run -> one Published, one Conflict, single seeded ref.
    {
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        const auto                       start = mv3::first_pub("race-seed-v3", mv3::solo_budget(), 10);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, start), ProgramTransitionPublishResult::Published);

        PostgreSQLProgramTransitionStore first(role_url(url_, "first"), v3_store_options());
        PostgreSQLProgramTransitionStore second(role_url(url_, "second"), v3_store_options());
        lock_after_snapshot(first);
        lock_after_snapshot(second);
        const auto one   = mv3::next_pub(start, 20);
        const auto other = mv3::next_pub(start, 21);
        const auto [a, b] = race_under_the_owner_lock(
            url_, [&] { return first.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, one); },
            [&] { return second.compare_publish_sync(mv3::kOwner, start.journal_record.id, 1, other); });
        ASSERT_TRUE((a == ProgramTransitionPublishResult::Published) != (b == ProgramTransitionPublishResult::Published))
            << mv3::result_name(a) << " / " << mv3::result_name(b);
        EXPECT_EQ((a == ProgramTransitionPublishResult::Published) ? b : a, ProgramTransitionPublishResult::Conflict);
        EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "race-seed-v3").v3_from_v2);
    }

    // 2. v2 committing first while v3 (owner_lock_after_snapshot) waits -> v3 retries on 40001 and sees v2's commit.
    {
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        PostgreSQLProgramTransitionStore a(role_url(url_, "a"), v3_store_options());
        lock_after_snapshot(a);
        const auto s0 = mv3::first_pub("race-v2-first", mv3::solo_budget(), 10);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, s0), ProgramTransitionPublishResult::Published);
        const auto s_v2 = mv3::next_pub(s0, 20);
        const auto s_v3 = mv3::next_pub(s0, 21);
        const auto [v2_ans, v3_ans] = while_waiting_for_a_commit(
            url_, older, "a", [&] { return older.compare_publish_sync(mv3::kOwner, s0.journal_record.id, 1, s_v2); },
            [&] { return a.compare_publish_sync(mv3::kOwner, s0.journal_record.id, 1, s_v3); });
        EXPECT_EQ(v2_ans, ProgramTransitionPublishResult::Published);
        EXPECT_EQ(v3_ans, ProgramTransitionPublishResult::Conflict);
        EXPECT_GE(PostgresStoreTestAccess::v3_write_retries(a), 1U);
        EXPECT_FALSE(binary_layout_holds_run(conn(), "race-v2-first"));
        EXPECT_EQ(a.latest_sync(mv3::kOwner, "race-v2-first")->id, s_v2.journal_record.id);
    }

    // 3. v3 seeding first while v2 waits on lock_owner -> v3 identity UPDATE triggers 40001 retry in v2 and
    //    refuses v2 with V3StreamUnderWriteFormat2, preserving single-writer integrity.
    {
        PostgreSQLProgramTransitionStore older(role_url(url_, "older"), v2_store_options());
        PostgreSQLProgramTransitionStore a(role_url(url_, "a"), v3_store_options());
        const auto                       s0 = mv3::first_pub("race-v3-first", mv3::solo_budget(), 10);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, s0), ProgramTransitionPublishResult::Published);
        const auto s_v3 = mv3::next_pub(s0, 20);
        const auto s_v2 = mv3::next_pub(s0, 21);
        std::optional<PostgresV3ErrorReason> v2_refusal;
        const auto [v3_ans, unused] = while_waiting_for_a_commit(
            url_, a, "older", [&] { return a.compare_publish_sync(mv3::kOwner, s0.journal_record.id, 1, s_v3); },
            [&] {
                try {
                    (void)older.compare_publish_sync(mv3::kOwner, s0.journal_record.id, 1, s_v2);
                } catch (const PostgresV3Error& e) {
                    v2_refusal = e.reason();
                }
                return 0;
            });
        (void)unused;
        EXPECT_EQ(v3_ans, ProgramTransitionPublishResult::Published);
        EXPECT_EQ(v2_refusal, std::optional<PostgresV3ErrorReason>{PostgresV3ErrorReason::V3StreamUnderWriteFormat2});
        EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "race-v3-first").v3_from_v2);
        EXPECT_EQ(a.latest_sync(mv3::kOwner, "race-v3-first")->id, s_v3.journal_record.id);
    }

    // 4. Lost commit during v2->v3 seeding: Stored (committed before socket drop) and NotStored (aborted before COMMIT).
    {
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        const auto                       s0 = mv3::first_pub("lost-seed-stored", mv3::solo_budget(), 10);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, s0), ProgramTransitionPublishResult::Published);
        const auto s1    = mv3::next_pub(s0, 20);
        auto       hooks = std::make_shared<detail::PublicationTestHooks>();
        hooks->after_send = [](int socket) { (void)::shutdown(socket, SHUT_RDWR); };
        store.set_publication_test_hooks(hooks);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, s0.journal_record.id, 1, s1),
                  ProgramTransitionPublishResult::Published);
        store.set_publication_test_hooks(nullptr);
        EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "stored");
        EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "lost-seed-stored").v3_from_v2);
        EXPECT_EQ(store.latest_sync(mv3::kOwner, "lost-seed-stored")->id, s1.journal_record.id);

        const auto n0 = mv3::first_pub("lost-seed-not-stored", mv3::solo_budget(), 10);
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, n0), ProgramTransitionPublishResult::Published);
        const auto n1      = mv3::next_pub(n0, 20);
        auto       n_hooks = std::make_shared<detail::PublicationTestHooks>();
        bool       ended   = false;
        n_hooks->before_commit_statement = [&] {
            if (ended) return;
            ended = true;
            end_backend(url_, PostgresStoreTestAccess::recorded_session_pid(store));
        };
        store.set_publication_test_hooks(n_hooks);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, n0.journal_record.id, 1, n1),
                  ProgramTransitionPublishResult::Published);
        store.set_publication_test_hooks(nullptr);
        EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored");
        EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "lost-seed-not-stored").v3_from_v2);
        EXPECT_EQ(store.latest_sync(mv3::kOwner, "lost-seed-not-stored")->id, n1.journal_record.id);
    }
}

TEST_F(PostgresV3StoreDbTest, LazySeedingReplacedParentChildRelationsAcrossLayouts) {
    const auto build_replacement = [](const ProgramTransitionPublication& prev_p1,
                                      const ProgramTransitionPublication& prev_p3,
                                      const ProgramJavaScriptCommandJournalEntry& ckpt_done,
                                      const json& handoff, const std::string& logical_parent,
                                      const std::string& next_run_id) {
        const auto gen2_budget =
            program_replacement_remaining_budget(prev_p3.run_record, *prev_p3.run_lineage, 30);
        auto gen2_pub = mv3::with_run_data(mv3::first_pub(next_run_id, gen2_budget, 30),
                                           [&](ProgramRunRecordData& d) {
                                               d.logical_run_id = logical_parent;
                                               d.invocation.input =
                                                   json{{"handoff", handoff}, {"previous_run_id", logical_parent}};
                                           });
        const auto& prev_lin = *prev_p3.run_lineage;
        const auto& prev_gen = *prev_p1.run_generation;
        const auto& src_run  = prev_p3.run_record;
        const auto& tgt_run  = gen2_pub.run_record;
        const auto  next_gen = prev_lin.active_generation() + 1;
        ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
            src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(), prev_lin.id(),
            src_run.run_id(), src_run.id(), src_run.journal_head(), src_run.program_version_id(),
            src_run.bundle_id(), ckpt_done.coordinate_id(), ckpt_done.id(),
            program_replacement_handoff_identity(handoff), next_gen, tgt_run.run_id(),
            tgt_run.program_version_id(), tgt_run.bundle_id(),
            program_replacement_input_identity(tgt_run.invocation().input),
            tgt_run.invocation().canonical_identity(), tgt_run.binding_fingerprint(), tgt_run.id(),
            gen2_pub.journal_record.id});
        auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(),
            tgt_run.program_version_id(), tgt_run.bundle_id(), tgt_run.id(), gen2_pub.journal_record.id,
            prev_gen.id(), tgt_run.created_at_ms(), tgt_run.child_depth(), std::move(rep)});
        gen2_pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
            generation.id(), tgt_run.id(), gen2_pub.journal_record.id, gen2_pub.journal_record.remaining_budget,
            gen2_pub.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
            tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
        gen2_pub.run_generation = std::move(generation);
        return gen2_pub;
    };

    // 1. Cross-layout replaced parent: gen 1 remains in v2 while gen 2 is published in v3.
    const json handoff_cross{{"step", "cross"}};
    auto       cross_p1 = mv3::first_pub("pg-rep-p1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(cross_p1);
    auto cross_p2     = mv3::next_pub(cross_p1, 20);
    cross_p2.commands = {make_pg_checkpoint_entry(1, false, handoff_cross)};
    mv3::attach_same_generation_lineage(cross_p2, *cross_p1.run_lineage);
    const auto cross_ckpt = make_pg_checkpoint_entry(2, true, handoff_cross);
    auto       cross_p3   = mv3::next_pub(cross_p2, 25);
    cross_p3.commands     = {cross_ckpt};
    mv3::attach_same_generation_lineage(cross_p3, *cross_p2.run_lineage);

    // 2. Both generations in v2 (plus an older child relation), then child relation added/advanced by v3 store.
    const json handoff_v2{{"step", "both-v2"}};
    auto       v2_p1 = mv3::first_pub("pg-v2rep-p1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(v2_p1);
    auto v2_p2     = mv3::next_pub(v2_p1, 20);
    v2_p2.commands = {make_pg_checkpoint_entry(1, false, handoff_v2)};
    mv3::attach_same_generation_lineage(v2_p2, *v2_p1.run_lineage);
    const auto v2_ckpt = make_pg_checkpoint_entry(2, true, handoff_v2);
    auto       v2_p3   = mv3::next_pub(v2_p2, 25);
    v2_p3.commands     = {v2_ckpt};
    mv3::attach_same_generation_lineage(v2_p3, *v2_p2.run_lineage);
    const auto v2_gen2 = build_replacement(v2_p1, v2_p3, v2_ckpt, handoff_v2, "pg-v2rep-p1", "pg-v2rep-p2");

    {
        PostgreSQLProgramTransitionStore v2_store(url_, v2_store_options());
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, cross_p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, cross_p1.journal_record.id, 1, cross_p2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, cross_p2.journal_record.id, 1, cross_p3),
                  ProgramTransitionPublishResult::Published);

        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, v2_p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, v2_p1.journal_record.id, 1, v2_p2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, v2_p2.journal_record.id, 1, v2_p3),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(mv3::kOwner, {}, 1, v2_gen2), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(
                      mv3::kOwner, "pg-v2rep-p1", 1,
                      mv3::child_record("pg-v2rep-kid-0", mv3::leaf_grant(), "pg-v2rep-p1", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
    }

    {
        PostgreSQLProgramTransitionStore v3_store(url_, v3_store_options());
        const auto cross_gen2 = build_replacement(cross_p1, cross_p3, cross_ckpt, handoff_cross, "pg-rep-p1",
                                                   "pg-rep-p2");
        ASSERT_EQ(v3_store.compare_publish_sync(mv3::kOwner, {}, 1, cross_gen2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_FALSE(run_stream_presence(conn(), mv3::kOwner, "pg-rep-p1").v3);
        ASSERT_TRUE(run_stream_presence(conn(), mv3::kOwner, "pg-rep-p2").v3);

        ASSERT_EQ(v3_store.insert_child_relation_sync(
                      mv3::kOwner, "pg-rep-p1", 1,
                      mv3::child_record("pg-rep-kid-1", mv3::leaf_grant(), "pg-rep-p1", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v3_store.update_child_relation_sync(
                      mv3::kOwner, "pg-rep-p1", 1, std::nullopt,
                      mv3::child_record("pg-rep-kid-1", mv3::leaf_grant(), "pg-rep-p1", 1,
                                        ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);

        ASSERT_FALSE(run_stream_presence(conn(), mv3::kOwner, "pg-v2rep-p1").v3);
        ASSERT_FALSE(run_stream_presence(conn(), mv3::kOwner, "pg-v2rep-p2").v3);
        ASSERT_EQ(v3_store.insert_child_relation_sync(
                      mv3::kOwner, "pg-v2rep-p1", 1,
                      mv3::child_record("pg-v2rep-kid-1", mv3::leaf_grant(), "pg-v2rep-p1", 1,
                                        ProgramChildState::Publishing))
                      .status,
                  ProgramChildRelationStatus::Applied);
        ASSERT_EQ(v3_store.update_child_relation_sync(
                      mv3::kOwner, "pg-v2rep-p1", 1, std::nullopt,
                      mv3::child_record("pg-v2rep-kid-1", mv3::leaf_grant(), "pg-v2rep-p1", 1,
                                        ProgramChildState::Dispatched))
                      .status,
                  ProgramChildRelationStatus::Applied);
        EXPECT_TRUE(relation_stream_presence(conn(), mv3::kOwner, "pg-v2rep-p1").v3_from_v2);
    }

    PostgreSQLProgramTransitionStore reopened(url_, v3_store_options());
    const auto cross_kid = reopened.load_child_relation_sync(mv3::kOwner, "pg-rep-p1", "pg-rep-kid-1");
    ASSERT_TRUE(cross_kid.has_value());
    EXPECT_EQ(cross_kid->child().state, ProgramChildState::Dispatched);

    const auto v2_kids = reopened.load_child_relations_sync(mv3::kOwner, "pg-v2rep-p1", false);
    EXPECT_EQ(v2_kids.size(), 2U);
    const auto v2_kid1 = reopened.load_child_relation_sync(mv3::kOwner, "pg-v2rep-p1", "pg-v2rep-kid-1");
    ASSERT_TRUE(v2_kid1.has_value());
    EXPECT_EQ(v2_kid1->child().state, ProgramChildState::Dispatched);
}

TEST_F(PostgresV3StoreDbTest, MultipleV3StoresWriteDistinctRunsInSameOwnerScopeConcurrentlyWithoutAdvisoryBlocking) {
    PostgreSQLProgramTransitionStore setup(url_, v3_store_options());
    ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("conc-init", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);

    PostgreSQLProgramTransitionStore blocker(role_url(url_, "blocker"), v3_store_options());
    std::promise<void>               entered;
    auto                             entered_f = entered.get_future();
    std::promise<void>               release;
    auto                             release_f = release.get_future().share();
    auto                             hooks     = std::make_shared<detail::PublicationTestHooks>();
    hooks->before_commit                       = [&] {
        entered.set_value();
        release_f.wait();
    };
    blocker.set_publication_test_hooks(hooks);

    const auto blocker_pub = mv3::first_pub("blocker-run", mv3::solo_budget(), 10);
    auto       blocker_fut = std::async(
        std::launch::async, [&] { return blocker.compare_publish_sync(mv3::kOwner, {}, 1, blocker_pub); });
    entered_f.wait();
    EXPECT_EQ(owner_lock_sessions(conn(), {"blocker"}, true), 1);

    // While `blocker` holds its uncommitted transaction in `mv3::kOwner`, 4 independent workers publish and advance
    // distinct runs in the exact same owner scope and finish completely BEFORE `blocker` is released.
    constexpr int                     kWorkers = 4;
    std::vector<std::string>          expected_heads(kWorkers);
    std::vector<std::uint64_t>        worker_late_locks(kWorkers, 0);
    std::vector<std::future<void>>    workers;
    for (int w = 0; w < kWorkers; ++w) {
        workers.push_back(std::async(std::launch::async, [&, w] {
            PostgreSQLProgramTransitionStore worker(role_url(url_, "conc-w-" + std::to_string(w)), v3_store_options());
            const std::string                run_id = "conc-run-" + std::to_string(w);
            auto                             pub    = mv3::first_pub(run_id, mv3::solo_budget(), 20 + w);
            ASSERT_EQ(worker.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
            for (int step = 1; step <= 5; ++step) {
                auto next = mv3::next_pub(pub, 30 + step * 10 + w);
                ASSERT_EQ(worker.compare_publish_sync(mv3::kOwner, pub.journal_record.id, 1, next),
                          ProgramTransitionPublishResult::Published);
                pub = std::move(next);
            }
            expected_heads[static_cast<std::size_t>(w)]    = pub.journal_record.id;
            worker_late_locks[static_cast<std::size_t>(w)] = worker.late_lock_count();
        }));
    }
    for (auto& wf : workers) wf.get();
    for (int w = 0; w < kWorkers; ++w) EXPECT_EQ(worker_late_locks[static_cast<std::size_t>(w)], 0U);

    release.set_value();
    EXPECT_EQ(blocker_fut.get(), ProgramTransitionPublishResult::Published);
    blocker.set_publication_test_hooks(nullptr);
    EXPECT_EQ(blocker.late_lock_count(), 0U);
    EXPECT_EQ(setup.latest_sync(mv3::kOwner, "blocker-run")->id, blocker_pub.journal_record.id);
    for (int w = 0; w < kWorkers; ++w) {
        EXPECT_EQ(setup.latest_sync(mv3::kOwner, "conc-run-" + std::to_string(w))->id,
                  expected_heads[static_cast<std::size_t>(w)]);
    }
}

TEST_F(PostgresV3StoreDbTest,
       ConcurrentSpawnsSpendTakeoverReplaceAndForkOnSameOwnerScopePreserveInvariantsWithZeroDeadlocksAndZeroLateLocks) {
    const json handoff{{"step", "stress-replace"}};
    auto       parent_init = mv3::first_pub("stress-parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent_init);
    auto fork_src_init = mv3::first_pub("fork-src", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(fork_src_init);
    auto fork_src_int = mv3::interrupted_effect_pub(fork_src_init, 15);
    mv3::attach_same_generation_lineage(fork_src_int, *fork_src_init.run_lineage);
    auto rep_p1 = mv3::first_pub("rep-p1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(rep_p1);
    auto rep_p2 = mv3::next_pub(rep_p1, 20);
    rep_p2.commands = {make_pg_checkpoint_entry(1, false, handoff)};
    mv3::attach_same_generation_lineage(rep_p2, *rep_p1.run_lineage);
    const auto rep_ckpt = make_pg_checkpoint_entry(2, true, handoff);
    auto       rep_p3   = mv3::next_pub(rep_p2, 25);
    rep_p3.commands     = {rep_ckpt};
    mv3::attach_same_generation_lineage(rep_p3, *rep_p2.run_lineage);

    {
        PostgreSQLProgramTransitionStore setup(url_, v3_store_options());
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, {}, 1, parent_init), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, {}, 1, fork_src_init),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, fork_src_init.journal_record.id, 1, fork_src_int),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, {}, 1, rep_p1), ProgramTransitionPublishResult::Published);
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, rep_p1.journal_record.id, 1, rep_p2),
                  ProgramTransitionPublishResult::Published);
        ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, rep_p2.journal_record.id, 1, rep_p3),
                  ProgramTransitionPublishResult::Published);
    }

    auto build_fork = [&](const ProgramRunRecord& src_run, const ProgramRunLineage& src_lin,
                          const std::string& fork_id, std::int64_t ts) {
        const auto grant = mv3::leaf_grant();
        auto       rem   = src_lin.remaining_budget();
        rem.wall_time_ms -= grant.wall_time_ms;
        rem.model_tokens -= grant.model_tokens;
        rem.monetary_microunits -= grant.monetary_microunits;
        rem.max_program_operations -= grant.max_program_operations;
        rem.max_core_steps -= grant.max_core_steps;
        rem.max_dynamic_compiles -= grant.max_dynamic_compiles;
        rem.max_child_depth -= grant.max_child_depth;
        rem.max_total_children -= grant.max_total_children;
        const auto receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                         mv3::kOwner, src_run.run_id(), src_run.program_version_id(), "checkpoint-1",
                                         src_run.program_version_id(), ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding(std::string("effect-call"), json{{"result", "recorded"}});
        auto fork = mv3::with_run_data(mv3::first_pub(fork_id, grant, ts), [&](ProgramRunRecordData& d) {
            d.fork_receipt                   = receipt;
            d.fork_source_run_id             = src_run.run_id();
            d.fork_source_program_version_id = src_run.program_version_id();
            d.fork_source_checkpoint_id      = "checkpoint-1";
            d.pending_effect =
                mv3::pending_effect().submit("effect-call", "effect-one", json{{"result", "recorded"}}, ts).value;
        });
        fork.migration_plan = MigrationPlan::create(
            MigrationPlanData{src_run.program_version_id(), fork.run_record.program_version_id(), mv3::kOwner,
                              MigrationCompatibility::ForkCompatible, {}, {}, {}});
        mv3::attach_initial_lineage(fork);
        fork.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            mv3::kOwner, src_lin.lineage_id(), src_lin.root_run_id(), src_lin.active_generation(),
            src_lin.active_generation_id(), src_lin.active_run_record_id(), src_lin.active_journal_head(), rem,
            src_lin.inflight_reservation(), src_lin.id(), src_lin.created_at_ms(), ts,
            src_lin.committed_descendant_budget()});
        return fork;
    };

    std::atomic<bool>          ready{false};
    std::array<std::uint64_t, 6> late{};
    std::vector<std::string>   errors;
    std::mutex                 err_mu;
    const auto                 record_err = [&](const std::string& msg) {
        std::lock_guard g(err_mu);
        errors.push_back(msg);
    };

    auto run_worker = [&](int id, auto fn) {
        return std::async(std::launch::async, [&, id, f = std::move(fn)] {
            PostgreSQLProgramTransitionStore store(role_url(url_, "stress-" + std::to_string(id)), v3_store_options());
            while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
            try {
                f(store);
            } catch (const std::exception& e) {
                record_err("worker " + std::to_string(id) + ": " + e.what());
            }
            late[static_cast<std::size_t>(id)] = store.late_lock_count();
        });
    };

    std::vector<std::future<void>> futs;
    // Thread 0: spawns children + completes them under "stress-parent".
    futs.push_back(run_worker(0, [&](PostgreSQLProgramTransitionStore& st) {
        std::uint64_t parent_fence = 1;
        for (int i = 0; i < 4; ++i) {
            const std::string cid = "stress-kid-a-" + std::to_string(i);
            auto              ch  = mv3::first_pub(cid, mv3::child_grant(), 20 + i, "stress-parent", 1);
            const auto        row =
                mv3::child_record(cid, mv3::child_grant(), "stress-parent", 1, ProgramChildState::Dispatched);
            ProgramTransitionPublishResult r1 = ProgramTransitionPublishResult::Conflict;
            for (int attempt = 0; attempt < 2; ++attempt) {
                ch.child_relations        = ProgramChildRelationPart{};
                ch.child_relations->spawn = ProgramChildRelationSpawn{"stress-parent", parent_fence, row};
                r1                        = st.compare_publish_sync(mv3::kOwner, {}, 1, ch);
                if (r1 == ProgramTransitionPublishResult::Published) break;
                if (const auto parent = st.load_sync(mv3::kOwner, "stress-parent")) {
                    parent_fence = parent->continuation().fence;
                }
            }
            if (r1 == ProgramTransitionPublishResult::Published) {
                auto end  = mv3::terminal_pub(ch, 40 + i);
                auto done = row;
                done.state           = ProgramChildState::Completed;
                done.terminal_result = end.run_record.terminal_result();
                for (int attempt = 0; attempt < 2; ++attempt) {
                    end.child_relations             = ProgramChildRelationPart{};
                    end.child_relations->completion =
                        ProgramChildRelationCompletion{"stress-parent", parent_fence, std::nullopt, done};
                    if (st.compare_publish_sync(mv3::kOwner, ch.journal_record.id, 1, end) ==
                        ProgramTransitionPublishResult::Published) {
                        break;
                    }
                    if (const auto parent = st.load_sync(mv3::kOwner, "stress-parent")) {
                        parent_fence = parent->continuation().fence;
                    }
                }
            }
        }
    }));
    // Thread 1: standalone relation insert/update on "stress-parent" contending with Thread 0 & Thread 2.
    futs.push_back(run_worker(1, [&](PostgreSQLProgramTransitionStore& st) {
        std::uint64_t fence = 1;
        for (int i = 0; i < 4; ++i) {
            const std::string cid = "stress-kid-b-" + std::to_string(i);
            for (int attempt = 0; attempt < 2; ++attempt) {
                const auto outcome = st.insert_child_relation_sync(
                    mv3::kOwner, "stress-parent", fence,
                    mv3::child_record(cid, mv3::leaf_grant(), "stress-parent", 1, ProgramChildState::Publishing));
                if (outcome.status == ProgramChildRelationStatus::Applied) break;
                if (const auto parent = st.load_sync(mv3::kOwner, "stress-parent")) {
                    fence = parent->continuation().fence;
                }
            }
            for (int attempt = 0; attempt < 2; ++attempt) {
                const auto outcome = st.update_child_relation_sync(
                    mv3::kOwner, "stress-parent", fence, std::nullopt,
                    mv3::child_record(cid, mv3::leaf_grant(), "stress-parent", 1, ProgramChildState::Dispatched));
                if (outcome.status == ProgramChildRelationStatus::Applied) break;
                if (const auto parent = st.load_sync(mv3::kOwner, "stress-parent")) {
                    fence = parent->continuation().fence;
                }
            }
        }
    }));
    // Thread 2: spends budget on "stress-parent" and competes on takeover.
    futs.push_back(run_worker(2, [&](PostgreSQLProgramTransitionStore& st) {
        auto cur = parent_init;
        for (int i = 0; i < 4; ++i) {
            auto next = mv3::next_pub(cur, 50 + i);
            if (const auto lin = st.load_lineage_sync(mv3::kOwner, parent_init.run_lineage->lineage_id())) {
                mv3::attach_same_generation_lineage(next, *lin);
            }
            if (st.compare_publish_sync(mv3::kOwner, cur.journal_record.id, 1, next) ==
                ProgramTransitionPublishResult::Published) {
                cur = std::move(next);
            }
            (void)st.compare_publish_takeover_sync(mv3::kOwner, "stress-parent", cur.journal_record.id, 1);
        }
    }));
    // Thread 3: replaces "rep-p1" -> "rep-p2" + attempts fork from "fork-src".
    futs.push_back(run_worker(3, [&](PostgreSQLProgramTransitionStore& st) {
        const auto gen2_budget = program_replacement_remaining_budget(rep_p3.run_record, *rep_p3.run_lineage, 30);
        auto       gen2_pub    = mv3::with_run_data(mv3::first_pub("rep-p2", gen2_budget, 30), [&](ProgramRunRecordData& d) {
            d.logical_run_id   = "rep-p1";
            d.invocation.input = json{{"handoff", handoff}, {"previous_run_id", "rep-p1"}};
        });
        const auto& prev_lin = *rep_p3.run_lineage;
        const auto& prev_gen = *rep_p1.run_generation;
        const auto& src_run  = rep_p3.run_record;
        const auto& tgt_run  = gen2_pub.run_record;
        const auto  next_gen = prev_lin.active_generation() + 1;
        ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
            src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(), prev_lin.id(),
            src_run.run_id(), src_run.id(), src_run.journal_head(), src_run.program_version_id(), src_run.bundle_id(),
            rep_ckpt.coordinate_id(), rep_ckpt.id(), program_replacement_handoff_identity(handoff), next_gen,
            tgt_run.run_id(), tgt_run.program_version_id(), tgt_run.bundle_id(),
            program_replacement_input_identity(tgt_run.invocation().input), tgt_run.invocation().canonical_identity(),
            tgt_run.binding_fingerprint(), tgt_run.id(), gen2_pub.journal_record.id});
        auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(), tgt_run.program_version_id(),
            tgt_run.bundle_id(), tgt_run.id(), gen2_pub.journal_record.id, prev_gen.id(), tgt_run.created_at_ms(),
            tgt_run.child_depth(), std::move(rep)});
        gen2_pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
            generation.id(), tgt_run.id(), gen2_pub.journal_record.id, gen2_pub.journal_record.remaining_budget,
            gen2_pub.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
            tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
        gen2_pub.run_generation = std::move(generation);
        EXPECT_EQ(st.compare_publish_sync(mv3::kOwner, {}, 1, gen2_pub), ProgramTransitionPublishResult::Published);

        for (int i = 0; i < 3; ++i) {
            if (const auto flin = st.load_lineage_sync(mv3::kOwner, fork_src_init.run_lineage->lineage_id())) {
                if (const auto frun = st.load_sync(mv3::kOwner, "fork-src")) {
                    if (flin->remaining_budget().wall_time_ms >= mv3::leaf_grant().wall_time_ms &&
                        flin->remaining_budget().model_tokens >= mv3::leaf_grant().model_tokens &&
                        flin->remaining_budget().max_total_children >= mv3::leaf_grant().max_total_children) {
                        const auto fpub = build_fork(*frun, *flin, "fork-w3-" + std::to_string(i), 30 + i);
                        (void)st.compare_publish_sync(mv3::kOwner, {}, 1, fpub);
                    }
                }
            }
        }
    }));
    // Thread 4: forks from "fork-src" concurrently with Thread 3 & Thread 5.
    futs.push_back(run_worker(4, [&](PostgreSQLProgramTransitionStore& st) {
        for (int i = 0; i < 4; ++i) {
            if (const auto flin = st.load_lineage_sync(mv3::kOwner, fork_src_init.run_lineage->lineage_id())) {
                if (const auto frun = st.load_sync(mv3::kOwner, "fork-src")) {
                    if (flin->remaining_budget().wall_time_ms >= mv3::leaf_grant().wall_time_ms &&
                        flin->remaining_budget().model_tokens >= mv3::leaf_grant().model_tokens &&
                        flin->remaining_budget().max_total_children >= mv3::leaf_grant().max_total_children) {
                        const auto fpub = build_fork(*frun, *flin, "fork-w4-" + std::to_string(i), 40 + i);
                        (void)st.compare_publish_sync(mv3::kOwner, {}, 1, fpub);
                    }
                }
            }
        }
    }));
    // Thread 5: concurrent readers + takeovers on fork-src & stress-parent.
    futs.push_back(run_worker(5, [&](PostgreSQLProgramTransitionStore& st) {
        for (int i = 0; i < 6; ++i) {
            (void)st.load_sync(mv3::kOwner, "stress-parent");
            (void)st.load_lineage_sync(mv3::kOwner, parent_init.run_lineage->lineage_id());
            (void)st.load_child_relations_sync(mv3::kOwner, "stress-parent", false);
            if (const auto h = st.latest_sync(mv3::kOwner, "fork-src")) {
                (void)st.compare_publish_takeover_sync(mv3::kOwner, "fork-src", h->id, 1);
            }
        }
    }));

    ready.store(true, std::memory_order_release);
    for (auto& f : futs) f.get();
    EXPECT_TRUE(errors.empty()) << [&] {
        std::string all;
        for (const auto& e : errors) all += e + "\n";
        return all;
    }();
    for (std::size_t i = 0; i < late.size(); ++i) {
        EXPECT_EQ(late[i], 0U) << "worker " << i << " issued a late lock";
    }
    PostgreSQLProgramTransitionStore verify(url_, v3_store_options());
    EXPECT_TRUE(verify.load_sync(mv3::kOwner, "stress-parent").has_value());
    EXPECT_TRUE(verify.load_sync(mv3::kOwner, "rep-p2").has_value());
    EXPECT_FALSE(verify.load_child_relations_sync(mv3::kOwner, "stress-parent", false).empty());
}

#ifndef _WIN32
TEST_F(PostgresV3StoreDbTest, LostCommitDuringCreateWaitsForOldSessionExitBeforeReturningNotStored) {
    PostgreSQLProgramTransitionStore setup(url_, v3_store_options());
    ASSERT_EQ(setup.compare_publish_sync(mv3::kOwner, {}, 1, mv3::first_pub("create-lost-init", mv3::solo_budget(), 5)),
              ProgramTransitionPublishResult::Published);

    // 1. Terminate-and-Wait on pure CREATE: old backend stalled on INSERT INTO run_segment, terminated, recheck waits
    //    until pg_stat_activity has 0 rows before concluding "not stored" and retrying cleanly.
    {
        PostgreSQLProgramTransitionStore store(role_url(url_, "lostcreate1"), v3_store_options());
        PgConnPtr                        blocker = connect_pg(url_.c_str());
        (void)exec_pg(blocker.get(), "BEGIN");
        (void)exec_pg(blocker.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");

        const int         old_pid = PostgresStoreTestAccess::recorded_session_pid(store);
        std::atomic<bool> releaser_done{false};
        std::thread       releaser([&] {
            PgConnPtr         c        = connect_pg(url_.c_str());
            const std::string pid_text = std::to_string(old_pid);
            const auto        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                const auto res = exec_pg_params(c.get(), "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4",
                                                std::array{detail::PgParam::text(pid_text)});
                if (PQntuples(res.get()) == 0) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            (void)exec_pg(blocker.get(), "COMMIT");
            releaser_done = true;
        });

        auto hooks        = std::make_shared<detail::PublicationTestHooks>();
        bool shut         = false;
        hooks->after_send = [&](int socket) {
            if (shut) return;
            shut = true;
            (void)::shutdown(socket, SHUT_RDWR);
        };
        store.set_publication_test_hooks(hooks);
        const auto pub = mv3::first_pub("lost-create-1", mv3::solo_budget(), 10);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, pub), ProgramTransitionPublishResult::Published);
        store.set_publication_test_hooks(nullptr);
        releaser.join();
        EXPECT_TRUE(releaser_done.load());
        EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "not stored");
        EXPECT_EQ(store.latest_sync(mv3::kOwner, "lost-create-1")->id, pub.journal_record.id);
    }

    // 2. Non-terminated old backend on pure CREATE (`recheck_skip_terminate = true`, simulating standby/non-killed
    //    old session): recheck must wait until the active CREATE transaction commits rather than returning "not stored".
    {
        std::future<ProgramTransitionPublishResult> ans;
        PostgreSQLProgramTransitionStore store(role_url(url_, "lostcreate2") + " connect_timeout=15", v3_store_options());
        PgConnPtr                        blocker = connect_pg(url_.c_str());
        (void)exec_pg(blocker.get(), "BEGIN");
        struct BlockerTxGuard {
            PGconn* conn   = nullptr;
            bool    active = false;
            ~BlockerTxGuard() {
                if (active && conn && PQstatus(conn) == CONNECTION_OK) {
                    (void)exec_pg(conn, "ROLLBACK");
                }
            }
        } blocker_guard{blocker.get(), true};
        (void)exec_pg(blocker.get(), "LOCK TABLE neograph_program_v3_run_segment IN SHARE MODE");

        auto hooks                    = std::make_shared<detail::PublicationTestHooks>();
        hooks->recheck_skip_terminate = true;
        std::atomic<bool> shut_fired{false};
        hooks->after_send             = [&](int socket) {
            if (shut_fired.exchange(true, std::memory_order_acq_rel)) return;
            (void)::shutdown(socket, SHUT_RDWR);
        };
        store.set_publication_test_hooks(hooks);
        const auto pub = mv3::first_pub("lost-create-2", mv3::solo_budget(), 11);
        ans            = std::async(
            std::launch::async, [&] { return store.compare_publish_sync(mv3::kOwner, {}, 1, pub); });
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!shut_fired.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < wait_deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(shut_fired.load(std::memory_order_acquire));
        // Hold `blocker` for 150ms AFTER `after_send` fires so `decide_lost_commit` has entered the pure-CREATE wait
        // loop; without Step 2a's active-transaction wait it would read empty tables and return NotStored early.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        EXPECT_EQ(ans.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout)
            << "pure-CREATE recheck returned before the active old transaction finished";
        (void)exec_pg(blocker.get(), "COMMIT");
        blocker_guard.active = false;
        EXPECT_EQ(ans.get(), ProgramTransitionPublishResult::Published);
        store.set_publication_test_hooks(nullptr);
        EXPECT_EQ(PostgresStoreTestAccess::v3_last_lost_commit_status(store), "stored");
        EXPECT_EQ(store.latest_sync(mv3::kOwner, "lost-create-2")->id, pub.journal_record.id);
    }
}
#endif

TEST_F(PostgresV3StoreDbTest, V3WritesAndV2WritesOnSameOwnerScopeRemainMutuallyExclusiveWithoutDualStreamLayout) {
    auto       v2_base = mv3::first_pub("v2-base", mv3::solo_budget(), 10);
    {
        PostgreSQLProgramTransitionStore older(url_, v2_store_options());
        ASSERT_EQ(older.compare_publish_sync(mv3::kOwner, {}, 1, v2_base), ProgramTransitionPublishResult::Published);
    }

    std::atomic<bool> ready{false};
    std::string       v2_err;
    std::string       v3_err;
    std::uint64_t     v3_late = 0;

    auto f_v2 = std::async(std::launch::async, [&] {
        PostgreSQLProgramTransitionStore older(role_url(url_, "mixed-v2"), v2_store_options());
        while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
        try {
            for (int i = 0; i < 4; ++i) {
                const auto p0 = mv3::first_pub("v2-own-" + std::to_string(i), mv3::solo_budget(), 20 + i);
                if (older.compare_publish_sync(mv3::kOwner, {}, 1, p0) == ProgramTransitionPublishResult::Published) {
                    const auto p1 = mv3::next_pub(p0, 30 + i);
                    (void)older.compare_publish_sync(mv3::kOwner, p0.journal_record.id, 1, p1);
                }
            }
        } catch (const std::exception& e) {
            v2_err = e.what();
        }
    });

    auto f_v3 = std::async(std::launch::async, [&] {
        PostgreSQLProgramTransitionStore store(role_url(url_, "mixed-v3"), v3_store_options());
        while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
        try {
            const auto seed_next = mv3::next_pub(v2_base, 25);
            EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, v2_base.journal_record.id, 1, seed_next),
                      ProgramTransitionPublishResult::Published);
            for (int i = 0; i < 4; ++i) {
                const auto p0 = mv3::first_pub("v3-own-" + std::to_string(i), mv3::solo_budget(), 40 + i);
                EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p0),
                          ProgramTransitionPublishResult::Published);
                const auto p1 = mv3::next_pub(p0, 50 + i);
                EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, p0.journal_record.id, 1, p1),
                          ProgramTransitionPublishResult::Published);
            }
        } catch (const std::exception& e) {
            v3_err = e.what();
        }
        v3_late = store.late_lock_count();
    });

    ready.store(true, std::memory_order_release);
    f_v2.get();
    f_v3.get();
    EXPECT_TRUE(v2_err.empty()) << v2_err;
    EXPECT_TRUE(v3_err.empty()) << v3_err;
    EXPECT_EQ(v3_late, 0U);
    EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "v2-base").v3_from_v2);
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(run_stream_presence(conn(), mv3::kOwner, "v3-own-" + std::to_string(i)).v3);
        EXPECT_FALSE(run_stream_presence(conn(), mv3::kOwner, "v2-own-" + std::to_string(i)).v3);
    }
}

TEST_F(PostgresV3StoreDbTest, SingleStoreConcurrentWritesOnDistinctRunsUsePooledConnectionsConcurrently) {
    {
        PostgreSQLProgramTransitionStore fresh(url_, v3_store_options());
        EXPECT_EQ(PostgresStoreTestAccess::open_pool_connections(fresh), 1U);
    }

    PostgreSQLProgramTransitionStore store(role_url(url_, "pool-shared"), v3_store_options());
    const auto                       blocked_init = mv3::first_pub("pool-blocked", mv3::solo_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, blocked_init), ProgramTransitionPublishResult::Published);

    std::vector<ProgramTransitionPublication> free_init;
    free_init.reserve(4);
    for (int i = 0; i < 4; ++i) {
        free_init.push_back(mv3::first_pub("pool-free-" + std::to_string(i), mv3::solo_budget(), 20 + i));
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, free_init.back()),
                  ProgramTransitionPublishResult::Published);
    }
    EXPECT_EQ(PostgresStoreTestAccess::open_pool_connections(store), 1U);

    // Declare async futures before `holder` / `holder_guard` so `holder_guard` unwinds first on any failure.
    std::future<ProgramTransitionPublishResult>               worker0;
    std::vector<std::future<std::optional<std::string>>>      free_futs;
    free_futs.reserve(4);

    PgConnPtr holder = connect_pg(url_.c_str());
    (void)exec_pg(holder.get(), "BEGIN");
    struct HolderTxGuard {
        PGconn* conn   = nullptr;
        bool    active = false;
        ~HolderTxGuard() {
            if (active && conn && PQstatus(conn) == CONNECTION_OK) {
                (void)exec_pg(conn, "ROLLBACK");
            }
        }
    } holder_guard{holder.get(), true};

    const std::string owner_str(mv3::kOwner);
    const std::string blocked_str("pool-blocked");
    const auto        locked = exec_pg_params(
        holder.get(),
        "SELECT rr.run_ordinal "
        "FROM neograph_program_v3_owner o "
        "JOIN neograph_program_v3_run r ON r.owner_ordinal = o.ordinal "
        "JOIN neograph_program_v3_run_ref rr ON rr.owner_ordinal = r.owner_ordinal AND rr.run_ordinal = r.ordinal "
        "WHERE o.owner_scope = $1::text AND r.run_id = $2::text "
        "FOR UPDATE OF rr",
        std::array{detail::PgParam::text(owner_str), detail::PgParam::text(blocked_str)});
    ASSERT_EQ(PQntuples(locked.get()), 1);

    const auto blocked_next = mv3::next_pub(blocked_init, 50);
    worker0                 = std::async(std::launch::async, [&] {
        return store.compare_publish_sync(mv3::kOwner, blocked_init.journal_record.id, 1, blocked_next);
    });
    wait_for_lock_waiter(url_, "pool-shared");

    std::vector<ProgramTransitionPublication> free_next;
    free_next.reserve(4);
    for (int i = 0; i < 4; ++i) {
        free_next.push_back(mv3::next_pub(free_init[static_cast<std::size_t>(i)], 30 + i));
    }
    std::atomic<bool> ready{false};
    for (int i = 0; i < 4; ++i) {
        free_futs.push_back(std::async(std::launch::async, [&, i]() -> std::optional<std::string> {
            while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
            const std::size_t idx = static_cast<std::size_t>(i);
            const auto        pub_res =
                store.compare_publish_sync(mv3::kOwner, free_init[idx].journal_record.id, 1, free_next[idx]);
            if (pub_res != ProgramTransitionPublishResult::Published) return std::nullopt;
            const auto loaded = store.load_sync(mv3::kOwner, "pool-free-" + std::to_string(i));
            if (!loaded) return std::nullopt;
            return loaded->journal_head();
        }));
    }
    ready.store(true, std::memory_order_release);

    for (int i = 0; i < 4; ++i) {
        const auto head = free_futs[static_cast<std::size_t>(i)].get();
        ASSERT_TRUE(head.has_value()) << "free worker " << i << " did not finish before holder commit";
        EXPECT_EQ(*head, free_next[static_cast<std::size_t>(i)].journal_record.id);
    }
    EXPECT_GE(PostgresStoreTestAccess::open_pool_connections(store), 2U);

    (void)exec_pg(holder.get(), "COMMIT");
    holder_guard.active = false;
    EXPECT_EQ(worker0.get(), ProgramTransitionPublishResult::Published);
    EXPECT_EQ(store.late_lock_count(), 0U);
    const auto blocked_latest = store.latest_sync(mv3::kOwner, "pool-blocked");
    ASSERT_TRUE(blocked_latest.has_value());
    EXPECT_EQ(blocked_latest->id, blocked_next.journal_record.id);
}

TEST_F(PostgresV3StoreDbTest, SingleStoreHighConcurrencyMixedWorkloadPreservesInvariantsWithZeroDeadlocks) {
    PostgreSQLProgramTransitionStore store(role_url(url_, "pool-stress"), v3_store_options());

    const json handoff{{"step", "pool-stress-replace"}};
    auto       parent_init = mv3::first_pub("stress-parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent_init);
    auto fork_src_init = mv3::first_pub("fork-src", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(fork_src_init);
    auto fork_src_int = mv3::interrupted_effect_pub(fork_src_init, 15);
    mv3::attach_same_generation_lineage(fork_src_int, *fork_src_init.run_lineage);
    auto rep_p1 = mv3::first_pub("rep-p1", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(rep_p1);
    auto rep_p2 = mv3::next_pub(rep_p1, 20);
    rep_p2.commands = {make_pg_checkpoint_entry(1, false, handoff)};
    mv3::attach_same_generation_lineage(rep_p2, *rep_p1.run_lineage);
    const auto rep_ckpt = make_pg_checkpoint_entry(2, true, handoff);
    auto       rep_p3   = mv3::next_pub(rep_p2, 25);
    rep_p3.commands     = {rep_ckpt};
    mv3::attach_same_generation_lineage(rep_p3, *rep_p2.run_lineage);

    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, parent_init), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, fork_src_init),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, fork_src_init.journal_record.id, 1, fork_src_int),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, rep_p1), ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, rep_p1.journal_record.id, 1, rep_p2),
              ProgramTransitionPublishResult::Published);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, rep_p2.journal_record.id, 1, rep_p3),
              ProgramTransitionPublishResult::Published);

    auto build_fork = [&](const ProgramRunRecord& src_run, const ProgramRunLineage& src_lin,
                          const std::string& fork_id, std::int64_t ts) {
        const auto grant = mv3::leaf_grant();
        auto       rem   = src_lin.remaining_budget();
        rem.wall_time_ms -= grant.wall_time_ms;
        rem.model_tokens -= grant.model_tokens;
        rem.monetary_microunits -= grant.monetary_microunits;
        rem.max_program_operations -= grant.max_program_operations;
        rem.max_core_steps -= grant.max_core_steps;
        rem.max_dynamic_compiles -= grant.max_dynamic_compiles;
        rem.max_child_depth -= grant.max_child_depth;
        rem.max_total_children -= grant.max_total_children;
        const auto receipt =
            ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                         mv3::kOwner, src_run.run_id(), src_run.program_version_id(), "checkpoint-1",
                                         src_run.program_version_id(), ForkCompatibilityStatus::Compatible, {}})
                .with_initial_resume_binding(std::string("effect-call"), json{{"result", "recorded"}});
        auto fork = mv3::with_run_data(mv3::first_pub(fork_id, grant, ts), [&](ProgramRunRecordData& d) {
            d.fork_receipt                   = receipt;
            d.fork_source_run_id             = src_run.run_id();
            d.fork_source_program_version_id = src_run.program_version_id();
            d.fork_source_checkpoint_id      = "checkpoint-1";
            d.pending_effect =
                mv3::pending_effect().submit("effect-call", "effect-one", json{{"result", "recorded"}}, ts).value;
        });
        fork.migration_plan = MigrationPlan::create(
            MigrationPlanData{src_run.program_version_id(), fork.run_record.program_version_id(), mv3::kOwner,
                              MigrationCompatibility::ForkCompatible, {}, {}, {}});
        mv3::attach_initial_lineage(fork);
        fork.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            mv3::kOwner, src_lin.lineage_id(), src_lin.root_run_id(), src_lin.active_generation(),
            src_lin.active_generation_id(), src_lin.active_run_record_id(), src_lin.active_journal_head(), rem,
            src_lin.inflight_reservation(), src_lin.id(), src_lin.created_at_ms(), ts,
            src_lin.committed_descendant_budget()});
        return fork;
    };

    std::atomic<bool>        ready{false};
    std::vector<std::string> errors;
    std::mutex               err_mu;
    const auto               record_err = [&](const std::string& msg) {
        std::lock_guard g(err_mu);
        errors.push_back(msg);
    };

    auto run_worker = [&](int id, auto fn) {
        return std::async(std::launch::async, [&, id, f = std::move(fn)] {
            while (!ready.load(std::memory_order_acquire)) std::this_thread::yield();
            try {
                f();
            } catch (const std::exception& e) {
                record_err("worker " + std::to_string(id) + ": " + e.what());
            }
        });
    };

    std::vector<std::future<void>> futs;
    // Worker 0: spawns children + completes them under "stress-parent".
    futs.push_back(run_worker(0, [&] {
        std::uint64_t parent_fence = 1;
        for (int i = 0; i < 4; ++i) {
            const std::string cid = "stress-kid-a-" + std::to_string(i);
            auto              ch  = mv3::first_pub(cid, mv3::child_grant(), 20 + i, "stress-parent", 1);
            const auto        row =
                mv3::child_record(cid, mv3::child_grant(), "stress-parent", 1, ProgramChildState::Dispatched);
            ProgramTransitionPublishResult r1 = ProgramTransitionPublishResult::Conflict;
            for (int attempt = 0; attempt < 2; ++attempt) {
                ch.child_relations        = ProgramChildRelationPart{};
                ch.child_relations->spawn = ProgramChildRelationSpawn{"stress-parent", parent_fence, row};
                r1                        = store.compare_publish_sync(mv3::kOwner, {}, 1, ch);
                if (r1 == ProgramTransitionPublishResult::Published) break;
                if (const auto parent = store.load_sync(mv3::kOwner, "stress-parent")) {
                    parent_fence = parent->continuation().fence;
                }
            }
            if (r1 == ProgramTransitionPublishResult::Published) {
                auto end  = mv3::terminal_pub(ch, 40 + i);
                auto done = row;
                done.state           = ProgramChildState::Completed;
                done.terminal_result = end.run_record.terminal_result();
                for (int attempt = 0; attempt < 2; ++attempt) {
                    end.child_relations             = ProgramChildRelationPart{};
                    end.child_relations->completion =
                        ProgramChildRelationCompletion{"stress-parent", parent_fence, std::nullopt, done};
                    if (store.compare_publish_sync(mv3::kOwner, ch.journal_record.id, 1, end) ==
                        ProgramTransitionPublishResult::Published) {
                        break;
                    }
                    if (const auto parent = store.load_sync(mv3::kOwner, "stress-parent")) {
                        parent_fence = parent->continuation().fence;
                    }
                }
            }
        }
    }));
    // Worker 1: standalone relation insert/update on "stress-parent".
    futs.push_back(run_worker(1, [&] {
        std::uint64_t fence = 1;
        for (int i = 0; i < 4; ++i) {
            const std::string cid = "stress-kid-b-" + std::to_string(i);
            for (int attempt = 0; attempt < 2; ++attempt) {
                const auto outcome = store.insert_child_relation_sync(
                    mv3::kOwner, "stress-parent", fence,
                    mv3::child_record(cid, mv3::leaf_grant(), "stress-parent", 1, ProgramChildState::Publishing));
                if (outcome.status == ProgramChildRelationStatus::Applied) break;
                if (const auto parent = store.load_sync(mv3::kOwner, "stress-parent")) {
                    fence = parent->continuation().fence;
                }
            }
            for (int attempt = 0; attempt < 2; ++attempt) {
                const auto outcome = store.update_child_relation_sync(
                    mv3::kOwner, "stress-parent", fence, std::nullopt,
                    mv3::child_record(cid, mv3::leaf_grant(), "stress-parent", 1, ProgramChildState::Dispatched));
                if (outcome.status == ProgramChildRelationStatus::Applied) break;
                if (const auto parent = store.load_sync(mv3::kOwner, "stress-parent")) {
                    fence = parent->continuation().fence;
                }
            }
        }
    }));
    // Worker 2: spends budget on "stress-parent" and competes on takeover.
    futs.push_back(run_worker(2, [&] {
        auto cur = parent_init;
        for (int i = 0; i < 4; ++i) {
            auto next = mv3::next_pub(cur, 50 + i);
            if (const auto lin = store.load_lineage_sync(mv3::kOwner, parent_init.run_lineage->lineage_id())) {
                mv3::attach_same_generation_lineage(next, *lin);
            }
            if (store.compare_publish_sync(mv3::kOwner, cur.journal_record.id, 1, next) ==
                ProgramTransitionPublishResult::Published) {
                cur = std::move(next);
            }
            (void)store.compare_publish_takeover_sync(mv3::kOwner, "stress-parent", cur.journal_record.id, 1);
        }
    }));
    // Worker 3: replaces "rep-p1" -> "rep-p2" + attempts fork from "fork-src".
    futs.push_back(run_worker(3, [&] {
        const auto gen2_budget = program_replacement_remaining_budget(rep_p3.run_record, *rep_p3.run_lineage, 30);
        auto       gen2_pub    = mv3::with_run_data(mv3::first_pub("rep-p2", gen2_budget, 30), [&](ProgramRunRecordData& d) {
            d.logical_run_id   = "rep-p1";
            d.invocation.input = json{{"handoff", handoff}, {"previous_run_id", "rep-p1"}};
        });
        const auto& prev_lin = *rep_p3.run_lineage;
        const auto& prev_gen = *rep_p1.run_generation;
        const auto& src_run  = rep_p3.run_record;
        const auto& tgt_run  = gen2_pub.run_record;
        const auto  next_gen = prev_lin.active_generation() + 1;
        ProgramReplacementReceipt rep(ProgramReplacementReceiptData{
            src_run.owner_scope(), prev_lin.lineage_id(), prev_gen.generation(), prev_gen.id(), prev_lin.id(),
            src_run.run_id(), src_run.id(), src_run.journal_head(), src_run.program_version_id(), src_run.bundle_id(),
            rep_ckpt.coordinate_id(), rep_ckpt.id(), program_replacement_handoff_identity(handoff), next_gen,
            tgt_run.run_id(), tgt_run.program_version_id(), tgt_run.bundle_id(),
            program_replacement_input_identity(tgt_run.invocation().input), tgt_run.invocation().canonical_identity(),
            tgt_run.binding_fingerprint(), tgt_run.id(), gen2_pub.journal_record.id});
        auto generation = ProgramRunGeneration::create(ProgramRunGenerationData{
            tgt_run.owner_scope(), prev_lin.lineage_id(), next_gen, tgt_run.run_id(), tgt_run.program_version_id(),
            tgt_run.bundle_id(), tgt_run.id(), gen2_pub.journal_record.id, prev_gen.id(), tgt_run.created_at_ms(),
            tgt_run.child_depth(), std::move(rep)});
        gen2_pub.run_lineage = ProgramRunLineage::create(ProgramRunLineageData{
            prev_lin.owner_scope(), prev_lin.lineage_id(), prev_lin.root_run_id(), generation.generation(),
            generation.id(), tgt_run.id(), gen2_pub.journal_record.id, gen2_pub.journal_record.remaining_budget,
            gen2_pub.journal_record.inflight_reservation, prev_lin.id(), prev_lin.created_at_ms(),
            tgt_run.updated_at_ms(), prev_lin.committed_descendant_budget()});
        gen2_pub.run_generation = std::move(generation);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, gen2_pub), ProgramTransitionPublishResult::Published);

        for (int i = 0; i < 3; ++i) {
            if (const auto flin = store.load_lineage_sync(mv3::kOwner, fork_src_init.run_lineage->lineage_id())) {
                if (const auto frun = store.load_sync(mv3::kOwner, "fork-src")) {
                    if (flin->remaining_budget().wall_time_ms >= mv3::leaf_grant().wall_time_ms &&
                        flin->remaining_budget().model_tokens >= mv3::leaf_grant().model_tokens &&
                        flin->remaining_budget().max_total_children >= mv3::leaf_grant().max_total_children) {
                        const auto fpub = build_fork(*frun, *flin, "fork-w3-" + std::to_string(i), 30 + i);
                        (void)store.compare_publish_sync(mv3::kOwner, {}, 1, fpub);
                    }
                }
            }
        }
    }));
    // Worker 4: forks from "fork-src" concurrently with Worker 3 & Worker 5.
    futs.push_back(run_worker(4, [&] {
        for (int i = 0; i < 4; ++i) {
            if (const auto flin = store.load_lineage_sync(mv3::kOwner, fork_src_init.run_lineage->lineage_id())) {
                if (const auto frun = store.load_sync(mv3::kOwner, "fork-src")) {
                    if (flin->remaining_budget().wall_time_ms >= mv3::leaf_grant().wall_time_ms &&
                        flin->remaining_budget().model_tokens >= mv3::leaf_grant().model_tokens &&
                        flin->remaining_budget().max_total_children >= mv3::leaf_grant().max_total_children) {
                        const auto fpub = build_fork(*frun, *flin, "fork-w4-" + std::to_string(i), 40 + i);
                        (void)store.compare_publish_sync(mv3::kOwner, {}, 1, fpub);
                    }
                }
            }
        }
    }));
    // Worker 5: concurrent readers + takeovers on fork-src & stress-parent.
    futs.push_back(run_worker(5, [&] {
        for (int i = 0; i < 6; ++i) {
            (void)store.load_sync(mv3::kOwner, "stress-parent");
            (void)store.load_lineage_sync(mv3::kOwner, parent_init.run_lineage->lineage_id());
            (void)store.load_child_relations_sync(mv3::kOwner, "stress-parent", false);
            if (const auto h = store.latest_sync(mv3::kOwner, "fork-src")) {
                (void)store.compare_publish_takeover_sync(mv3::kOwner, "fork-src", h->id, 1);
            }
        }
    }));
    // Workers 6 & 7: independent runs sharing the same owner_scope & store instance.
    std::array<std::array<std::string, 4>, 2> expected_indep_heads{};
    for (int w = 0; w < 2; ++w) {
        const int worker_id = 6 + w;
        futs.push_back(run_worker(worker_id, [&, w, worker_id] {
            for (int i = 0; i < 4; ++i) {
                const std::string rid = "pool-indep-" + std::to_string(worker_id) + "-" + std::to_string(i);
                const auto        p0  = mv3::first_pub(rid, mv3::solo_budget(), 60 + w * 10 + i);
                EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, p0), ProgramTransitionPublishResult::Published);
                const auto p1 = mv3::next_pub(p0, 90 + w * 10 + i);
                EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, p0.journal_record.id, 1, p1),
                          ProgramTransitionPublishResult::Published);
                expected_indep_heads[static_cast<std::size_t>(w)][static_cast<std::size_t>(i)] = p1.journal_record.id;
                const auto loaded = store.load_sync(mv3::kOwner, rid);
                EXPECT_TRUE(loaded.has_value());
                if (loaded) EXPECT_EQ(loaded->journal_head(), p1.journal_record.id);
            }
        }));
    }

    ready.store(true, std::memory_order_release);
    for (auto& f : futs) f.get();
    EXPECT_TRUE(errors.empty()) << [&] {
        std::string all;
        for (const auto& e : errors) all += e + "\n";
        return all;
    }();
    EXPECT_EQ(store.late_lock_count(), 0U);
    EXPECT_GE(PostgresStoreTestAccess::open_pool_connections(store), 2U);
    EXPECT_TRUE(store.load_sync(mv3::kOwner, "stress-parent").has_value());
    EXPECT_TRUE(store.load_sync(mv3::kOwner, "rep-p2").has_value());
    EXPECT_FALSE(store.load_child_relations_sync(mv3::kOwner, "stress-parent", false).empty());
    for (int w = 0; w < 2; ++w) {
        for (int i = 0; i < 4; ++i) {
            const std::string rid = "pool-indep-" + std::to_string(6 + w) + "-" + std::to_string(i);
            const auto        loaded = store.load_sync(mv3::kOwner, rid);
            ASSERT_TRUE(loaded.has_value()) << rid;
            EXPECT_EQ(loaded->journal_head(),
                      expected_indep_heads[static_cast<std::size_t>(w)][static_cast<std::size_t>(i)]);
        }
    }
}

TEST_F(PostgresV3StoreDbTest, ReconfigureV3CodecPreservesPrimarySlotScopeStats) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(8);
    (void)publish_run(b, "reconf-stats-1", 4);
    (void)publish_run(b, "reconf-stats-2", 4);

    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    ASSERT_TRUE(store.latest_sync(mv3::kOwner, "reconf-stats-1").has_value());
    ASSERT_TRUE(store.latest_sync(mv3::kOwner, "reconf-stats-1").has_value());
    const auto before_scope    = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto before_counters = PostgresStoreTestAccess::store_counters(store);
    ASSERT_GT(before_scope.checks, 0U);
    ASSERT_GT(before_scope.kept, 0U);

    PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));
    const auto after_reconf_scope    = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto after_reconf_counters = PostgresStoreTestAccess::store_counters(store);
    EXPECT_EQ(after_reconf_scope.checks, before_scope.checks);
    EXPECT_EQ(after_reconf_scope.kept, before_scope.kept);
    EXPECT_EQ(after_reconf_scope.cold, before_scope.cold);
    EXPECT_GE(after_reconf_counters.scopes.checks, before_counters.scopes.checks);
    EXPECT_GE(after_reconf_counters.wire.statements, before_counters.wire.statements);

    ASSERT_TRUE(store.latest_sync(mv3::kOwner, "reconf-stats-2").has_value());
    const auto after_read_scope    = PostgresStoreTestAccess::v3_scope_stats(store);
    const auto after_read_counters = PostgresStoreTestAccess::store_counters(store);
    EXPECT_GT(after_read_scope.checks, after_reconf_scope.checks);
    EXPECT_GE(after_read_scope.kept, before_scope.kept);
    EXPECT_GE(after_read_counters.scopes.checks, after_read_scope.checks);
}

void attach_initial_lineage_with_depth(ProgramTransitionPublication& publication) {
    const auto& run        = publication.run_record;
    const auto  lineage_id = program_run_lineage_id(run.owner_scope(), run.run_id());
    auto        generation = ProgramRunGeneration::create(ProgramRunGenerationData{
        run.owner_scope(), lineage_id, 1, run.run_id(), run.program_version_id(), run.bundle_id(), run.id(),
        run.journal_head(), std::nullopt, run.created_at_ms(), run.child_depth()});
    auto lineage = ProgramRunLineage::create(ProgramRunLineageData{
        run.owner_scope(), lineage_id, run.run_id(), 1, generation.id(), run.id(), run.journal_head(),
        publication.journal_record.remaining_budget, publication.journal_record.inflight_reservation, std::nullopt,
        run.created_at_ms(), run.updated_at_ms()});
    publication.run_generation = std::move(generation);
    publication.run_lineage    = std::move(lineage);
}

class PostgresV3StoreFaultDbTest : public PostgresV3WriterDbTest, public ::testing::WithParamInterface<bool> {};

TEST_P(PostgresV3StoreFaultDbTest, AllTenV3FaultPointsRollbackWithoutPartialStateAndRecoverOnRetry) {
    const bool use_pipeline = GetParam();
    auto       opts         = v3_store_options();
    opts.use_pipeline       = use_pipeline;
    PostgreSQLProgramTransitionStore store(url_, opts);

    auto       parent       = mv3::first_pub("parent", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(parent);
    const auto d            = postgres_dialect(conn());
    const auto empty_layout = logical_layout(d);

    const std::array<ProgramTransitionFaultPoint, 8> parent_points = {
        ProgramTransitionFaultPoint::AfterValidate,
        ProgramTransitionFaultPoint::AfterEncode,
        ProgramTransitionFaultPoint::AfterRunSegment,
        ProgramTransitionFaultPoint::AfterLineageSegment,
        ProgramTransitionFaultPoint::AfterIndexRows,
        ProgramTransitionFaultPoint::AfterRunRefMove,
        ProgramTransitionFaultPoint::AfterLineageRefMove,
        ProgramTransitionFaultPoint::BeforeCommit,
    };
    for (const auto point : parent_points) {
        SCOPED_TRACE(static_cast<int>(point));
        PostgresStoreTestAccess::arm_v3_fault(store, point);
        EXPECT_TRUE(PostgresStoreTestAccess::has_armed_v3_fault(store));
        try {
            (void)store.compare_publish_sync(mv3::kOwner, {}, 1, parent);
            FAIL() << "expected ProgramTransitionInjectedFault";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), point);
        }
        EXPECT_FALSE(PostgresStoreTestAccess::has_armed_v3_fault(store));
        EXPECT_EQ(logical_layout(d), empty_layout);
        EXPECT_FALSE(store.load_sync(mv3::kOwner, "parent").has_value());
    }

    // Unreached step stays armed after a committed write, and refused writes do not consume an armed fault.
    PostgresStoreTestAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRelationSegment);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(PostgresStoreTestAccess::has_armed_v3_fault(store));
    PostgresStoreTestAccess::clear_v3_faults(store);
    EXPECT_FALSE(PostgresStoreTestAccess::has_armed_v3_fault(store));

    PostgresStoreTestAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRunSegment);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, "sha256:" + std::string(64, '9'), 1, mv3::next_pub(parent, 15)),
              ProgramTransitionPublishResult::Conflict);
    EXPECT_TRUE(PostgresStoreTestAccess::has_armed_v3_fault(store));
    PostgresStoreTestAccess::clear_v3_faults(store);

    // Child spawn publication exercises all 10 v3 fault boundaries.
    auto child = mv3::first_pub("child-1", mv3::child_grant(), 20, "parent", 1);
    attach_initial_lineage_with_depth(child);
    child.child_relations        = ProgramChildRelationPart{};
    child.child_relations->spawn = ProgramChildRelationSpawn{
        "parent", 1, mv3::child_record("child-1", mv3::child_grant(), "parent", 1, ProgramChildState::Dispatched)};
    const std::string after_parent_layout = logical_layout(d);

    const std::array<ProgramTransitionFaultPoint, 10> spawn_points = {
        ProgramTransitionFaultPoint::AfterValidate,
        ProgramTransitionFaultPoint::AfterEncode,
        ProgramTransitionFaultPoint::AfterRunSegment,
        ProgramTransitionFaultPoint::AfterLineageSegment,
        ProgramTransitionFaultPoint::AfterRelationSegment,
        ProgramTransitionFaultPoint::AfterIndexRows,
        ProgramTransitionFaultPoint::AfterRunRefMove,
        ProgramTransitionFaultPoint::AfterLineageRefMove,
        ProgramTransitionFaultPoint::AfterRelationRefMove,
        ProgramTransitionFaultPoint::BeforeCommit,
    };
    for (const auto point : spawn_points) {
        SCOPED_TRACE(static_cast<int>(point));
        PostgresStoreTestAccess::arm_v3_fault(store, point);
        try {
            (void)store.compare_publish_sync(mv3::kOwner, {}, 1, child);
            FAIL() << "expected ProgramTransitionInjectedFault on spawn";
        } catch (const ProgramTransitionInjectedFault& err) {
            EXPECT_EQ(err.point(), point);
        }
        EXPECT_FALSE(PostgresStoreTestAccess::has_armed_v3_fault(store));
        EXPECT_EQ(logical_layout(d), after_parent_layout);
    }
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, child), ProgramTransitionPublishResult::Published);

    // Faults on effect index publication, standalone relation insert, and takeover roll back cleanly and retry.
    auto parent_eff = mv3::interrupted_effect_pub(parent);
    mv3::attach_same_generation_lineage(parent_eff, *parent.run_lineage);
    const std::string before_eff_layout = logical_layout(d);
    PostgresStoreTestAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterIndexRows);
    EXPECT_THROW((void)store.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, parent_eff),
                 ProgramTransitionInjectedFault);
    EXPECT_EQ(logical_layout(d), before_eff_layout);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, parent_eff),
              ProgramTransitionPublishResult::Published);

    const auto        rel_x             = mv3::child_record("x-rel", mv3::leaf_grant(), "child-1", 2, ProgramChildState::Publishing);
    const std::string before_rel_layout = logical_layout(d);
    PostgresStoreTestAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRelationRefMove);
    EXPECT_THROW((void)store.insert_child_relation_sync(mv3::kOwner, "child-1", 1, rel_x),
                 ProgramTransitionInjectedFault);
    EXPECT_EQ(logical_layout(d), before_rel_layout);
    ASSERT_EQ(store.insert_child_relation_sync(mv3::kOwner, "child-1", 1, rel_x).status,
              ProgramChildRelationStatus::Applied);

    const std::string before_tk_layout = logical_layout(d);
    PostgresStoreTestAccess::arm_v3_fault(store, ProgramTransitionFaultPoint::AfterRunRefMove);
    EXPECT_THROW((void)store.compare_publish_takeover_sync(mv3::kOwner, "parent", parent_eff.journal_record.id, 1),
                 ProgramTransitionInjectedFault);
    EXPECT_EQ(logical_layout(d), before_tk_layout);
    ASSERT_EQ(store.compare_publish_takeover_sync(mv3::kOwner, "parent", parent_eff.journal_record.id, 1),
              ProgramTransitionPublishResult::Published);
}

TEST_F(PostgresV3StoreDbTest, MultiMemberBatchCoalescesSharedParentRelationsAndPreservesMixedMemberVerdicts) {
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    EXPECT_TRUE(PostgresStoreTestAccess::supports_runtime_batching(store));

    const auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);

    const auto make_child_spawn = [&](const std::string& child_id, std::int64_t ts) {
        auto pub = mv3::first_pub(child_id, mv3::leaf_grant(), ts, "parent", 1);
        pub.child_relations       = ProgramChildRelationPart{};
        pub.child_relations->spawn = ProgramChildRelationSpawn{
            "parent", 1, mv3::child_record(child_id, mv3::leaf_grant(), "parent", 1, ProgramChildState::Dispatched)};
        return pub;
    };

    const auto p1 = make_child_spawn("child-1", 20);
    const auto p2 = make_child_spawn("child-2", 21);
    const auto p3 = make_child_spawn("child-3", 22);
    const auto p4_bad = make_child_spawn("child-bad", 23);
    const auto p5 = make_child_spawn("child-5", 24);

    std::vector<ProgramPublicationCall> batch1;
    batch1.push_back({std::string(mv3::kOwner), "", 1, p1, std::nullopt, std::nullopt});
    batch1.push_back({std::string(mv3::kOwner), "", 1, p2, std::nullopt, std::nullopt});
    batch1.push_back({std::string(mv3::kOwner), "", 1, p3, std::nullopt, std::nullopt});
    batch1.push_back({std::string(mv3::kOwner), "wrong-head", 1, p4_bad, std::nullopt, std::nullopt});
    batch1.push_back({std::string(mv3::kOwner), "", 1, p5, std::nullopt, std::nullopt});

    const auto res1 = store.compare_publish_batch_sync(batch1);
    ASSERT_EQ(res1.size(), 5U);
    EXPECT_EQ(res1[0].result, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(res1[1].result, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(res1[2].result, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(res1[3].result, ProgramTransitionPublishResult::Conflict);
    EXPECT_EQ(res1[4].result, ProgramTransitionPublishResult::Published);
    for (const auto& m : res1) EXPECT_EQ(m.error, nullptr);

    // Retry already-published child-2 alongside new child-6 in one batch: AlreadyPresent + Published.
    const auto p6 = make_child_spawn("child-6", 25);
    std::vector<ProgramPublicationCall> batch2;
    batch2.push_back({std::string(mv3::kOwner), "", 1, p2, std::nullopt, std::nullopt});
    batch2.push_back({std::string(mv3::kOwner), "", 1, p6, std::nullopt, std::nullopt});
    const auto res2 = store.compare_publish_batch_sync(batch2);
    ASSERT_EQ(res2.size(), 2U);
    EXPECT_EQ(res2[0].result, ProgramTransitionPublishResult::AlreadyPresent);
    EXPECT_EQ(res2[1].result, ProgramTransitionPublishResult::Published);

    const auto children = store.load_child_relations_sync(mv3::kOwner, "parent", false);
    ASSERT_EQ(children.size(), 5U);
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "child-bad").has_value());
    EXPECT_NO_THROW(store.verify_stored_history_sync(mv3::kOwner, "child-1"));
    EXPECT_NO_THROW(store.verify_stored_history_sync(mv3::kOwner, "child-6"));

    // Mixed owner scopes fall back cleanly and still publish every member.
    std::vector<ProgramPublicationCall> mixed;
    mixed.push_back({std::string(mv3::kOwner), "", 1, mv3::first_pub("mix-a", mv3::solo_budget(), 30),
                     std::nullopt, std::nullopt});
    auto mix_b = mv3::with_run_data(mv3::first_pub("mix-b", mv3::solo_budget(), 31), [](ProgramRunRecordData& d) {
        d.owner_scope            = "owner-other";
        d.invocation.owner_scope = "owner-other";
    });
    mixed.push_back({"owner-other", "", 1, std::move(mix_b), std::nullopt, std::nullopt});
    const auto res_mixed = store.compare_publish_batch_sync(mixed);
    ASSERT_EQ(res_mixed.size(), 2U);
    EXPECT_EQ(res_mixed[0].result, ProgramTransitionPublishResult::Published);
    EXPECT_EQ(res_mixed[1].result, ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(store.load_sync("owner-other", "mix-b").has_value());
}

TEST_F(PostgresV3StoreDbTest, MultiMemberBatchEliminatesIntraBatchColdFramesAndIsolatesRollback) {
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PostgresStoreTestAccess::reconfigure_v3_codec(store, mv3::config_with_k(2));

    const auto parent = mv3::first_pub("parent", mv3::parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);

    const auto make_child_spawn = [&](const std::string& child_id, std::int64_t ts) {
        auto pub                   = mv3::first_pub(child_id, mv3::leaf_grant(), ts, "parent", 1);
        pub.child_relations        = ProgramChildRelationPart{};
        pub.child_relations->spawn = ProgramChildRelationSpawn{
            "parent", 1, mv3::child_record(child_id, mv3::leaf_grant(), "parent", 1, ProgramChildState::Dispatched)};
        return pub;
    };

    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, "", 1, make_child_spawn("seed-child", 15)),
              ProgramTransitionPublishResult::Published);

    const auto before = PostgresStoreTestAccess::store_counters(store).scopes;

    std::vector<ProgramPublicationCall> batch1;
    for (int idx = 1; idx <= 6; ++idx) {
        batch1.push_back({std::string(mv3::kOwner), "", 1,
                          make_child_spawn("child-" + std::to_string(idx), 20 + idx), std::nullopt, std::nullopt});
    }
    const auto res1 = PostgresStoreTestAccess::try_compare_publish_batch(store, batch1);
    ASSERT_TRUE(res1.has_value());
    ASSERT_EQ(res1->size(), 6U);
    for (const auto& m : *res1) {
        EXPECT_EQ(m.error, nullptr);
        EXPECT_EQ(m.result, ProgramTransitionPublishResult::Published);
    }

    const auto after = PostgresStoreTestAccess::store_counters(store).scopes;
    EXPECT_EQ(after.cold, before.cold);
    EXPECT_GT(after.kept, before.kept);

    struct AbortTriggerGuard {
        PGconn* conn = nullptr;
        void    cleanup() noexcept {
            if (!conn) return;
            PGresult* r1 = PQexec(conn, "DROP TRIGGER IF EXISTS ng_abort_batch_rel_ref ON neograph_program_v3_relation_ref");
            PQclear(r1);
            PGresult* r2 = PQexec(conn, "DROP FUNCTION IF EXISTS pg_abort_batch_rel_ref()");
            PQclear(r2);
            conn = nullptr;
        }
        ~AbortTriggerGuard() { cleanup(); }
    };
    {
        AbortTriggerGuard trigger_guard{conn()};
        exec_pg(conn(),
                "CREATE OR REPLACE FUNCTION pg_abort_batch_rel_ref() RETURNS trigger LANGUAGE plpgsql AS $$ "
                "BEGIN RAISE EXCEPTION 'injected batch abort' USING ERRCODE = 'P0001'; END; $$");
        exec_pg(conn(),
                "CREATE TRIGGER ng_abort_batch_rel_ref BEFORE UPDATE ON neograph_program_v3_relation_ref "
                "FOR EACH ROW EXECUTE FUNCTION pg_abort_batch_rel_ref()");

        std::vector<ProgramPublicationCall> failing_batch;
        failing_batch.push_back({std::string(mv3::kOwner), "", 1, make_child_spawn("child-7", 40),
                                 std::nullopt, std::nullopt});
        failing_batch.push_back({std::string(mv3::kOwner), "", 1, make_child_spawn("child-8", 41),
                                 std::nullopt, std::nullopt});
        const auto res_fail = PostgresStoreTestAccess::try_compare_publish_batch(store, failing_batch);
        EXPECT_FALSE(res_fail.has_value());
        trigger_guard.cleanup();
    }

    const auto children = store.load_child_relations_sync(mv3::kOwner, "parent", false);
    EXPECT_EQ(children.size(), 7U);
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "child-7").has_value());
    EXPECT_FALSE(store.load_sync(mv3::kOwner, "child-8").has_value());

    const auto before_retry = PostgresStoreTestAccess::store_counters(store).scopes;
    ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, "", 1, make_child_spawn("child-7", 50)),
              ProgramTransitionPublishResult::Published);
    const auto after_retry = PostgresStoreTestAccess::store_counters(store).scopes;
    EXPECT_EQ(after_retry.cold, before_retry.cold);
    EXPECT_GT(after_retry.kept, before_retry.kept);
    EXPECT_NO_THROW(store.verify_stored_history_sync(mv3::kOwner, "child-7"));
}

TEST_F(PostgresV3StoreDbTest, MultiMemberBatchBatchedAbsentReadRefReportsExactCollision) {
    // (a) Direct commit_postgres_batch with >= 2 absent relation-ref checks pins down the exact colliding subject
    // and rolls back PQTRANS_INERROR cleanly so current_tuple inspection does not fail with 25P02.
    {
        PostgresV3Codec codec(conn(), mv3::config_with_k(2));
        const auto      profile_id = codec.write_profile_id();
        ASSERT_TRUE(profile_id.has_value());
        const auto                                env = codec.write_env();
        const std::vector<record_v3::SegmentEntry> seed_entries{
            record_v3::SegmentEntry{3, 1, std::nullopt, std::string("\x80", 1)},
        };
        const auto make_seg = [&](std::uint64_t index_in_frame) {
            return record_v3::encode_segment(*profile_id, index_in_frame, seed_entries, codec.profiles(), env.rules);
        };
        const std::string rel_head_a = "sha256:" + std::string(64, 'a');

        std::uint64_t        own_ord       = 0;
        mv3::RelationSubject rel_absent_1{};
        mv3::RelationSubject rel_colliding{};
        mv3::RelationSubject rel_absent_2{};
        {
            PostgresStage setup(conn(), codec);
            own_ord = setup.owner_ordinal(mv3::kOwner);
            (void)setup.run_ordinal(own_ord, "batch-rel-absent-1");
            (void)setup.run_ordinal(own_ord, "batch-rel-colliding");
            (void)setup.run_ordinal(own_ord, "batch-rel-absent-2");
            rel_absent_1  = setup.relation_subject(own_ord, "batch-rel-absent-1", std::nullopt);
            rel_colliding = setup.relation_subject(own_ord, "batch-rel-colliding", std::nullopt);
            rel_absent_2  = setup.relation_subject(own_ord, "batch-rel-absent-2", std::nullopt);
            setup.append_segment(record_v3::SegmentKey{record_v3::StreamKind::Relation, rel_colliding.ordinal, 1},
                                 make_seg(0));
            setup.move_relation_ref(rel_colliding, std::nullopt, mv3::RelationRef{1, rel_head_a, false});
            const auto committed = commit_postgres_stage(setup);
            ASSERT_TRUE(committed.ok()) << committed.verdict.detail;
        }

        {
            PostgresStage stage2(conn(), codec, PostgresStage::BegunByBatch{});
            stage2.know_owner(mv3::kOwner, own_ord);
            stage2.know_run(own_ord, "batch-rel-colliding", rel_colliding.ordinal);
            stage2.expect_relation_ref(rel_colliding, std::nullopt);

            PostgresStage stage3(conn(), codec, PostgresStage::BegunByBatch{});
            stage3.know_owner(mv3::kOwner, own_ord);
            stage3.know_run(own_ord, "batch-rel-absent-2", rel_absent_2.ordinal);
            stage3.expect_relation_ref(rel_absent_2, std::nullopt);

            PostgresStage stage1(conn(), codec);
            stage1.know_owner(mv3::kOwner, own_ord);
            stage1.know_run(own_ord, "batch-rel-absent-1", rel_absent_1.ordinal);
            stage1.expect_relation_ref(rel_absent_1, std::nullopt);

            const std::array<const PostgresStageState*, 3> stages{&stage1.state(), &stage2.state(), &stage3.state()};
            const auto res = commit_postgres_batch(conn(), stages);
            EXPECT_FALSE(res.ok());
            EXPECT_TRUE(res.concurrent);
            EXPECT_EQ(res.verdict.kind, mv3::VerdictKind::RefMismatch);
            ASSERT_EQ(res.verdict.refs.size(), 1U);
            EXPECT_EQ(res.verdict.refs[0].kind, record_v3::StreamKind::Relation);
            EXPECT_EQ(res.verdict.refs[0].subject, rel_colliding.ordinal);
            EXPECT_FALSE(res.verdict.refs[0].expected.has_value());
            ASSERT_TRUE(res.verdict.refs[0].actual.has_value());
            EXPECT_TRUE(res.verdict.refs[0].presence_differs);
            EXPECT_EQ(res.verdict.refs[0].actual->sequence, 1U);
            EXPECT_EQ(res.verdict.refs[0].actual->head_id, rel_head_a);
            stage1.rollback();
            stage2.rollback();
            stage3.rollback();
        }
        EXPECT_EQ(PQresultStatus(exec_pg(conn(), "SELECT 1").get()), PGRES_TUPLES_OK);
    }

    // (b) Corrupting a stored PG relation segment after a successful batch publish is still detected/rejected
    // rather than masked by BatchKeptOverlay across retries or fresh attempts.
    {
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, v3_store_options());
        const auto                       parent = mv3::first_pub("batch-absent-parent", mv3::parent_budget(), 10);
        ASSERT_EQ(store.compare_publish_sync(mv3::kOwner, "", 1, parent), ProgramTransitionPublishResult::Published);

        const auto make_child_spawn = [&](const std::string& child_id, std::int64_t ts) {
            auto child = mv3::first_pub(child_id, mv3::leaf_grant(), ts, "batch-absent-parent", 1);
            const auto row = mv3::child_record(child_id, mv3::leaf_grant(), "batch-absent-parent", 1,
                                               ProgramChildState::Dispatched);
            child.child_relations        = ProgramChildRelationPart{};
            child.child_relations->spawn = ProgramChildRelationSpawn{"batch-absent-parent", 1, row};
            return child;
        };

        std::vector<ProgramPublicationCall> ok_batch;
        for (int idx = 1; idx <= 3; ++idx) {
            ok_batch.push_back({std::string(mv3::kOwner), "", 1,
                                make_child_spawn("batch-corrupt-child-" + std::to_string(idx), 20 + idx), std::nullopt,
                                std::nullopt});
        }
        const auto ok_res = PostgresStoreTestAccess::try_compare_publish_batch(store, ok_batch);
        ASSERT_TRUE(ok_res.has_value());
        ASSERT_EQ(ok_res->size(), 3U);
        for (const auto& member : *ok_res) {
            ASSERT_FALSE(member.error);
            EXPECT_EQ(member.result, ProgramTransitionPublishResult::Published);
        }

        (void)exec_pg(conn(), "UPDATE " + pg_table("relation_segment") +
                                  " SET body = set_byte(body, length(body) - 1, get_byte(body, length(body) - 1) # 1) "
                                  "WHERE sequence = 2 AND parent_run_ordinal = (SELECT ordinal FROM " +
                                  pg_table("run") + " WHERE run_id = 'batch-absent-parent')");

        std::vector<ProgramPublicationCall> corrupt_batch;
        corrupt_batch.push_back(
            {std::string(mv3::kOwner), "", 1, make_child_spawn("batch-corrupt-child-4", 40), std::nullopt, std::nullopt});
        corrupt_batch.push_back(
            {std::string(mv3::kOwner), "", 1, make_child_spawn("batch-corrupt-child-5", 41), std::nullopt, std::nullopt});

        bool corrupt_rejected = false;
        try {
            const auto corrupt_res = PostgresStoreTestAccess::try_compare_publish_batch(store, corrupt_batch);
            if (corrupt_res.has_value()) {
                for (const auto& member : *corrupt_res) {
                    if (member.error) corrupt_rejected = true;
                }
            }
        } catch (const std::exception&) {
            corrupt_rejected = true;
        }
        EXPECT_TRUE(corrupt_rejected);
        EXPECT_FALSE(store.load_sync(mv3::kOwner, "batch-corrupt-child-4").has_value());
        EXPECT_FALSE(store.load_sync(mv3::kOwner, "batch-corrupt-child-5").has_value());
        EXPECT_THROW((void)store.compare_publish_sync(mv3::kOwner, "", 1, make_child_spawn("batch-corrupt-child-6", 50)),
                     std::exception);
        EXPECT_THROW((void)store.load_child_relations_sync(mv3::kOwner, "batch-absent-parent", false), std::exception);
    }
}

TEST_F(PostgresV3StoreDbTest, PrewarmPreparesAllHotStatementsWithoutPipelineAbort) {
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore store(url_, v3_store_options());
    PGconn* const                    store_conn = PostgresStoreTestAccess::connection_handle(store);
    ASSERT_NE(store_conn, nullptr);
    const auto res = exec_pg(store_conn, "SELECT count(*) FROM pg_prepared_statements WHERE name LIKE 'ng_v3_p_%'");
    ASSERT_EQ(PQresultStatus(res.get()), PGRES_TUPLES_OK);
    ASSERT_EQ(PQntuples(res.get()), 1);
    const auto prepared_count = std::stoll(PQgetvalue(res.get(), 0, 0));
    EXPECT_GE(prepared_count, 101);
}

INSTANTIATE_TEST_SUITE_P(
    Paths, PostgresV3StoreFaultDbTest, ::testing::Values(true, false),
    [](const ::testing::TestParamInfo<bool>& info) { return info.param ? "Pipelined" : "NoPipeline"; });

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

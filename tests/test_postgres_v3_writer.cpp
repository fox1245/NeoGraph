// The writer of the v3 layout in the PostgreSQL store, through a test fixture: every transaction a script's pair of
// in-memory stores commits is planned again against the PostgreSQL layout (its own stage, its own kept frames) and
// written by the PostgreSQL writer, and planned against an SQLite layout and written by the SQLite writer. After every
// write the two databases hold the same rows, compared through what each ordinal stands for (an owner scope, a run id,
// a lineage id), never by value.

#include "fixtures/postgres_v3_mirror.h"

namespace neograph::program::detail::postgres_v3 {
namespace {

TEST_F(PostgresV3WriterDbTest, AWriteIsOneTransactionWhoseStatementsAreCountedFromThePlanShape) {
    PgMirror  mirror(conn(), std::nullopt);
    mv3::Both b(2);
    const auto pc = parent_and_child();
    mv3::step_publish(b, "first publication", pc.parent);
    mv3::step_publish(b, "increment", pc.increment);
    mv3::step_publish(b, "child spawn", pc.child);
    mv3::step_publish(b, "child end", pc.child_end);
    ASSERT_EQ(mirror.records.size(), 4U);
    for (const WriteRecord& record : mirror.records) {
        std::cout << "[postgres-v3-writer] " << record.label << ": " << plan_shape(record.plan)
                  << " statements=" << record.spent.statements << " pipeline_syncs=" << record.spent.pipeline_syncs
                  << " round_trips=" << record.spent.round_trips << "\n";
        EXPECT_EQ(record.spent.round_trips, record.spent.pipeline_syncs);
    }
    // The shapes the four writes have: each moves its own streams, and the child's spawn and end move the parent's set.
    EXPECT_EQ(mirror.records[0].plan.segments.size(), 2U);  // the parent's run and lineage segments
    EXPECT_EQ(mirror.records[2].plan.segments.size(), 2U);  // the child's run segment and the parent's relation segment
    EXPECT_EQ(mirror.records[2].plan.child_rows.size(), 1U);
}

TEST_F(PostgresV3WriterDbTest, ACompareAndSetThatChangesNoRowRefusesTheWholeStageAndLeavesTablesAndKeptFramesAsTheyWere) {
    PgMirror   mirror(conn(), std::nullopt);
    PgConnPtr  other = connect_pg(url_.c_str());
    mv3::Both  b(2);
    const auto pc = parent_and_child();

    const auto zero_row = [](std::string label) {
        Attempt attempt;
        attempt.label                      = std::move(label);
        attempt.options.force_zero_row_cas = true;
        attempt.verdict                    = mv3::VerdictKind::RefMismatch;
        return attempt;
    };
    // A first publication that creates its owner, run and lineage rows, refused: none of them stays.
    mirror.attempts.push_back(zero_row("first publication"));
    mv3::step_publish(b, "first publication", pc.parent);
    mirror.attempts.push_back(zero_row("increment"));
    mv3::step_publish(b, "increment", pc.increment);

    // Another connection moves the run's ref between the plan and the commit.
    auto second = mv3::next_pub(pc.increment, 17);
    mv3::attach_same_generation_lineage(second, *pc.increment.run_lineage);
    {
        const std::string run_ref = pg_table("run_ref");
        Attempt           raced;
        raced.label         = "a ref moved by another connection";
        raced.verdict       = mv3::VerdictKind::RefMismatch;
        raced.before_commit = [&other, run_ref] {
            exec_other(other.get(), "UPDATE " + run_ref + " SET head_id = head_id || '-moved'");
        };
        raced.after = [&other, run_ref] {
            exec_other(other.get(), "UPDATE " + run_ref + " SET head_id = left(head_id, length(head_id) - 6) "
                                    "WHERE head_id LIKE '%-moved'");
        };
        mirror.attempts.push_back(std::move(raced));
    }
    ASSERT_EQ(mv3::step_publish(b, "second increment", second), ProgramTransitionPublishResult::Published);
    EXPECT_TRUE(mirror.attempts.empty()) << "an attempt was left for another write";
    mirror.attempts.push_back(zero_row("child spawn"));
    mv3::step_publish(b, "child spawn", pc.child);

    mirror.attempts.push_back(zero_row("standalone relation insert"));
    mv3::step_relation(b, "standalone insert", mv3::RelationOp::Insert, "parent", 1, std::nullopt,
                       mv3::child_record("x1", mv3::leaf_grant(), "parent", 1, ProgramChildState::Publishing),
                       ProgramChildRelationStatus::Applied);
    mirror.attempts.push_back(zero_row("takeover"));
    mv3::step_takeover(b, "takeover", "parent");
    EXPECT_EQ(mirror.mirrored(), 6U);
}

TEST_F(PostgresV3WriterDbTest, AFaultAtEveryStepAndALostCommitAnswerLeaveNoPartialStateAndNoKeptAdvance) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(2);
    const auto pc = parent_and_child();

    const auto faults = [&](std::initializer_list<PostgresWriteStep> steps) {
        for (const PostgresWriteStep step : steps) {
            Attempt attempt;
            attempt.label           = "fault at step " + std::to_string(static_cast<int>(step));
            attempt.expect          = AttemptOutcome::Throws;
            attempt.options.on_step = [step](PostgresWriteStep at) {
                if (at == step) throw std::runtime_error("injected fault");
            };
            mirror.attempts.push_back(std::move(attempt));
        }
    };
    faults({PostgresWriteStep::AfterRunSegment, PostgresWriteStep::AfterLineageSegment, PostgresWriteStep::AfterIndexRows,
            PostgresWriteStep::AfterRunRefMove, PostgresWriteStep::AfterLineageRefMove, PostgresWriteStep::BeforeCommit});
    mv3::step_publish(b, "first publication", pc.parent);
    faults({PostgresWriteStep::AfterRunSegment, PostgresWriteStep::AfterLineageSegment, PostgresWriteStep::AfterRunRefMove,
            PostgresWriteStep::AfterLineageRefMove, PostgresWriteStep::BeforeCommit});
    mv3::step_publish(b, "increment", pc.increment);
    faults({PostgresWriteStep::AfterRunSegment, PostgresWriteStep::AfterRelationSegment, PostgresWriteStep::AfterIndexRows,
            PostgresWriteStep::AfterRunRefMove, PostgresWriteStep::AfterRelationRefMove, PostgresWriteStep::BeforeCommit});
    mv3::step_publish(b, "child spawn", pc.child);

#ifndef _WIN32
    // The answer to the COMMIT is lost: the socket is shut down right after the statements and the COMMIT were sent.
    Attempt lost;
    lost.label                     = "lost COMMIT answer";
    lost.expect                    = AttemptOutcome::OutcomeUnknown;
    lost.options.after_commit_send = [](int socket) { (void)::shutdown(socket, SHUT_RDWR); };
    mirror.attempts.push_back(std::move(lost));
#endif
    mv3::step_publish(b, "child end", pc.child_end);
    EXPECT_EQ(mirror.mirrored(), 4U);
    for (const bool committed : mirror.lost_commits_committed) {
        std::cout << "[postgres-v3-writer] lost COMMIT answer: the write " << (committed ? "committed" : "did not commit")
                  << "\n";
    }
}

// Ends the server session `pid` from a connection of its own and waits until the server no longer lists it.
void end_backend_from(const std::string& url, int pid) {
    PgConnPtr         c        = connect_pg(url.c_str());
    const std::string pid_text = std::to_string(pid);
    const std::array  params{detail::PgParam::text(pid_text)};
    (void)exec_pg_params(c.get(), "SELECT pg_terminate_backend($1::int4)", params);
    for (;;) {
        const auto res = exec_pg_params(c.get(), "SELECT 1 FROM pg_stat_activity WHERE pid = $1::int4", params);
        if (PQntuples(res.get()) == 0) return;
    }
}

// Without a pipeline the statements go one by one: a connection that ends before the COMMIT is answered leaves the
// outcome unknown to the writer, which says so instead of reporting a statement error.
TEST_F(PostgresV3WriterDbTest, AWriteWithoutAPipelineWhoseSessionEndsBeforeItsCommitIsAnUnknownOutcome) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(2);
    const auto pc = parent_and_child();
    mv3::step_publish(b, "first publication", pc.parent);
    Attempt lost;
    lost.label                = "session ended before the COMMIT, without a pipeline";
    lost.expect               = AttemptOutcome::OutcomeUnknown;
    lost.options.use_pipeline = false;
    const std::string url     = url_;
    PGconn* const     c       = mirror.conn();
    lost.options.on_step      = [url, c](PostgresWriteStep step) {
        if (step == PostgresWriteStep::BeforeCommit) end_backend_from(url, PQbackendPID(c));
    };
    mirror.attempts.push_back(std::move(lost));
    mv3::step_publish(b, "increment", pc.increment);
    ASSERT_EQ(mirror.lost_commits_committed.size(), 1U);
    EXPECT_FALSE(mirror.lost_commits_committed[0]) << "the session ended before the COMMIT was sent";
}

// The plan's reads inside the stage's transaction see one state, whatever another connection commits meanwhile.
TEST_F(PostgresV3WriterDbTest, AStageReadsOneSnapshotWhileAnotherConnectionCommits) {
    PgMirror   mirror(conn(), std::nullopt);
    PgConnPtr  other = connect_pg(url_.c_str());
    mv3::Both  b(2);
    const auto pc = parent_and_child();
    mv3::step_publish(b, "first publication", pc.parent);
    const std::string run_ref = pg_table("run_ref");
    {
        PostgresStage              stage(conn(), mirror.codec());
        const PostgresLayoutSource layout(conn(), mirror.codec().layout_serial(), true);
        const auto                 owner = layout.find_owner(mv3::kOwner);
        ASSERT_TRUE(owner.has_value());
        const auto run = layout.find_run(*owner, "parent");
        ASSERT_TRUE(run.has_value());
        const auto before = layout.run_ref(*run);
        ASSERT_TRUE(before.has_value());
        exec_other(other.get(), "UPDATE " + run_ref + " SET head_id = head_id || '-moved'");
        EXPECT_EQ(layout.run_ref(*run), before) << "a read of the stage saw another connection's commit";
    }
    exec_other(other.get(), "UPDATE " + run_ref + " SET head_id = left(head_id, length(head_id) - 6) "
                            "WHERE head_id LIKE '%-moved'");
}

TEST_F(PostgresV3WriterDbTest, AWriteWithoutAPipelineAndAWriteThatRaisesTheWriteFormatSendTheStatementsOfTheirShape) {
    PgMirror   mirror(conn(), std::nullopt);
    mv3::Both  b(2);
    const auto pc = parent_and_child();
    mirror.write_options.raise_store_write_format = true;
    mv3::step_publish(b, "first publication", pc.parent);
    const auto header = exec_pg(conn(), "SELECT write_format FROM " + std::string(schema::kStoreHeaderTableName));
    ASSERT_EQ(PQntuples(header.get()), 1);
    EXPECT_EQ(std::string(PQgetvalue(header.get(), 0, 0)), std::to_string(schema::kV3WriteFormat));
    mirror.write_options              = PostgresWriteOptions{};
    mirror.write_options.use_pipeline = false;
    mv3::step_publish(b, "increment", pc.increment);
    mv3::step_publish(b, "child spawn", pc.child);
    mv3::step_publish(b, "child end", pc.child_end);
    ASSERT_EQ(mirror.records.size(), 4U);
    for (std::size_t i = 1; i < mirror.records.size(); ++i) {
        EXPECT_EQ(mirror.records[i].spent.pipeline_syncs, 0U) << mirror.records[i].label;
    }
}

TEST_F(PostgresV3WriterDbTest, AKeptFrameIsUsedOnlyAfterEverySegmentItWasBuiltFromComparesEqual) {
    PgMirror   mirror(conn(), std::nullopt);
    PgConnPtr  other = connect_pg(url_.c_str());
    mv3::Both  b(2);
    auto       pub = mv3::first_pub("kept-run", mv3::solo_budget(), 10);
    mv3::step_publish(b, "first publication", pub);
    for (std::int64_t t = 20; t <= 40; t += 10) {
        pub = mv3::next_pub(pub, t);
        mv3::step_publish(b, "increment at " + std::to_string(t), pub);
    }
    // The head is at sequence 4, in the frame that starts at 3: its kept entry is built from segments 1, 3 and 4.
    {
        const auto before = mirror.codec().scope_stats();
        pub               = mv3::next_pub(pub, 50);
        mv3::step_publish(b, "increment from the kept frame", pub);
        const auto after = mirror.codec().scope_stats();
        EXPECT_EQ(after.digest_kept, before.digest_kept + 1) << "the increment was not planned from the kept frame";
        EXPECT_EQ(after.checks, before.checks) << "the increment checked visible entries again";
        EXPECT_GT(after.digest_checks, before.digest_checks);
    }
    // Another connection changes the stream's first segment, outside the head's frame: the kept frame is not used.
    const std::string run_segment = pg_table("run_segment");
    const auto        flip        = [&](int delta) {
        exec_other(other.get(), "UPDATE " + run_segment + " SET body = set_byte(body, 0, (get_byte(body, 0) + " +
                                    std::to_string(delta) + ") % 256) WHERE sequence = 1");
    };
    Attempt changed;
    changed.label                      = "segment 1 changed by another connection";
    changed.expect                     = AttemptOutcome::RefusedOrThrows;
    changed.options.force_zero_row_cas = true;  // a plan made all the same is refused, whatever it holds
    changed.before_plan = [&] { flip(1); };
    changed.after       = [&] { flip(255); };
    changed.check_stats = [](const mv3::ScopeStats& before, const mv3::ScopeStats& after) {
        EXPECT_EQ(after.kept, before.kept) << "a kept frame whose first segment changed was used";
        EXPECT_GT(after.digest_checks, before.digest_checks);
    };
    mirror.attempts.push_back(std::move(changed));
    pub = mv3::next_pub(pub, 60);
    mv3::step_publish(b, "increment after the change was undone", pub);

    // A profile row rewritten in place by another connection: reading the table again drops every kept frame.
    ASSERT_FALSE(mirror.codec().kept_streams().empty());
    const std::string profile_table(schema::kCodecProfileTableName);
    const auto        k          = *b.v3.codec().write_profile().restart_frame_k;
    const auto        profile_id = mirror.codec().write_profile_id();
    ASSERT_TRUE(profile_id.has_value());
    exec_other(other.get(), "UPDATE " + profile_table + " SET restart_frame_k = " + std::to_string(k + 1) +
                                " WHERE profile_id = " + std::to_string(*profile_id));
    exec_pg(conn(), schema::kBeginSql);
    mirror.codec().reload_profiles();
    exec_pg(conn(), schema::kRollbackSql);
    EXPECT_TRUE(mirror.codec().kept_streams().empty()) << "a changed profile definition left kept frames";
    exec_other(other.get(), "UPDATE " + profile_table + " SET restart_frame_k = " + std::to_string(k) +
                                " WHERE profile_id = " + std::to_string(*profile_id));
}

// The shared differential scripts, each at three restart frame sizes, with the declared kept budget and with none.
using DifferentialParam = std::tuple<std::uint64_t, bool, std::size_t>;
class PostgresV3WriterDifferentialDbTest : public PostgresV3WriterDbTest,
                                           public ::testing::WithParamInterface<DifferentialParam> {};

TEST_P(PostgresV3WriterDifferentialDbTest, EveryScriptTransactionWritesTheSameRowsAsTheSqliteWriter) {
    const auto [frame_k, kept, script_index] = GetParam();
    const auto                     scripts   = mv3::differential_scripts();
    const mv3::DifferentialScript& script    = scripts.at(script_index);
    PgMirror mirror(conn(), kept ? std::nullopt : std::optional<mv3::KeptScopeOptions>(mv3::KeptScopeOptions{0}));
    std::unique_ptr<mv3::ScopedSimulatedClock> clock;
    if (script.needs_simulated_clock) clock = std::make_unique<mv3::ScopedSimulatedClock>();
    script.run(frame_k);
    EXPECT_GT(mirror.mirrored(), 0U) << "the script wrote no v3 transaction";
    if (kept) {
        EXPECT_GT(mirror.kept_uses(), 0U) << "no write of the script was planned from a kept frame";
    } else {
        EXPECT_EQ(mirror.kept_uses(), 0U);
    }
}

INSTANTIATE_TEST_SUITE_P(
    Scripts, PostgresV3WriterDifferentialDbTest,
    ::testing::Combine(::testing::Values(1ULL, 2ULL, 8ULL), ::testing::Bool(),
                       ::testing::Range<std::size_t>(0, mv3::differential_scripts().size())),
    [](const ::testing::TestParamInfo<DifferentialParam>& info) {
        return "k" + std::to_string(std::get<0>(info.param)) + (std::get<1>(info.param) ? "_kept_" : "_cold_") +
               std::string(mv3::differential_scripts().at(std::get<2>(info.param)).name);
    });

TEST_F(PostgresV3WriterDbTest, LazySeedingPreservesImmutableFromV2AndRefusesConcurrentAbsentInsert) {
    (void)ensure_v3_schema(conn());
    PostgresV3Codec            codec(conn(), mv3::config_with_k(2));
    const PostgresLayoutSource layout(conn(), codec.layout_serial(), true);
    const std::string          head_a = "sha256:" + std::string(64, 'a');
    const std::string          head_b = "sha256:" + std::string(64, 'b');
    const std::string          head_c = "sha256:" + std::string(64, 'c');

    const auto profile_id = codec.write_profile_id();
    ASSERT_TRUE(profile_id.has_value());
    const auto                           env = codec.write_env();
    const std::vector<rv3::SegmentEntry> seed_entries{
        rv3::SegmentEntry{3, 1, std::nullopt, std::string("\x80", 1)},
    };
    const auto make_seg = [&](std::uint64_t index_in_frame) {
        return rv3::encode_segment(*profile_id, index_in_frame, seed_entries, codec.profiles(), env.rules);
    };

    std::uint64_t own_ord = 0;
    std::uint64_t run_ord = 0;
    {
        PostgresStage stage(conn(), codec);
        own_ord = stage.owner_ordinal(mv3::kOwner);
        run_ord = stage.run_ordinal(own_ord, "w-seed");
        stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 3}, make_seg(0));
        mv3::RunRef next_ref;
        next_ref.sequence = 3;
        next_ref.fence    = 1;
        next_ref.head_id  = head_a;
        next_ref.from_v2  = true;
        stage.move_run_ref(run_ord, std::nullopt, next_ref);
        const auto commit = commit_postgres_stage(stage);
        ASSERT_TRUE(commit.ok()) << commit.verdict.detail;
    }
    EXPECT_EQ(layout.first_sequence(rv3::StreamKind::Run, run_ord), std::optional<std::uint64_t>{3});
    const auto seeded_ref = layout.run_ref(run_ord);
    ASSERT_TRUE(seeded_ref.has_value());
    EXPECT_TRUE(seeded_ref->from_v2);

    // Flipping from_v2 from true to false is refused by StagedLayout validation and by the SQL CAS guard.
    {
        PostgresStage stage(conn(), codec);
        stage.know_owner(mv3::kOwner, own_ord);
        stage.know_run(own_ord, "w-seed", run_ord);
        stage.know_first_sequence(rv3::StreamKind::Run, run_ord, 3);
        stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 4}, make_seg(1));
        mv3::RunRef flipped;
        flipped.sequence = 4;
        flipped.fence    = 1;
        flipped.head_id  = head_b;
        flipped.from_v2  = false;
        stage.move_run_ref(run_ord, mv3::RefTuple{3, 1, head_a}, flipped);
        const auto refused = commit_postgres_stage(stage);
        EXPECT_FALSE(refused.ok());
        EXPECT_EQ(refused.verdict.kind, mv3::VerdictKind::BadRefColumns);
    }
    {
        const auto owner_ord = layout.find_owner(mv3::kOwner);
        ASSERT_TRUE(owner_ord.has_value());
        const std::string o_s = std::to_string(*owner_ord);
        const std::string r_s = std::to_string(run_ord);
        const std::string s4  = "4";
        const std::string s1  = "1";
        const std::string s0  = "0";
        const std::string s3  = "3";
        const auto        res = detail::exec_params_formatted(
            conn(), schema::kUpdateRunRefCasGuardedSql,
            std::array{detail::PgParam::text(o_s), detail::PgParam::text(r_s), detail::PgParam::text(s4),
                       detail::PgParam::text(s1), detail::PgParam::text(head_b), detail::PgParam::null(),
                       detail::PgParam::null(), detail::PgParam::null(), detail::PgParam::text(s0),
                       detail::PgParam::text(s3), detail::PgParam::text(s1), detail::PgParam::text(head_a)});
        ASSERT_EQ(PQresultStatus(res.get()), PGRES_FATAL_ERROR);
        const char* constraint = PQresultErrorField(res.get(), PG_DIAG_CONSTRAINT_NAME);
        EXPECT_EQ(std::string_view(constraint ? constraint : ""), schema::kCasGuardConstraintName);
    }

    // Advancing with from_v2=true preserved succeeds.
    {
        PostgresStage stage(conn(), codec);
        stage.know_owner(mv3::kOwner, own_ord);
        stage.know_run(own_ord, "w-seed", run_ord);
        stage.know_first_sequence(rv3::StreamKind::Run, run_ord, 3);
        stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 4}, make_seg(1));
        mv3::RunRef adv;
        adv.sequence = 4;
        adv.fence    = 1;
        adv.head_id  = head_b;
        adv.from_v2  = true;
        stage.move_run_ref(run_ord, mv3::RefTuple{3, 1, head_a}, adv);
        const auto ok = commit_postgres_stage(stage);
        ASSERT_TRUE(ok.ok()) << ok.verdict.detail;
    }

    // Absent-ref insert racing against an existing ref sets concurrent=true on CAS guard refusal.
    {
        PostgresStage stage(conn(), codec);
        stage.know_owner(mv3::kOwner, own_ord);
        stage.know_run(own_ord, "w-seed", run_ord);
        stage.know_first_sequence(rv3::StreamKind::Run, run_ord, 3);
        stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, run_ord, 5}, make_seg(0));
        mv3::RunRef raced;
        raced.sequence = 5;
        raced.fence    = 1;
        raced.head_id  = head_c;
        raced.from_v2  = true;
        stage.move_run_ref(run_ord, std::nullopt, raced);
        const auto refused = commit_postgres_stage(stage);
        EXPECT_FALSE(refused.ok());
        EXPECT_EQ(refused.verdict.kind, mv3::VerdictKind::RefMismatch);
        EXPECT_TRUE(refused.concurrent);
    }

    // Flipping from_v2 from false to true on an unseeded stream is also refused by StagedLayout validation.
    {
        PostgresStage       stage(conn(), codec);
        const std::uint64_t ord2 = stage.run_ordinal(stage.owner_ordinal(mv3::kOwner), "w-unseeded");
        stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, ord2, 1}, make_seg(0));
        mv3::RunRef initial;
        initial.sequence = 1;
        initial.fence    = 1;
        initial.head_id  = head_a;
        initial.from_v2  = false;
        stage.move_run_ref(ord2, std::nullopt, initial);
        const auto ok = commit_postgres_stage(stage);
        ASSERT_TRUE(ok.ok()) << ok.verdict.detail;

        PostgresStage flip_stage(conn(), codec);
        flip_stage.know_owner(mv3::kOwner, own_ord);
        flip_stage.know_run(own_ord, "w-unseeded", ord2);
        flip_stage.know_from_v2(rv3::StreamKind::Run, ord2, false);
        flip_stage.append_segment(rv3::SegmentKey{rv3::StreamKind::Run, ord2, 2}, make_seg(1));
        mv3::RunRef flipped;
        flipped.sequence = 2;
        flipped.fence    = 1;
        flipped.head_id  = head_b;
        flipped.from_v2  = true;
        flip_stage.move_run_ref(ord2, mv3::RefTuple{1, 1, head_a}, flipped);
        const auto refused = commit_postgres_stage(flip_stage);
        EXPECT_FALSE(refused.ok());
        EXPECT_EQ(refused.verdict.kind, mv3::VerdictKind::BadRefColumns);
    }
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

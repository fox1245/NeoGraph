// The codec's memo of typed command journal entries on the PostgreSQL store that writes the v3 layout. The store keeps
// head content verified by segment digest proofs (`ContentDigestProof`), so reads that walk back past a command-free
// head decode prior command segments; with the memo the join it holds is built once for all of them.

#include "fixtures/postgres_v3_mirror.h"

#include "memory_v3_codec.h"
#include "postgres_v3_source.h"
#include "record_v3_typed.h"

#include <neograph/program/postgres_transition_store.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace neograph::program::detail::postgres_v3 {
namespace {

struct DefaultDecodeMemo {
    bool saved;
    explicit DefaultDecodeMemo(bool enabled) : saved(mv3::MemoryV3Codec::default_decode_memo_for_testing()) {
        mv3::MemoryV3Codec::set_default_decode_memo_for_testing(enabled);
    }
    ~DefaultDecodeMemo() { mv3::MemoryV3Codec::set_default_decode_memo_for_testing(saved); }
    DefaultDecodeMemo(const DefaultDecodeMemo&)            = delete;
    DefaultDecodeMemo& operator=(const DefaultDecodeMemo&) = delete;
};

PostgreSQLProgramTransitionStore::Options v3_options() {
    PostgreSQLProgramTransitionStore::Options options;
    options.write_format = schema::kV3WriteFormat;
    return options;
}

ProgramJavaScriptCommandJournalEntry parent_join(std::size_t children) {
    std::vector<JavaScriptCommand> members;
    for (std::size_t i = 0; i < children; ++i) {
        members.push_back(JavaScriptCommand::spawn("journal:spawn-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, mv3::digest('2'), 1, JavaScriptCommand::join("journal:join", "all", std::move(members)), std::nullopt,
        std::nullopt});
}

class PostgresV3DecodeMemoDbTest : public PostgresV3WriterDbTest {
protected:
    // The typed builds of the parent's join over `reads` reads of the parent's run and command publication heads.
    std::uint64_t join_builds(bool memo, std::size_t children, std::size_t reads) {
        const DefaultDecodeMemo state(memo);
        reset_all_program_tables(conn());
        PostgreSQLProgramTransitionStore store(url_, v3_options());
        const auto parent = mv3::first_pub("par-1", mv3::parent_budget(), 10);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
        auto       joined = mv3::next_pub(parent, 20);
        const auto join   = parent_join(children);
        joined.commands   = {join};
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, joined),
                  ProgramTransitionPublishResult::Published);
        const auto after = mv3::next_pub(joined, 30);
        EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, joined.journal_record.id, 1, after),
                  ProgramTransitionPublishResult::Published);
        record_v3::reset_typed_command_entry_builds_for_testing();
        for (std::size_t i = 0; i < reads; ++i) {
            const auto command = store.load_command_publication_head_sync(mv3::kOwner, "par-1");
            EXPECT_TRUE(command.has_value() && command->latest_command.has_value() &&
                        command->latest_command->id() == join.id());
            EXPECT_TRUE(store.load_run_publication_head_sync(mv3::kOwner, "par-1").has_value());
        }
        return record_v3::typed_command_entry_builds_for_testing(join.id());
    }
};

TEST_F(PostgresV3DecodeMemoDbTest, AParentsJoinIsBuiltOnceForEveryReadOfTheParentsHead) {
    constexpr std::size_t kChildren = 16;
    constexpr std::size_t kReads    = 8;
    const std::uint64_t   without   = join_builds(false, kChildren, kReads);
    const std::uint64_t   with      = join_builds(true, kChildren, kReads);
    RecordProperty("join_builds_without_memo", std::to_string(without));
    RecordProperty("join_builds_with_memo", std::to_string(with));
    EXPECT_GE(without, kReads) << "without the memo every command head read builds the join";
    EXPECT_EQ(with, 1U);
}

TEST_F(PostgresV3DecodeMemoDbTest, DigestVerifiedHeadContentAvoidsDecodingAndFailsClosedOnTamper) {
    constexpr std::size_t kChildren = 16;
    constexpr std::size_t kReads    = 8;
    reset_all_program_tables(conn());
    PostgreSQLProgramTransitionStore store(url_, v3_options());
    const auto                       parent = mv3::first_pub("par-1", mv3::parent_budget(), 10);
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    auto       joined = mv3::next_pub(parent, 20);
    const auto join   = parent_join(kChildren);
    joined.commands   = {join};
    EXPECT_EQ(store.compare_publish_sync(mv3::kOwner, parent.journal_record.id, 1, joined),
              ProgramTransitionPublishResult::Published);
    const auto before = detail::PostgresStoreTestAccess::v3_scope_stats(store);
    record_v3::reset_typed_command_entry_builds_for_testing();
    for (std::size_t i = 0; i < kReads; ++i) {
        const auto command = store.load_command_publication_head_sync(mv3::kOwner, "par-1");
        EXPECT_TRUE(command.has_value() && command->latest_command.has_value() &&
                    command->latest_command->id() == join.id());
        EXPECT_TRUE(store.load_run_publication_head_sync(mv3::kOwner, "par-1").has_value());
    }
    const auto after_stats = detail::PostgresStoreTestAccess::v3_scope_stats(store);
    EXPECT_EQ(record_v3::typed_command_entry_builds_for_testing(join.id()), 0U);
    EXPECT_GE(after_stats.content_hits - before.content_hits, kReads);
    EXPECT_GE(after_stats.digest_kept - before.digest_kept, kReads);
    (void)exec_pg(conn(),
                  "UPDATE neograph_program_v3_run_segment "
                  "SET body = set_byte(body, 0, get_byte(body, 0) # 255) "
                  "WHERE sequence = 2");
    EXPECT_THROW((void)store.load_command_publication_head_sync(mv3::kOwner, "par-1"), std::exception);
}

}  // namespace
}  // namespace neograph::program::detail::postgres_v3

// The codec's memo of typed command journal entries on a store that writes the v3 layout. A head read the memo answers
// still makes every check of the rows its segment is read with: a row changed after the memo took the join is refused
// as a read without the memo refuses it.
//
// The memo may hold a value before the read that built it has passed its later checks: its key is the content the read
// rebuilt and verified, and those later checks compare that content with other rows, which every read makes again.

#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/unique_temp_dir.h"

#include "memory_v3_codec.h"
#include "record_v3_error.h"
#include "record_v3_typed.h"

#include <neograph/program/sqlite_transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <typeinfo>
#include <vector>

namespace neograph::program::detail::memory_v3 {
namespace {

// The memo state the codecs made in its scope take; the one before is restored after.
struct DefaultDecodeMemo {
    bool saved;
    explicit DefaultDecodeMemo(bool enabled) : saved(MemoryV3Codec::default_decode_memo_for_testing()) {
        MemoryV3Codec::set_default_decode_memo_for_testing(enabled);
    }
    ~DefaultDecodeMemo() { MemoryV3Codec::set_default_decode_memo_for_testing(saved); }
    DefaultDecodeMemo(const DefaultDecodeMemo&)            = delete;
    DefaultDecodeMemo& operator=(const DefaultDecodeMemo&) = delete;
};

SQLiteProgramTransitionStore::Options v3_options() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format              = 3;
    options.run_record_cache_capacity = 0;
    options.generation_cache_capacity = 0;
    return options;
}

ProgramJavaScriptCommandJournalEntry parent_join(std::size_t children) {
    std::vector<JavaScriptCommand> members;
    for (std::size_t i = 0; i < children; ++i) {
        members.push_back(JavaScriptCommand::spawn("journal:spawn-" + std::to_string(i), "child",
                                                   json{{"index", static_cast<std::uint64_t>(i)}}));
    }
    return ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, digest('2'), 1, JavaScriptCommand::join("journal:join", "all", std::move(members)), std::nullopt,
        std::nullopt});
}

// Another connection changes the store's database; `rows` says whether the statement changes rows.
void exec_sql(const std::filesystem::path& path, const std::string& sql, bool rows) {
    sqlite3* db = nullptr;
    ASSERT_EQ(sqlite3_open_v2(path.string().c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr),
              SQLITE_OK);
    char*       error = nullptr;
    const int   rc    = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error);
    std::string message = error != nullptr ? error : "";
    sqlite3_free(error);
    const int changes = sqlite3_changes(db);
    sqlite3_close(db);
    ASSERT_EQ(rc, SQLITE_OK) << message;
    if (rows) ASSERT_GT(changes, 0) << sql;
}

// The answer of a command head read, or its refusal: the type, the typed code of a record refusal, and the message.
std::string outcome_of(const std::function<std::optional<ProgramCommandPublicationHead>()>& read) {
    try {
        const auto head = read();
        if (!head) return "absent";
        return "head " + head->run_record.id() + " " + head->journal_record.id + " " +
               (head->latest_command ? head->latest_command->serialize_canonical() : std::string("<none>"));
    } catch (const record_v3::RecordV3Error& error) {
        return std::string("refused RecordV3Error ") + std::to_string(static_cast<int>(error.code())) + " " +
               error.what();
    } catch (const std::exception& error) {
        return std::string("refused ") + typeid(error).name() + " " + error.what();
    }
}

struct ChangedRow {
    std::string   before;
    std::string   after;
    std::uint64_t builds_before = 0;  // typed builds of the join by the first read
    std::uint64_t builds_after  = 0;  // and by both
};

// A parent publishes its join; its command head is read; another connection runs `sql`; the head is read again.
void read_around_a_changed_row(bool memo, const std::string& sql, ChangedRow& out) {
    const DefaultDecodeMemo                            state(memo);
    const neograph::graph::test_support::UniqueTempDir dir("neograph-decode-memo-");
    const std::filesystem::path                        path = dir.path() / "store.db";
    SQLiteProgramTransitionStore                       store(path.string(), v3_options());
    const auto parent = first_pub("par-1", parent_budget(), 10);
    ASSERT_EQ(store.compare_publish_sync(kOwner, {}, 1, parent), ProgramTransitionPublishResult::Published);
    auto       joined = next_pub(parent, 20);
    const auto join   = parent_join(3);
    joined.commands   = {join};
    ASSERT_EQ(store.compare_publish_sync(kOwner, parent.journal_record.id, 1, joined),
              ProgramTransitionPublishResult::Published);
    const auto read = [&] { return store.load_command_publication_head_sync(kOwner, "par-1"); };
    record_v3::reset_typed_command_entry_builds_for_testing();
    // A commit of another connection that changes no row the read checks: the next read cannot use the head content
    // its store kept and decodes the head segment.
    exec_sql(path, "PRAGMA user_version = 7;", false);
    out.before        = outcome_of(read);
    out.builds_before = record_v3::typed_command_entry_builds_for_testing(join.id());
    exec_sql(path, sql, true);
    out.after        = outcome_of(read);
    out.builds_after = record_v3::typed_command_entry_builds_for_testing(join.id());
}

// The fence of the run's ref row is compared with the head journal record's after the head segment is decoded.
TEST(SqliteV3DecodeMemo, ARowChangedAfterTheMemoTookTheJoinIsRefusedAsWithoutTheMemo) {
    const std::string sql = "UPDATE main.run_ref SET fence = fence + 1;";
    ChangedRow        without;
    read_around_a_changed_row(false, sql, without);
    ChangedRow with;
    read_around_a_changed_row(true, sql, with);
    ASSERT_FALSE(HasFatalFailure());

    EXPECT_EQ(with.before, without.before);
    EXPECT_EQ(without.before.rfind("head ", 0), 0U) << without.before;
    EXPECT_EQ(with.after, without.after);
    EXPECT_EQ(without.after.rfind("refused ", 0), 0U) << without.after;
    EXPECT_GT(without.builds_after, without.builds_before) << "without the memo the refused read decoded the join";
    EXPECT_EQ(with.builds_after, with.builds_before) << "with the memo the refused read's decode of the join was a hit";
    EXPECT_GE(with.builds_before, 1U);
}

}  // namespace
}  // namespace neograph::program::detail::memory_v3

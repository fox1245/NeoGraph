// Tests of the publication batch (SyncProgramTransitionStore::compare_publish_batch_sync): the base class's one call
// per member, what a failed COMMIT means for a single publication of the SQLite store, and the SQLite store's batch at
// write format 3 (one transaction, a savepoint per member) against the same calls made one by one.

#include "fixtures/memory_v3_reads_fixtures.h"
#include "fixtures/sqlite_v3_publication_oracle.h"
#include "fixtures/sqlite_v3_reads_helper.h"
#include "fixtures/unique_temp_dir.h"

#include "canonical_json.h"
#include "memory_v3_codec.h"
#include "memory_v3_reads.h"
#include "record_v3_error.h"
#include "sqlite_v3_error.h"
#include "sqlite_v3_source.h"
#include "sqlite_v3_store_shadow.h"

#include <neograph/program/sqlite_transition_store.h>
#include <neograph/program/transition_store.h>

#include <gtest/gtest.h>
#include <sqlite3.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <new>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <tuple>
#include <typeinfo>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------------------------------------------------
// While `failing` is set, every allocation of this executable through operator new fails (std::bad_alloc, or null for
// the nothrow forms). Tests set it from a COMMIT of the store's connection, so that every allocation the store makes
// after its commit fails, and clear it as soon as the call returned.
// ---------------------------------------------------------------------------------------------------------------------
namespace failing_allocations {
inline std::atomic<bool> failing{false};
inline void* allocate(std::size_t size) {
    if (failing.load(std::memory_order_relaxed)) throw std::bad_alloc();
    if (void* memory = std::malloc(size == 0 ? 1 : size)) return memory;
    throw std::bad_alloc();
}
inline void* allocate_aligned(std::size_t size, std::align_val_t alignment) {
    if (failing.load(std::memory_order_relaxed)) throw std::bad_alloc();
    const auto align = static_cast<std::size_t>(alignment);
    if (void* memory = std::aligned_alloc(align, ((size == 0 ? 1 : size) + align - 1) / align * align)) return memory;
    throw std::bad_alloc();
}
}  // namespace failing_allocations

void* operator new(std::size_t size) { return failing_allocations::allocate(size); }
void* operator new[](std::size_t size) { return failing_allocations::allocate(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return failing_allocations::allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return failing_allocations::allocate(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new(std::size_t size, std::align_val_t alignment) {
    return failing_allocations::allocate_aligned(size, alignment);
}
void* operator new[](std::size_t size, std::align_val_t alignment) {
    return failing_allocations::allocate_aligned(size, alignment);
}
void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return failing_allocations::allocate_aligned(size, alignment);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept {
    try {
        return failing_allocations::allocate_aligned(size, alignment);
    } catch (...) {
        return nullptr;
    }
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete(void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { std::free(memory); }
void operator delete(void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }
void operator delete[](void* memory, std::align_val_t, const std::nothrow_t&) noexcept { std::free(memory); }

namespace neograph::program {
namespace {

namespace mv3 = neograph::program::detail::memory_v3;
using detail::SqliteStoreShadowAccess;

constexpr const char* kBatchOwner = "owner-a";  // the owner of the fixtures' runs

// A child spawn of `parent` with `grant`, as the runtime builds a child's first publication.
ProgramTransitionPublication spawn_of(const std::string& child, const std::string& parent, const RunBudget& grant,
                                      std::int64_t time, std::uint64_t parent_fence = 1) {
    auto spawn            = mv3::first_pub(child, grant, time, parent, 1);
    spawn.child_relations = ProgramChildRelationPart{};
    spawn.child_relations->spawn =
        ProgramChildRelationSpawn{parent, parent_fence,
                                  mv3::child_record(child, grant, parent, 1, ProgramChildState::Dispatched)};
    return spawn;
}

ProgramPublicationCall call_of(std::string expected_head, std::uint64_t fence, ProgramTransitionPublication publication) {
    return ProgramPublicationCall{kBatchOwner, std::move(expected_head), fence, std::move(publication), std::nullopt,
                                  std::nullopt};
}

struct RelationState {
    std::uint64_t                   epoch      = 0;
    std::uint64_t                   open_count = 0;
    RunBudget                       committed_budget;
    std::vector<ProgramChildRecord> rows;
    bool operator==(const RelationState&) const = default;
};

RelationState relation_state(const SyncProgramTransitionStore& store, const std::string& parent) {
    RelationState state;
    if (const auto head = store.load_child_relation_head_sync(kBatchOwner, parent)) {
        state.epoch            = head->epoch();
        state.open_count       = head->open_count();
        state.committed_budget = head->committed_budget();
    }
    for (const auto& relation : store.load_child_relations_sync(kBatchOwner, parent, false))
        state.rows.push_back(relation.data().child);
    return state;
}

// The base class's batch makes one call per member: on the in-memory store it answers each member as its own
// publication in batch order would be answered, and the store ends in the same state.
TEST(SqliteV3Batch, TheDefaultBatchAnswersEachMemberAsItsOwnPublicationInOrder) {
    const auto parent  = mv3::first_pub("par-batch", mv3::parent_budget(), 10);
    const auto child_a = spawn_of("child-a", "par-batch", mv3::child_grant(), 20);
    const auto child_b = spawn_of("child-b", "par-batch", mv3::child_grant(), 21);
    // A first publication whose expected head is not empty: refused on its own.
    const auto refused = mv3::first_pub("run-refused", mv3::parent_budget(), 22);

    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, parent));
        out.push_back(call_of("", 1, child_a));
        out.push_back(call_of("not-the-head", 1, refused));
        out.push_back(call_of("", 1, child_b));
        return out;
    };

    InMemoryProgramTransitionStore serial;
    std::vector<ProgramTransitionPublishResult> expected;
    for (auto& call : calls())
        expected.push_back(serial.compare_publish_sync(call.owner_scope, call.expected_journal_head,
                                                       call.expected_fence, std::move(call.publication)));
    ASSERT_EQ(expected.front(), ProgramTransitionPublishResult::Published);

    InMemoryProgramTransitionStore batched;
    const auto                     results = batched.compare_publish_batch_sync(calls());
    ASSERT_EQ(results.size(), expected.size());
    for (std::size_t i = 0; i < results.size(); ++i) {
        EXPECT_FALSE(results[i].error) << i;
        EXPECT_EQ(results[i].result, expected[i]) << i;
    }
    EXPECT_EQ(relation_state(batched, "par-batch"), relation_state(serial, "par-batch"));
    EXPECT_EQ(batched.load_sync(kBatchOwner, "run-refused").has_value(),
              serial.load_sync(kBatchOwner, "run-refused").has_value());
}

TEST(SqliteV3Batch, AnEmptyBatchOrOneThatPublishesARunTwiceIsRefusedWhole) {
    InMemoryProgramTransitionStore store;
    EXPECT_THROW((void)store.compare_publish_batch_sync({}), std::invalid_argument);
    const auto first = mv3::first_pub("run-twice", mv3::parent_budget(), 10);
    std::vector<ProgramPublicationCall> twice;
    twice.push_back(call_of("", 1, first));
    twice.push_back(call_of("", 1, first));
    EXPECT_THROW((void)store.compare_publish_batch_sync(std::move(twice)), std::invalid_argument);
    EXPECT_FALSE(store.load_sync(kBatchOwner, "run-twice").has_value()) << "a refused batch wrote a member";
}

// ---------------------------------------------------------------------------------------------------------------------
// A WAL sync that fails after the frames of a COMMIT were written: what a single publication's caller is told today,
// and what a second connection and a reopen of the files see.
// ---------------------------------------------------------------------------------------------------------------------

// The default VFS, with xSync of a write-ahead log file failing once when armed. The frames were written by then.
class FailingWalSyncVfs {
public:
    FailingWalSyncVfs() {
        base_ = sqlite3_vfs_find(nullptr);
        vfs_  = *base_;
        vfs_.zName      = "neograph-failing-wal-sync";
        vfs_.szOsFile   = static_cast<int>(sizeof(File)) + base_->szOsFile;
        vfs_.pAppData   = this;
        vfs_.xOpen      = &FailingWalSyncVfs::open;
        sqlite3_vfs_register(&vfs_, 1);
    }
    ~FailingWalSyncVfs() {
        sqlite3_vfs_unregister(&vfs_);
        sqlite3_vfs_register(base_, 1);
    }
    FailingWalSyncVfs(const FailingWalSyncVfs&)            = delete;
    FailingWalSyncVfs& operator=(const FailingWalSyncVfs&) = delete;

    void arm() noexcept { fail_next_wal_sync_ = true; }
    int  failed_syncs() const noexcept { return failed_syncs_.load(); }

private:
    struct File {
        sqlite3_file        base;
        sqlite3_file*       real;
        FailingWalSyncVfs*  owner;
        bool                wal;
    };

    static sqlite3_file* real(sqlite3_file* file) { return reinterpret_cast<File*>(file)->real; }

    static int open(sqlite3_vfs* vfs, const char* name, sqlite3_file* file, int flags, int* out_flags) {
        auto* self   = static_cast<FailingWalSyncVfs*>(vfs->pAppData);
        auto* wrap   = reinterpret_cast<File*>(file);
        wrap->real   = reinterpret_cast<sqlite3_file*>(reinterpret_cast<char*>(file) + sizeof(File));
        wrap->owner  = self;
        wrap->wal    = (flags & SQLITE_OPEN_WAL) != 0;
        wrap->base.pMethods = nullptr;
        const int rc = self->base_->xOpen(self->base_, name, wrap->real, flags, out_flags);
        if (rc == SQLITE_OK && wrap->real->pMethods != nullptr) wrap->base.pMethods = &kMethods;
        return rc;
    }

    static int sync(sqlite3_file* file, int flags) {
        auto* wrap = reinterpret_cast<File*>(file);
        if (wrap->wal && wrap->owner->fail_next_wal_sync_.exchange(false)) {
            ++wrap->owner->failed_syncs_;
            return SQLITE_IOERR_FSYNC;
        }
        return wrap->real->pMethods->xSync(wrap->real, flags);
    }

    static int close(sqlite3_file* f) { return real(f)->pMethods->xClose(real(f)); }
    static int read(sqlite3_file* f, void* b, int n, sqlite3_int64 o) { return real(f)->pMethods->xRead(real(f), b, n, o); }
    static int write(sqlite3_file* f, const void* b, int n, sqlite3_int64 o) {
        return real(f)->pMethods->xWrite(real(f), b, n, o);
    }
    static int truncate(sqlite3_file* f, sqlite3_int64 s) { return real(f)->pMethods->xTruncate(real(f), s); }
    static int file_size(sqlite3_file* f, sqlite3_int64* s) { return real(f)->pMethods->xFileSize(real(f), s); }
    static int lock(sqlite3_file* f, int l) { return real(f)->pMethods->xLock(real(f), l); }
    static int unlock(sqlite3_file* f, int l) { return real(f)->pMethods->xUnlock(real(f), l); }
    static int check_lock(sqlite3_file* f, int* r) { return real(f)->pMethods->xCheckReservedLock(real(f), r); }
    static int control(sqlite3_file* f, int op, void* a) { return real(f)->pMethods->xFileControl(real(f), op, a); }
    static int sector(sqlite3_file* f) { return real(f)->pMethods->xSectorSize(real(f)); }
    static int device(sqlite3_file* f) { return real(f)->pMethods->xDeviceCharacteristics(real(f)); }
    static int shm_map(sqlite3_file* f, int p, int s, int e, void volatile** m) {
        return real(f)->pMethods->xShmMap(real(f), p, s, e, m);
    }
    static int shm_lock(sqlite3_file* f, int o, int n, int fl) { return real(f)->pMethods->xShmLock(real(f), o, n, fl); }
    static void shm_barrier(sqlite3_file* f) { real(f)->pMethods->xShmBarrier(real(f)); }
    static int shm_unmap(sqlite3_file* f, int d) { return real(f)->pMethods->xShmUnmap(real(f), d); }
    static int fetch(sqlite3_file* f, sqlite3_int64 o, int n, void** p) { return real(f)->pMethods->xFetch(real(f), o, n, p); }
    static int unfetch(sqlite3_file* f, sqlite3_int64 o, void* p) { return real(f)->pMethods->xUnfetch(real(f), o, p); }

    static constexpr sqlite3_io_methods kMethods{3,        &close,      &read,        &write,    &truncate, &sync,
                                                 &file_size, &lock,      &unlock,      &check_lock, &control, &sector,
                                                 &device,   &shm_map,    &shm_lock,    &shm_barrier, &shm_unmap,
                                                 &fetch,    &unfetch};

    sqlite3_vfs*      base_ = nullptr;
    sqlite3_vfs       vfs_{};
    std::atomic<bool> fail_next_wal_sync_{false};
    std::atomic<int>  failed_syncs_{0};
};

SQLiteProgramTransitionStore::Options format_three() {
    SQLiteProgramTransitionStore::Options options;
    options.write_format = 3;
    return options;
}

// Today: the caller of a single publication whose COMMIT's WAL sync fails is told an error (no verdict). A second
// connection of the same process does not see the publication (the log's index was not advanced), and the store's own
// next read does not either. A reopen of the files as they are at that moment (a process that ended there) recovers
// the frames from the log and finds the publication: the error means "outcome unknown", not "absent".
TEST(SqliteV3Batch, ASyncThatFailsBehindAWrittenCommitFrameLeavesTheOutcomeUnknownToTheCaller) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-failed-sync-");
    const std::string                                  path = dir.file("store.db");
    const auto parent = mv3::first_pub("par-sync", mv3::parent_budget(), 10);
    const auto next   = mv3::next_pub(parent, 20);
    FailingWalSyncVfs vfs;
    {
        SQLiteProgramTransitionStore store(path, format_three());
        ASSERT_EQ(store.compare_publish_sync(kBatchOwner, "", 1, parent), ProgramTransitionPublishResult::Published);
        vfs.arm();
        std::string error;
        try {
            const auto verdict = store.compare_publish_sync(kBatchOwner, parent.journal_record.id, 1, next);
            ADD_FAILURE() << "the publication was answered " << static_cast<int>(verdict) << " after a failed sync";
        } catch (const std::exception& thrown) {
            error = thrown.what();
        }
        EXPECT_EQ(vfs.failed_syncs(), 1);
        EXPECT_FALSE(error.empty());
        std::cout << "[failed sync] the caller was told: " << error << std::endl;
        // The files as a process that ended right now leaves them (before anything else writes to the log).
        for (const auto* suffix : {"", "-wal"}) {
            std::filesystem::copy_file(path + suffix, dir.file(std::string("copy.db") + suffix),
                                       std::filesystem::copy_options::overwrite_existing);
        }

        const auto own_view = store.latest_sync(kBatchOwner, "par-sync");
        ASSERT_TRUE(own_view.has_value());
        EXPECT_EQ(own_view->id, parent.journal_record.id) << "the store's own next read saw the failed publication";
        {
            SQLiteProgramTransitionStore second(path, format_three());
            const auto second_view = second.latest_sync(kBatchOwner, "par-sync");
            ASSERT_TRUE(second_view.has_value());
            EXPECT_EQ(second_view->id, parent.journal_record.id) << "a second connection saw it";
        }
    }
    SQLiteProgramTransitionStore reopened(dir.file("copy.db"), format_three());
    const auto reopened_view = reopened.latest_sync(kBatchOwner, "par-sync");
    ASSERT_TRUE(reopened_view.has_value());
    EXPECT_EQ(reopened_view->id, next.journal_record.id) << "the reopened files do not hold the publication";
}

// ---------------------------------------------------------------------------------------------------------------------
// The SQLite store's batch at write format 3, against the same calls made one by one on a second store.
// ---------------------------------------------------------------------------------------------------------------------

namespace sv3 = neograph::program::detail::sqlite_v3;
namespace rv3 = neograph::program::detail::record_v3;
using Result  = ProgramTransitionPublishResult;
using namespace sqlite_v3_oracle;

std::int64_t header_write_format(const SQLiteProgramTransitionStore& store) {
    sqlite3_stmt* statement = nullptr;
    std::int64_t  format    = -1;
    if (sqlite3_prepare_v2(db_of(store), "SELECT write_format FROM main.store_header;", -1, &statement, nullptr) ==
            SQLITE_OK &&
        sqlite3_step(statement) == SQLITE_ROW)
        format = sqlite3_column_int64(statement, 0);
    sqlite3_finalize(statement);
    return format;
}

// Counts the COMMITs of a connection (SQLite calls the hook for each COMMIT of a write transaction) and fails the next
// one when armed: the hook's refusal turns that COMMIT into a rollback and an error to its caller.
class CommitCounter {
public:
    explicit CommitCounter(sqlite3* db) : db_(db) { (void)sqlite3_commit_hook(db_, &CommitCounter::on_commit, this); }
    ~CommitCounter() { (void)sqlite3_commit_hook(db_, nullptr, nullptr); }
    CommitCounter(const CommitCounter&)            = delete;
    CommitCounter& operator=(const CommitCounter&) = delete;

    int  commits() const noexcept { return commits_; }
    void fail_next() noexcept { fail_next_ = true; }

private:
    static int on_commit(void* self) {
        auto* counter = static_cast<CommitCounter*>(self);
        ++counter->commits_;
        if (counter->fail_next_) {
            counter->fail_next_ = false;
            return 1;
        }
        return 0;
    }

    sqlite3* db_        = nullptr;
    int      commits_   = 0;
    bool     fail_next_ = false;
};

std::vector<std::string> kinds_of(const std::vector<ProgramPublicationMemberResult>& members) {
    std::vector<std::string> out;
    for (const auto& member : members) out.push_back(kind_of(member));
    return out;
}

std::string verdict(Result result) { return "verdict " + std::to_string(static_cast<int>(result)); }
template <class Error>
std::string error_of_type() {
    return std::string("error ") + typeid(Error).name();
}

// What a store's own-head hint of a run says: none, or its journal head, the latest command it knows of the run (or
// that it does not know it) and the lineage head it holds.
std::string hint_of(const SQLiteProgramTransitionStore& store, const std::string& run) {
    const auto hint = store.own_head_hint(kBatchOwner, run);
    if (!hint) return "none";
    std::string latest = "unknown";
    if (hint->latest_command_known) latest = hint->latest_command ? hint->latest_command->id() : "none";
    return "head " + hint->journal_record.id + ", latest command " + latest + ", lineage head " +
           (hint->lineage ? hint->lineage->id() : "none");
}

// The evaluations a store made since its log was reset, each with the reads of the run's stored histories it made.
std::vector<std::string> checks_of(const SQLiteProgramTransitionStore& store) {
    std::vector<std::string> out;
    for (const auto& evaluation : SqliteStoreShadowAccess::publication_evaluations(store))
        out.push_back(evaluation.owner_scope + "/" + evaluation.run_id + ": context histories " +
                      std::to_string(evaluation.context_histories) + ", hook heads " +
                      std::to_string(evaluation.hook_heads) + ", latest commands read " +
                      std::to_string(evaluation.latest_commands_read) + ", seeded " +
                      std::to_string(evaluation.latest_commands_seeded));
    return out;
}

// A batch store and an oracle store on their own files, both at write format 3.
struct BatchAndOracle {
    static SQLiteProgramTransitionStore::Options format_two() {
        SQLiteProgramTransitionStore::Options options;
        options.write_format = 2;
        return options;
    }

    static std::string ensure_format_two_file(std::string path) {
        {
            SQLiteProgramTransitionStore init_v2(path, format_two());
        }
        return path;
    }

    explicit BatchAndOracle(const SQLiteProgramTransitionStore::Options& options             = format_three(),
                            bool                                         start_header_at_v2 = false)
        : dir("neograph-sqlite-v3-batch-"),
          batch(start_header_at_v2 ? ensure_format_two_file(dir.file("batch.db")) : dir.file("batch.db"), options),
          oracle(start_header_at_v2 ? ensure_format_two_file(dir.file("oracle.db")) : dir.file("oracle.db"), options) {}

    // The hints of `runs` on the two stores.
    void expect_same_hints(const std::vector<std::string>& runs, const std::string& label) {
        SCOPED_TRACE(label);
        for (const auto& run : runs)
            EXPECT_EQ(hint_of(batch, run), hint_of(oracle, run)) << "the own-head hint of " << run;
    }
    // The checks each member's evaluation made, from the last reset of both logs.
    void reset_checks() {
        SqliteStoreShadowAccess::reset_publication_evaluations(batch);
        SqliteStoreShadowAccess::reset_publication_evaluations(oracle);
    }
    void expect_same_checks(const std::string& label) {
        SCOPED_TRACE(label);
        EXPECT_EQ(checks_of(batch), checks_of(oracle)) << "the members' stored histories were read otherwise";
    }

    // The same single publication on both stores (the state a batch starts from).
    void publish_on_both(const ProgramTransitionPublication& publication, const std::string& expected_head = "",
                         std::uint64_t fence = 1) {
        ASSERT_EQ(batch.compare_publish_sync(kBatchOwner, expected_head, fence, publication), Result::Published);
        ASSERT_EQ(oracle.compare_publish_sync(kBatchOwner, expected_head, fence, publication), Result::Published);
    }

    void expect_same_state(const std::vector<std::string>& parents, const std::string& label) {
        SCOPED_TRACE(label);
        EXPECT_EQ(layout_of(batch), layout_of(oracle)) << "the batch wrote other bytes than the calls one by one";
        EXPECT_EQ(header_and_profiles_of(batch), header_and_profiles_of(oracle))
            << "the store header or the codec profiles differ from the calls one by one";
        EXPECT_EQ(kept_of(batch), kept_of(oracle)) << "the kept table differs from the calls one by one";
        for (const auto& parent : parents)
            EXPECT_EQ(relation_state(batch, parent), relation_state(oracle, parent)) << parent;
    }

    neograph::graph::test_support::UniqueTempDir dir;
    SQLiteProgramTransitionStore                 batch;
    SQLiteProgramTransitionStore                 oracle;
};

// A parent whose budget admits more children than any test here spawns, and the grant of a child without children.
RunBudget wide_parent_budget() { return {100000, 1000, 1000, 16, 1000, 1000, 16, 3, 64}; }
RunBudget leaf_grant() { return mv3::leaf_grant(); }
// A grant above the wide parent's model tokens: refused whatever the other children took.
RunBudget oversized_grant() {
    auto grant         = leaf_grant();
    grant.model_tokens = wide_parent_budget().model_tokens + 1;
    return grant;
}

// 14.3 with 15.6 and 15.1: a valid spawn, a spawn whose own compare-and-set matches no row (its re-evaluation admits
// it, so it gets the stage refusal it gets today, alone), and a valid spawn whose relation row must follow the first.
TEST(SqliteV3Batch, ThreeSpawnsAreAnsweredAndLeaveWhatTheCallsOneByOneLeave) {
    BatchAndOracle stores;
    const auto     parent = mv3::first_pub("par-three", wide_parent_budget(), 10);
    stores.publish_on_both(parent);
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, spawn_of("child-one", "par-three", leaf_grant(), 20)));
        out.push_back(call_of("", 1, spawn_of("child-two", "par-three", leaf_grant(), 21)));
        out.push_back(call_of("", 1, spawn_of("child-three", "par-three", leaf_grant(), 22)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls(), [&](std::size_t i) {
        if (i == 1) SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.oracle);
    });
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published),
                                                            error_of_type<sv3::SqliteStageRefused>(),
                                                            verdict(Result::Published)}));

    // The first member's write arms the zero-row compare-and-set for the next write, the second member's.
    SqliteStoreShadowAccess::set_next_before_cas_hook(
        stores.batch, [&](sqlite3*) { SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.batch); });
    CommitCounter commits(db_of(stores.batch));
    const auto    results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_EQ(commits.commits(), 1) << "the batch did not share one COMMIT";
    stores.expect_same_state({"par-three"}, "after the batch");

    const auto state = relation_state(stores.batch, "par-three");
    EXPECT_EQ(state.epoch, 2U);
    EXPECT_EQ(state.open_count, 2U);
    ASSERT_EQ(state.rows.size(), 2U);
    EXPECT_EQ(state.rows[0].child_run_id, "child-one");
    EXPECT_EQ(state.rows[1].child_run_id, "child-three");
    EXPECT_EQ(state.committed_budget.model_tokens, 2 * leaf_grant().model_tokens) << "15.1: a lost grant";
    EXPECT_FALSE(stores.batch.load_sync(kBatchOwner, "child-two").has_value());
}

// A member whose own publication is over a document limit gets the typed limit error, as when it is published alone,
// and the other members of its batch are decided as without it.
TEST(SqliteV3Batch, AMemberOverADocumentLimitGetsTheTypedLimitAndTheOtherMembersArePublished) {
    BatchAndOracle stores;
    // Each record fits; the run's input and a command's arguments carry the same text, so that the publication's
    // assembled text is over the byte limit.
    const neograph::json half(std::string(neograph::detail::MAX_JSON_BYTES / 2 + 1, 'a'));
    auto over = mv3::with_run_data(mv3::first_pub("run-over-limit", mv3::solo_budget(), 11),
                                   [&](ProgramRunRecordData& data) { data.invocation.input = half; });
    over.commands = {ProgramJavaScriptCommandJournalEntry(ProgramJavaScriptCommandJournalEntryData{
        1, mv3::digest('2'), 1, JavaScriptCommand::call_core("journal:store", "main", half), mv3::digest('8'),
        std::nullopt})};
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, mv3::first_pub("run-before-limit", mv3::solo_budget(), 10)));
        out.push_back(call_of("", 1, over));
        out.push_back(call_of("", 1, mv3::first_pub("run-after-limit", mv3::solo_budget(), 12)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published),
                                                            error_of_type<neograph::detail::JsonLimitExceeded>(),
                                                            verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    ASSERT_EQ(results.size(), 3U);
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    std::optional<neograph::detail::JsonLimit> limit;
    try {
        if (results[1].error) std::rethrow_exception(results[1].error);
    } catch (const neograph::detail::JsonLimitExceeded& error) {
        limit = error.limit();
    } catch (...) {
    }
    EXPECT_EQ(limit, std::optional<neograph::detail::JsonLimit>(neograph::detail::JsonLimit::Bytes));
    EXPECT_TRUE(stores.batch.load_sync(kBatchOwner, "run-before-limit").has_value());
    EXPECT_FALSE(stores.batch.load_sync(kBatchOwner, "run-over-limit").has_value());
    EXPECT_TRUE(stores.batch.load_sync(kBatchOwner, "run-after-limit").has_value());
    stores.expect_same_state({}, "a member over a document limit");
}

// A member refused before any state is read (a fence of 0) is answered Conflict and leaves its run's own-head hint as
// it was, as the call made alone does.
TEST(SqliteV3Batch, AMemberRefusedBeforeAnyStateIsReadKeepsItsRunsHintAsTheCallAlone) {
    BatchAndOracle stores;
    const auto     first = mv3::first_pub("run-hinted", mv3::solo_budget(), 10);
    stores.publish_on_both(first);
    ASSERT_TRUE(stores.batch.own_head_hint(kBatchOwner, "run-hinted").has_value());
    ASSERT_TRUE(stores.oracle.own_head_hint(kBatchOwner, "run-hinted").has_value());
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(first.journal_record.id, 0, mv3::next_pub(first, 20)));
        return out;
    };
    const auto oracle  = serial_results(stores.oracle, calls());
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Conflict)}));
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_TRUE(stores.oracle.own_head_hint(kBatchOwner, "run-hinted").has_value())
        << "the call made alone forgot the run's hint";
    stores.expect_same_hints({"run-hinted"}, "a member refused before any state is read");
    stores.expect_same_state({}, "a member refused before any state is read");
}

// A member whose own compare-and-set matches no row gets the stage refusal as its own error and leaves its run's
// own-head hint as it was, as the call made alone, which throws, does.
TEST(SqliteV3Batch, AMemberWhoseStageIsRefusedKeepsItsRunsHintAsTheCallAlone) {
    BatchAndOracle stores;
    const auto     first = mv3::first_pub("run-stage-refused", mv3::solo_budget(), 10);
    stores.publish_on_both(first);
    ASSERT_NE(hint_of(stores.batch, "run-stage-refused"), "none") << "no hint before the batch: nothing to check";
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(first.journal_record.id, 1, mv3::next_pub(first, 20)));
        return out;
    };
    stores.reset_checks();
    const auto oracle = serial_results(stores.oracle, calls(), [&](std::size_t) {
        SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.oracle);
    });
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{error_of_type<sv3::SqliteStageRefused>()}));
    SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.batch);
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({}, "a member whose stage is refused");
    stores.expect_same_hints({"run-stage-refused"}, "a member whose stage is refused");
    stores.expect_same_checks("a member whose stage is refused");
}

// The hints hold one run: the first member's publication of another run takes the place of the second member's hint,
// made one by one. The second member then reads no hint at its turn: its stored histories are read in full, and the
// hint it leaves does not claim to know its run's latest command, as one by one.
TEST(SqliteV3Batch, AMemberWhoseHintAnEarlierMembersPublicationDisplacedIsCheckedAsOneByOne) {
    auto options                   = format_three();
    options.own_head_hint_capacity = 1;
    BatchAndOracle stores(options);
    const auto     hinted = mv3::first_pub("run-displaced", mv3::solo_budget(), 10);
    stores.publish_on_both(hinted);
    ASSERT_NE(hint_of(stores.batch, "run-displaced"), "none") << "no hint before the batch: nothing to check";
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, mv3::first_pub("run-displacing", mv3::solo_budget(), 20)));
        out.push_back(call_of(hinted.journal_record.id, 1, mv3::next_pub(hinted, 21)));
        return out;
    };
    stores.reset_checks();
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({}, "a displaced hint");
    stores.expect_same_hints({"run-displaced", "run-displacing"}, "a displaced hint");
    stores.expect_same_checks("a displaced hint");
    const auto counts = SqliteStoreShadowAccess::batch_hint_counts(stores.batch);
    EXPECT_EQ(counts.members, 2U);
    EXPECT_EQ(counts.with_a_stored_hint, 1U);
    EXPECT_EQ(counts.with_a_hint_one_by_one, 0U);
    EXPECT_EQ(counts.stored_hint_not_one_by_one, 1U);
}

// Two spawns of one parent in one batch, on a parent whose relation head exists (and is kept) before the batch: the
// second member reads the parent's relation ref at its own turn and is planned on the relation head the first member
// wrote (its epoch, its count and open count, the next row ordinal), as the calls one by one plan it. Within the
// batch's transaction the connection's data version does not move on its own writes, so the ref is what tells the
// second member that the head it would read from before the batch is no longer the head.
TEST(SqliteV3Batch, TheSecondSpawnOfAParentIsPlannedOnTheRelationHeadTheFirstWrote) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-two", wide_parent_budget(), 10));
    stores.publish_on_both(spawn_of("child-before", "par-two", leaf_grant(), 15));
    ASSERT_FALSE(kept_of(stores.batch).empty()) << "nothing kept before the batch";
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, spawn_of("child-first", "par-two", leaf_grant(), 20)));
        out.push_back(call_of("", 1, spawn_of("child-second", "par-two", leaf_grant(), 21)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-two"}, "after two spawns of one parent");

    const auto head = stores.batch.load_child_relation_head_sync(kBatchOwner, "par-two");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->epoch(), 3U);
    EXPECT_EQ(head->count(), 3U);
    EXPECT_EQ(head->open_count(), 3U);
    EXPECT_EQ(head->committed_budget().model_tokens, 3 * leaf_grant().model_tokens) << "15.1: a lost grant";
    const auto rows = stores.batch.load_child_relations_sync(kBatchOwner, "par-two", false);
    ASSERT_EQ(rows.size(), 3U);
    for (std::uint64_t i = 0; i < rows.size(); ++i) EXPECT_EQ(rows[i].data().ordinal, i);
    EXPECT_EQ(rows[2].data().child.child_run_id, "child-second");
}

// A spawn rolled back to its savepoint as the batch's last member (its compare-and-set matches no row): no commit
// action of its stage runs, so the kept frames are those of the calls one by one (no later member writes the streams
// it would have advanced, which would hide an advance).
TEST(SqliteV3Batch, AMemberRolledBackToItsSavepointAdvancesNoKeptFrame) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-last", wide_parent_budget(), 10));
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, spawn_of("child-kept", "par-last", leaf_grant(), 20)));
        out.push_back(call_of("", 1, spawn_of("child-rolled-back", "par-last", leaf_grant(), 21)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls(), [&](std::size_t i) {
        if (i == 1) SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.oracle);
    });
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published),
                                                            error_of_type<sv3::SqliteStageRefused>()}));
    SqliteStoreShadowAccess::set_next_before_cas_hook(
        stores.batch, [&](sqlite3*) { SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.batch); });
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    ASSERT_FALSE(kept_of(stores.batch).empty()) << "nothing kept: the check would check nothing";
    stores.expect_same_state({"par-last"}, "after a member rolled back to its savepoint");
}

// Eight spawns of one parent: one COMMIT, and what each member costs in statements against a call of its own.
TEST(SqliteV3Batch, EightSpawnsOfOneParentShareOneCommit) {
    BatchAndOracle stores;
    const auto     parent = mv3::first_pub("par-eight", wide_parent_budget(), 10);
    stores.publish_on_both(parent);
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        for (int i = 0; i < 8; ++i)
            out.push_back(call_of("", 1, spawn_of("child-" + std::to_string(i), "par-eight", leaf_grant(), 20 + i)));
        return out;
    };
    SqliteStoreShadowAccess::reset_statement_count(stores.oracle);
    CommitCounter oracle_commits(db_of(stores.oracle));
    const auto    oracle = serial_results(stores.oracle, calls());
    const auto    oracle_statements = SqliteStoreShadowAccess::statement_count(stores.oracle);
    for (const auto& member : oracle) ASSERT_EQ(answer_of(member), verdict(Result::Published));

    SqliteStoreShadowAccess::reset_statement_count(stores.batch);
    CommitCounter commits(db_of(stores.batch));
    const auto    results    = stores.batch.compare_publish_batch_sync(calls());
    const auto    statements = SqliteStoreShadowAccess::statement_count(stores.batch);
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_EQ(oracle_commits.commits(), 8);
    EXPECT_EQ(commits.commits(), 1) << "eight spawns of one parent did not share one COMMIT";
    std::cout << "[batch of 8 spawns] COMMITs " << commits.commits() << " (one by one " << oracle_commits.commits()
              << "); statements per member " << static_cast<double>(statements) / 8.0 << " (one by one "
              << static_cast<double>(oracle_statements) / 8.0 << ")" << std::endl;
    stores.expect_same_state({"par-eight"}, "after eight spawns");
    const auto state = relation_state(stores.batch, "par-eight");
    EXPECT_EQ(state.epoch, 8U);
    EXPECT_EQ(state.open_count, 8U);
    EXPECT_EQ(state.committed_budget.model_tokens, 8 * leaf_grant().model_tokens) << "15.1: a lost grant";
}

// A member over its parent's budget is refused alone; the members before and after it publish.
TEST(SqliteV3Batch, AMemberOverItsParentsBudgetIsRefusedAlone) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-budget", wide_parent_budget(), 10));
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, spawn_of("child-fits", "par-budget", leaf_grant(), 20)));
        out.push_back(call_of("", 1, spawn_of("child-too-big", "par-budget", oversized_grant(), 21)));
        out.push_back(call_of("", 1, spawn_of("child-fits-too", "par-budget", leaf_grant(), 22)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published), verdict(Result::Conflict),
                                                            verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-budget"}, "after the refusal");
}

// A batch over two parents: a refusal under one parent (a spawn over its budget, a publication of the parent itself on
// a head that is not its head) leaves the other parent's members as they are answered one by one.
TEST(SqliteV3Batch, ARefusalUnderOneParentLeavesTheOtherParentsMembers) {
    BatchAndOracle stores;
    const auto     first  = mv3::first_pub("par-first", wide_parent_budget(), 10);
    const auto     second = mv3::first_pub("par-second", wide_parent_budget(), 11);
    stores.publish_on_both(first);
    stores.publish_on_both(second);
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, spawn_of("child-a1", "par-first", leaf_grant(), 20)));
        out.push_back(call_of("", 1, spawn_of("child-b1", "par-second", leaf_grant(), 21)));
        out.push_back(call_of("", 1, spawn_of("child-a2", "par-first", oversized_grant(), 22)));
        out.push_back(call_of("", 1, spawn_of("child-b2", "par-second", leaf_grant(), 23)));
        out.push_back(call_of(mv3::digest('9'), 1, mv3::next_pub(first, 24)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published),
                                        verdict(Result::Conflict), verdict(Result::Published),
                                        verdict(Result::Conflict)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-first", "par-second"}, "after the batch over two parents");
    EXPECT_EQ(relation_state(stores.batch, "par-second").open_count, 2U);
    EXPECT_EQ(relation_state(stores.batch, "par-first").open_count, 1U);
}

// What a store holds in memory that a publication changes.
struct InMemoryState {
    std::vector<SqliteStoreShadowAccess::CachedRunRecordObservation> cached;
    std::vector<KeptRow>                                             kept;
    SqliteStoreShadowAccess::CodecProfileStateObservation            codec;
    std::vector<std::optional<std::string>>                          hints;
    bool operator==(const InMemoryState&) const = default;
};

InMemoryState in_memory_state(const SQLiteProgramTransitionStore& store, const std::vector<std::string>& runs) {
    InMemoryState state{SqliteStoreShadowAccess::cached_run_records(store), kept_of(store),
                        SqliteStoreShadowAccess::codec_profile_state(store), {}};
    for (const auto& run : runs) {
        const auto hint = store.own_head_hint(kBatchOwner, run);
        state.hints.push_back(hint ? std::optional<std::string>(hint->journal_record.id) : std::nullopt);
    }
    return state;
}

// A COMMIT that fails: every member is answered with that error (a member refused inside the batch as well), nothing
// in memory moves, nothing is durable, and the same batch again is answered as the calls one by one.
TEST(SqliteV3Batch, AFailedCommitAnswersEveryMemberWithItsErrorAndChangesNothing) {
    BatchAndOracle stores;
    const auto     parent = mv3::first_pub("par-fail", wide_parent_budget(), 10);
    const auto     other  = mv3::first_pub("run-other", mv3::solo_budget(), 11);
    stores.publish_on_both(parent);
    stores.publish_on_both(other);
    const auto parent_next = mv3::next_pub(parent, 20);
    stores.publish_on_both(parent_next, parent.journal_record.id);
    const std::vector<std::string> runs{"par-fail", "run-other", "child-fail-1", "child-fail-2"};
    const auto                     calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(parent_next.journal_record.id, 1, mv3::next_pub(parent_next, 30)));
        out.push_back(call_of("", 1, spawn_of("child-fail-1", "par-fail", leaf_grant(), 31)));
        out.push_back(call_of(mv3::digest('9'), 1, mv3::next_pub(other, 32)));  // refused inside the transaction
        out.push_back(call_of("", 1, spawn_of("child-fail-2", "par-fail", leaf_grant(), 33)));
        return out;
    };

    const auto bytes_before  = layout_of(stores.batch);
    const auto header_before = header_and_profiles_of(stores.batch);
    const auto memory_before = in_memory_state(stores.batch, runs);
    ASSERT_FALSE(memory_before.kept.empty()) << "nothing kept: the check of the kept table would check nothing";
    ASSERT_TRUE(memory_before.hints[0].has_value()) << "no own-head hint: its check would check nothing";
    {
        CommitCounter commits(db_of(stores.batch));
        commits.fail_next();
        const auto results = stores.batch.compare_publish_batch_sync(calls());
        EXPECT_EQ(commits.commits(), 1);
        ASSERT_EQ(results.size(), 4U);
        for (std::size_t i = 0; i < results.size(); ++i) {
            EXPECT_TRUE(results[i].error) << "member " << i << " was answered " << answer_of(results[i])
                                          << " after its COMMIT failed";
            EXPECT_EQ(results[i].error, results[0].error) << "member " << i << " got another error";
        }
    }
    EXPECT_EQ(in_memory_state(stores.batch, runs), memory_before) << "the batch changed memory before its COMMIT";
    EXPECT_EQ(layout_of(stores.batch), bytes_before) << "the failed batch left rows";
    EXPECT_EQ(header_and_profiles_of(stores.batch), header_before) << "the failed batch changed the header";
    {
        SQLiteProgramTransitionStore second(stores.dir.file("batch.db"), format_three());
        EXPECT_EQ(second.latest_sync(kBatchOwner, "par-fail")->id, parent_next.journal_record.id);
        EXPECT_FALSE(second.load_sync(kBatchOwner, "child-fail-1").has_value());
    }

    const auto oracle  = serial_results(stores.oracle, calls());
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-fail"}, "after the same batch again");
}

// 15.7: an end whose completion of its relation row is skipped (the row's version is not the one it expects) still
// publishes; it is not a refusal and takes no rollback to its savepoint.
TEST(SqliteV3Batch, AnEndWhoseCompletionIsSkippedStillPublishes) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-end", wide_parent_budget(), 10));
    const auto spawn = spawn_of("child-end", "par-end", leaf_grant(), 20);
    stores.publish_on_both(spawn);
    auto end       = mv3::terminal_pub(spawn, 30);
    auto completed = spawn.child_relations->spawn->child;
    completed.state           = ProgramChildState::Completed;
    completed.terminal_result = end.run_record.terminal_result();
    end.child_relations       = ProgramChildRelationPart{};
    constexpr std::uint64_t kNotTheRowsVersion = 7;
    end.child_relations->completion = ProgramChildRelationCompletion{"par-end", 1, kNotTheRowsVersion, completed};
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(spawn.journal_record.id, 1, end));
        out.push_back(call_of("", 1, spawn_of("child-after", "par-end", leaf_grant(), 31)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-end"}, "after the end");
    const auto state = relation_state(stores.batch, "par-end");
    ASSERT_EQ(state.rows.size(), 2U);
    EXPECT_EQ(state.rows[0].state, ProgramChildState::Dispatched) << "the skipped completion was applied";
    EXPECT_TRUE(stores.batch.load_sync(kBatchOwner, "child-end")->terminal_result().has_value());
}

// A script over four parents with a child each, two calls per parent and step: first publications, spawns that read a
// parent published earlier in the same batch, exact retries, a publication on a head that is not the head, ends whose
// completion applies or is skipped, and a spawn over its parent's budget. Through the batch call in batches of 1, 2
// and 8, every answer and the stored bytes after every batch equal the calls one by one.
std::vector<ProgramPublicationCall> differential_script() {
    std::vector<ProgramPublicationCall> script;
    std::vector<ProgramTransitionPublication> parents, children, seconds;
    for (int lane = 0; lane < 4; ++lane) {
        const auto parent = "par-script-" + std::to_string(lane);
        parents.push_back(mv3::first_pub(parent, wide_parent_budget(), 10 + lane));
        children.push_back(spawn_of("child-script-" + std::to_string(lane), parent, leaf_grant(), 20 + lane));
    }
    const auto end_of = [](const ProgramTransitionPublication& previous, const std::string& parent,
                           std::optional<std::uint64_t> row_version, std::int64_t time) {
        auto end       = mv3::terminal_pub(previous, time);
        auto completed = mv3::child_record(previous.run_record.run_id(), leaf_grant(), parent, 1,
                                           ProgramChildState::Completed);
        completed.terminal_result       = end.run_record.terminal_result();
        end.child_relations             = ProgramChildRelationPart{};
        end.child_relations->completion = ProgramChildRelationCompletion{parent, 1, row_version, completed};
        return end;
    };
    // Step 1: the parent's first publication and its child's spawn.
    for (int lane = 0; lane < 4; ++lane) {
        script.push_back(call_of("", 1, parents[lane]));
        script.push_back(call_of("", 1, children[lane]));
    }
    // Step 2: an exact retry of the parent's first publication; the child's next publication.
    std::vector<ProgramTransitionPublication> child_next;
    for (int lane = 0; lane < 4; ++lane) {
        child_next.push_back(mv3::next_pub(children[lane], 40 + lane));
        script.push_back(call_of("", 1, parents[lane]));
        script.push_back(call_of(children[lane].journal_record.id, 1, child_next[lane]));
    }
    // Step 3: the parent on a head that is not its head; the child's end, whose completion applies.
    for (int lane = 0; lane < 4; ++lane) {
        const auto parent = "par-script-" + std::to_string(lane);
        script.push_back(call_of(mv3::digest('9'), 1, mv3::next_pub(parents[lane], 50 + lane)));
        script.push_back(call_of(child_next[lane].journal_record.id, 1,
                                 end_of(child_next[lane], parent, std::nullopt, 60 + lane)));
    }
    // Step 4: the parent's next publication; a second child.
    std::vector<ProgramTransitionPublication> parent_next;
    for (int lane = 0; lane < 4; ++lane) {
        const auto parent = "par-script-" + std::to_string(lane);
        parent_next.push_back(mv3::next_pub(parents[lane], 70 + lane));
        seconds.push_back(spawn_of("second-script-" + std::to_string(lane), parent, leaf_grant(), 80 + lane));
        script.push_back(call_of(parents[lane].journal_record.id, 1, parent_next[lane]));
        script.push_back(call_of("", 1, seconds[lane]));
    }
    // Step 5: a spawn over the parent's budget; the second child's end, whose completion is skipped.
    for (int lane = 0; lane < 4; ++lane) {
        const auto parent = "par-script-" + std::to_string(lane);
        constexpr std::uint64_t kNotTheRowsVersion = 7;
        script.push_back(call_of("", 1, spawn_of("big-script-" + std::to_string(lane), parent, oversized_grant(),
                                                 90 + lane)));
        script.push_back(call_of(seconds[lane].journal_record.id, 1,
                                 end_of(seconds[lane], parent, kNotTheRowsVersion, 100 + lane)));
    }
    return script;
}

TEST(SqliteV3Batch, TheScriptThroughTheBatchGivesTheAnswersAndBytesOfTheCallsOneByOne) {
    for (const std::size_t batch_size : {std::size_t{1}, std::size_t{2}, std::size_t{8}}) {
        SCOPED_TRACE("batches of " + std::to_string(batch_size));
        BatchAndOracle stores;
        const auto     script = differential_script();
        std::vector<std::string> parents;
        for (int lane = 0; lane < 4; ++lane) parents.push_back("par-script-" + std::to_string(lane));
        std::vector<std::string> seen;
        for (std::size_t start = 0; start < script.size(); start += batch_size) {
            const auto end = std::min(script.size(), start + batch_size);
            std::vector<ProgramPublicationCall> chunk(script.begin() + static_cast<std::ptrdiff_t>(start),
                                                      script.begin() + static_cast<std::ptrdiff_t>(end));
            const auto oracle  = serial_results(stores.oracle, chunk);
            const auto results = stores.batch.compare_publish_batch_sync(chunk);
            EXPECT_EQ(answers_of(results), answers_of(oracle)) << "calls " << start << " to " << end;
            for (const auto& answer : answers_of(oracle)) seen.push_back(answer);
            stores.expect_same_state(parents, "after calls " + std::to_string(start) + " to " + std::to_string(end));
        }
        // The script exercises what it says it does.
        for (const auto expected : {Result::Published, Result::AlreadyPresent, Result::Conflict})
            EXPECT_NE(std::find(seen.begin(), seen.end(), verdict(expected)), seen.end()) << verdict(expected);
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Which errors of a member are its own. The second of three spawns throws, from inside its write (its rows are written,
// its compare-and-set is not), an error of each kind: a member's own error answers it alone and the others publish, as
// the calls one by one; any other error fails the batch: every member gets it and nothing is written.
// ---------------------------------------------------------------------------------------------------------------------

using Thrower = std::function<void()>;

std::vector<ProgramPublicationCall> three_spawns(const std::string& parent) {
    std::vector<ProgramPublicationCall> out;
    out.push_back(call_of("", 1, spawn_of(parent + "-one", parent, leaf_grant(), 20)));
    out.push_back(call_of("", 1, spawn_of(parent + "-two", parent, leaf_grant(), 21)));
    out.push_back(call_of("", 1, spawn_of(parent + "-three", parent, leaf_grant(), 22)));
    return out;
}

// Arms `thrower` inside the write of the batch's second member (the first member's write arms it for the next write).
void throw_in_second_member(SQLiteProgramTransitionStore& store, Thrower thrower) {
    SqliteStoreShadowAccess::set_next_before_cas_hook(store, [&store, thrower](sqlite3*) {
        SqliteStoreShadowAccess::set_next_before_cas_hook(store, [thrower](sqlite3*) { thrower(); });
    });
}

void expect_members_own(const Thrower& thrower, const std::string& expected_error) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-own", wide_parent_budget(), 10));
    const auto oracle = serial_results(stores.oracle, three_spawns("par-own"), [&](std::size_t i) {
        if (i == 1) SqliteStoreShadowAccess::set_next_before_cas_hook(stores.oracle, [thrower](sqlite3*) { thrower(); });
    });
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published), expected_error,
                                                            verdict(Result::Published)}));
    throw_in_second_member(stores.batch, thrower);
    const auto results = stores.batch.compare_publish_batch_sync(three_spawns("par-own"));
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-own"}, "after a member's own error");
}

void expect_batch_failed(const Thrower& thrower) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-fails", wide_parent_budget(), 10));
    const auto bytes_before = layout_of(stores.batch);
    const auto kept_before  = kept_of(stores.batch);
    throw_in_second_member(stores.batch, thrower);
    const auto results = stores.batch.compare_publish_batch_sync(three_spawns("par-fails"));
    ASSERT_EQ(results.size(), 3U);
    for (std::size_t i = 0; i < results.size(); ++i) {
        EXPECT_TRUE(results[i].error) << "member " << i << " was answered " << answer_of(results[i])
                                      << " after an error the batch cannot name";
        EXPECT_EQ(results[i].error, results[1].error) << "member " << i << " got another error";
    }
    EXPECT_EQ(layout_of(stores.batch), bytes_before) << "the failed batch left the first member's rows";
    EXPECT_EQ(kept_of(stores.batch), kept_before);
    EXPECT_FALSE(stores.batch.load_sync(kBatchOwner, "par-fails-one").has_value());
}

mv3::StageVerdict a_stage_verdict() {
    mv3::StageVerdict verdict;
    verdict.kind   = mv3::VerdictKind::UniqueKeyTaken;
    verdict.detail = "a refusal of the test";
    return verdict;
}

TEST(SqliteV3BatchOwnError, AStageRefusalIsTheMembersOwn) {
    expect_members_own([] { throw sv3::SqliteStageRefused(a_stage_verdict()); },
                       error_of_type<sv3::SqliteStageRefused>());
}
TEST(SqliteV3BatchOwnError, AnIntegerOutOfTheBindRangeIsTheMembersOwn) {
    expect_members_own([] { throw sv3::SqliteV3Error(sv3::SqliteV3ErrorReason::IntegerOutOfRange, "range"); },
                       error_of_type<sv3::SqliteV3Error>());
}
TEST(SqliteV3BatchOwnError, ABindAboveTheLengthLimitIsTheMembersOwn) {
    expect_members_own([] { throw sv3::SqliteV3Error(sv3::SqliteV3ErrorReason::BindLengthExceeded, "length"); },
                       error_of_type<sv3::SqliteV3Error>());
}
TEST(SqliteV3BatchOwnError, APlanRefusalIsTheMembersOwn) {
    expect_members_own([] { throw mv3::WriteRefused(mv3::RefusalReason::RunRefDisagrees, "refused"); },
                       error_of_type<mv3::WriteRefused>());
}
TEST(SqliteV3BatchOwnError, AStoredSegmentThatContradictsItselfIsTheMembersOwn) {
    expect_members_own([] { throw mv3::StoredSegmentCorrupt(mv3::CorruptReason::RefHeadId, "corrupt"); },
                       error_of_type<mv3::StoredSegmentCorrupt>());
}
TEST(SqliteV3BatchOwnError, AStoredHistoryThatContradictsItselfIsTheMembersOwn) {
    expect_members_own([] { throw mv3::HistoryCorrupt(mv3::HistoryReason::EventSequence, "history"); },
                       error_of_type<mv3::HistoryCorrupt>());
}
TEST(SqliteV3BatchOwnError, ARecordErrorAboutItsBytesIsTheMembersOwn) {
    expect_members_own([] { throw rv3::RecordV3Error(rv3::RecordV3ErrorCode::Truncated, "truncated"); },
                       error_of_type<rv3::RecordV3Error>());
}

TEST(SqliteV3BatchOtherError, APlainRuntimeErrorFailsTheBatch) {
    expect_batch_failed([] { throw std::runtime_error("disk I/O error"); });
}
TEST(SqliteV3BatchOtherError, AnAllocationFailureFailsTheBatch) {
    expect_batch_failed([] { throw std::bad_alloc(); });
}
TEST(SqliteV3BatchOtherError, APlainInvalidArgumentFailsTheBatch) {
    expect_batch_failed([] { throw std::invalid_argument("unclassified"); });
}
TEST(SqliteV3BatchOtherError, AStoreErrorThatIsNotALimitFailsTheBatch) {
    expect_batch_failed([] { throw sv3::SqliteV3Error(sv3::SqliteV3ErrorReason::TransactionNotActive, "state"); });
}
TEST(SqliteV3BatchOtherError, ARecordErrorAboutTheCodecSetupOrItsMemoryFailsTheBatch) {
    expect_batch_failed([] { throw rv3::RecordV3Error(rv3::RecordV3ErrorCode::AllocationFailed, "memory"); });
    expect_batch_failed([] { throw rv3::RecordV3Error(rv3::RecordV3ErrorCode::CodecUnavailable, "codec"); });
}
TEST(SqliteV3BatchOtherError, AnErrorOfNoStandardTypeFailsTheBatch) {
    expect_batch_failed([] { throw 7; });
}

// Constructed through the store's own paths, not thrown by a seam.

// A run whose stored head reference names another head than its head segment: its publication's read of its head is
// refused as corrupt; the batch's other member publishes.
TEST(SqliteV3BatchOwnError, AMemberWhoseStoredHeadIsCorruptIsRefusedAlone) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-batch-corrupt-");
    const auto corrupted = mv3::first_pub("run-corrupt", mv3::solo_budget(), 10);
    for (const auto* name : {"batch.db", "oracle.db"}) {
        SQLiteProgramTransitionStore writer(dir.file(name), format_three());
        ASSERT_EQ(writer.compare_publish_sync(kBatchOwner, "", 1, corrupted), Result::Published);
        sqlite3* const              db = db_of(writer);
        const sv3::SqliteLayoutSource source(db, 1);
        const auto                  owner = source.find_owner(kBatchOwner);
        ASSERT_TRUE(owner.has_value());
        const auto run = source.find_run(*owner, "run-corrupt");
        ASSERT_TRUE(run.has_value());
        const std::string sql = "UPDATE run_ref SET head_id = '" + mv3::digest('e') + "' WHERE owner_ordinal = " +
                                std::to_string(*owner) + " AND run_ordinal = " + std::to_string(*run) + ";";
        ASSERT_EQ(sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    }
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(corrupted.journal_record.id, 1, mv3::next_pub(corrupted, 20)));
        out.push_back(call_of("", 1, mv3::first_pub("run-sound", mv3::solo_budget(), 21)));
        return out;
    };
    SQLiteProgramTransitionStore oracle_store(dir.file("oracle.db"), format_three());
    SQLiteProgramTransitionStore batch_store(dir.file("batch.db"), format_three());
    const auto                   oracle = serial_results(oracle_store, calls());
    std::cout << "[corrupt head] one by one: " << answer_of(oracle[0]) << ", " << answer_of(oracle[1]) << std::endl;
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{error_of_type<mv3::StoredSegmentCorrupt>(),
                                                            verdict(Result::Published)}));
    const auto results = batch_store.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_EQ(layout_of(batch_store), layout_of(oracle_store));
    EXPECT_EQ(header_and_profiles_of(batch_store), header_and_profiles_of(oracle_store));
}

// At write format 2 the batch is the base class's: one call, and one COMMIT, per member.
TEST(SqliteV3Batch, AtWriteFormatTwoEachMemberIsItsOwnPublication) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v2-batch-");
    SQLiteProgramTransitionStore::Options               options;
    options.write_format = 2;
    SQLiteProgramTransitionStore store(dir.file("store.db"), options);
    std::vector<ProgramPublicationCall> calls;
    calls.push_back(call_of("", 1, mv3::first_pub("run-v2-a", mv3::solo_budget(), 10)));
    calls.push_back(call_of("", 1, mv3::first_pub("run-v2-b", mv3::solo_budget(), 11)));
    CommitCounter commits(db_of(store));
    const auto    results = store.compare_publish_batch_sync(std::move(calls));
    EXPECT_EQ(answers_of(results),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    EXPECT_EQ(commits.commits(), 2);
}

// ---------------------------------------------------------------------------------------------------------------------
// Nothing after the COMMIT fails a publication: every allocation the store makes after its COMMIT fails, and the call
// still answers Published, as a second store instance reads.
// ---------------------------------------------------------------------------------------------------------------------

// Arms the failing allocations from the next COMMIT of `db` (SQLite calls the hook inside that COMMIT) until disarmed.
class FailAllocationsFromTheNextCommit {
public:
    explicit FailAllocationsFromTheNextCommit(sqlite3* db) : db_(db) {
        (void)sqlite3_commit_hook(db_, &FailAllocationsFromTheNextCommit::on_commit, this);
    }
    ~FailAllocationsFromTheNextCommit() {
        disarm();
        (void)sqlite3_commit_hook(db_, nullptr, nullptr);
    }
    FailAllocationsFromTheNextCommit(const FailAllocationsFromTheNextCommit&)            = delete;
    FailAllocationsFromTheNextCommit& operator=(const FailAllocationsFromTheNextCommit&) = delete;

    void arm() noexcept { armed_ = true; }
    void disarm() noexcept { failing_allocations::failing.store(false, std::memory_order_relaxed); }
    bool fired() const noexcept { return fired_; }

private:
    static int on_commit(void* self) {
        auto* guard = static_cast<FailAllocationsFromTheNextCommit*>(self);
        if (guard->armed_) {
            guard->armed_ = false;
            guard->fired_ = true;
            failing_allocations::failing.store(true, std::memory_order_relaxed);
        }
        return 0;
    }

    sqlite3* db_    = nullptr;
    bool     armed_ = false;
    bool     fired_ = false;
};

TEST(SqliteV3Batch, NoAllocationAfterTheCommitFailsASinglePublication) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-oom-single-");
    const std::string                                  path   = dir.file("store.db");
    const auto                                         parent = mv3::first_pub("par-oom", wide_parent_budget(), 10);
    const auto                                         next   = mv3::next_pub(parent, 20);
    SQLiteProgramTransitionStore                       store(path, format_three());
    ASSERT_EQ(store.compare_publish_sync(kBatchOwner, "", 1, parent), Result::Published);
    std::optional<Result> verdict;
    bool                  threw = false;
    {
        FailAllocationsFromTheNextCommit failing(db_of(store));
        failing.arm();
        try {
            verdict = store.compare_publish_sync(kBatchOwner, parent.journal_record.id, 1, next);
        } catch (...) {
            threw = true;
        }
        failing.disarm();
        EXPECT_TRUE(failing.fired()) << "the publication did not commit";
    }
    EXPECT_FALSE(threw) << "a publication that committed was answered with an error";
    EXPECT_EQ(verdict, std::optional<Result>(Result::Published));
    SQLiteProgramTransitionStore second(path, format_three());
    ASSERT_TRUE(second.latest_sync(kBatchOwner, "par-oom").has_value());
    EXPECT_EQ(second.latest_sync(kBatchOwner, "par-oom")->id, next.journal_record.id);
}

TEST(SqliteV3Batch, NoAllocationAfterTheSharedCommitFailsABatchMember) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-oom-batch-");
    const std::string                                  path   = dir.file("store.db");
    const auto                                         parent = mv3::first_pub("par-oom", wide_parent_budget(), 10);
    const auto                                         next   = mv3::next_pub(parent, 20);
    SQLiteProgramTransitionStore                       store(path, format_three());
    ASSERT_EQ(store.compare_publish_sync(kBatchOwner, "", 1, parent), Result::Published);
    std::vector<ProgramPublicationCall> calls;
    calls.push_back(call_of(parent.journal_record.id, 1, next));
    calls.push_back(call_of("", 1, spawn_of("child-oom", "par-oom", leaf_grant(), 21)));
    std::vector<ProgramPublicationMemberResult> results;
    {
        FailAllocationsFromTheNextCommit failing(db_of(store));
        failing.arm();
        results = store.compare_publish_batch_sync(std::move(calls));
        failing.disarm();
        EXPECT_TRUE(failing.fired()) << "the batch did not commit";
    }
    EXPECT_EQ(answers_of(results),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}))
        << "a member whose rows are durable was answered with an error";
    SQLiteProgramTransitionStore second(path, format_three());
    ASSERT_TRUE(second.latest_sync(kBatchOwner, "par-oom").has_value());
    EXPECT_EQ(second.latest_sync(kBatchOwner, "par-oom")->id, next.journal_record.id);
    EXPECT_TRUE(second.load_sync(kBatchOwner, "child-oom").has_value());
}

// ---------------------------------------------------------------------------------------------------------------------
// A run whose head is still in the older record layout, in a store opened at write format 3: its publication is refused
// as the single call refuses it, and the batch's other member publishes in the same COMMIT.
// ---------------------------------------------------------------------------------------------------------------------

TEST(SqliteV3Batch, AMemberWhoseRunIsInTheOlderLayoutIsSeededAlongsideNewRuns) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-batch-older-");
    const auto old_run  = mv3::first_pub("run-older", mv3::solo_budget(), 10);
    const auto next_old = mv3::next_pub(old_run, 20);
    for (const auto* name : {"batch.db", "oracle.db"}) {
        SQLiteProgramTransitionStore::Options older;
        older.write_format = 2;
        SQLiteProgramTransitionStore writer(dir.file(name), older);
        ASSERT_EQ(writer.compare_publish_sync(kBatchOwner, "", 1, old_run), Result::Published);
    }
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(old_run.journal_record.id, 1, next_old));
        out.push_back(call_of("", 1, mv3::first_pub("run-newer", mv3::solo_budget(), 21)));
        return out;
    };
    SQLiteProgramTransitionStore oracle_store(dir.file("oracle.db"), format_three());
    SQLiteProgramTransitionStore batch_store(dir.file("batch.db"), format_three());
    const auto                   oracle = serial_results(oracle_store, calls());
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    CommitCounter commits(db_of(batch_store));
    const auto    results = batch_store.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_EQ(commits.commits(), 1);
    EXPECT_EQ(layout_of(batch_store), layout_of(oracle_store));
    EXPECT_EQ(header_and_profiles_of(batch_store), header_and_profiles_of(oracle_store));
    EXPECT_EQ(batch_store.latest_sync(kBatchOwner, "run-older")->id, next_old.journal_record.id);
    const auto batch_events  = batch_store.load_events_sync(kBatchOwner, "run-older", 0);
    const auto oracle_events = oracle_store.load_events_sync(kBatchOwner, "run-older", 0);
    ASSERT_EQ(batch_events.size(), oracle_events.size());
    for (std::size_t i = 0; i < batch_events.size(); ++i) {
        EXPECT_EQ(batch_events[i].serialize_canonical(), oracle_events[i].serialize_canonical()) << "index " << i;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// A member reads the run refs and the lineage refs it is validated against at its turn, after the earlier members.
// ---------------------------------------------------------------------------------------------------------------------

// The parent's next publication with its remaining model tokens spent down to `tokens_left`.
ProgramTransitionPublication spend_pub(const ProgramTransitionPublication& previous, std::uint64_t tokens_left,
                                       std::int64_t time) {
    const auto& prev      = previous.run_record;
    auto        remaining = prev.remaining_budget();
    remaining.model_tokens = tokens_left;
    auto journal = ProgramJournalRecord::create({previous.journal_record.id, prev.run_id(), mv3::digest('1'),
                                                 mv3::digest('2'), previous.journal_record.sequence + 1,
                                                 prev.continuation(), remaining,
                                                 previous.journal_record.inflight_reservation,
                                                 previous.journal_record.core_checkpoint, time});
    auto publication = mv3::with_run_data(mv3::next_pub(previous, time), [&](ProgramRunRecordData& data) {
        data.remaining_budget = remaining;
        data.journal_head     = journal.id;
    });
    publication.journal_record = std::move(journal);
    return publication;
}

// The parent spends its tokens below a child's grant, then a spawn under it: the spawn reads the parent's run ref at its
// turn and is refused on the head the first member wrote, as the calls one by one refuse it.
TEST(SqliteV3Batch, ASpawnIsPlannedOnTheParentRunHeadAnEarlierMemberWrote) {
    BatchAndOracle stores;
    const auto     parent = mv3::first_pub("par-spend", wide_parent_budget(), 10);
    stores.publish_on_both(parent);
    ASSERT_FALSE(kept_of(stores.batch).empty()) << "nothing kept before the batch";
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(parent.journal_record.id, 1, spend_pub(parent, leaf_grant().model_tokens - 1, 20)));
        out.push_back(call_of("", 1, spawn_of("child-spend", "par-spend", leaf_grant(), 21)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Conflict)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-spend"}, "after the spend and the spawn");
}

RunBudget debit_fork_budget(RunBudget source, const RunBudget& grant) {
    source.wall_time_ms -= grant.wall_time_ms;
    source.model_tokens -= grant.model_tokens;
    source.monetary_microunits -= grant.monetary_microunits;
    source.max_program_operations -= grant.max_program_operations;
    source.max_core_steps -= grant.max_core_steps;
    source.max_dynamic_compiles -= grant.max_dynamic_compiles;
    source.max_child_depth -= grant.max_child_depth;
    source.max_total_children -= grant.max_total_children;
    return source;
}

// A fork of `source_run`, whose lineage head is `source_lineage`: its first publication debits that head.
ProgramTransitionPublication fork_of(const ProgramRunRecord& source_run, const ProgramRunLineage& source_lineage,
                                     const std::string& fork_run_id, std::int64_t fork_ms) {
    const neograph::json resume{{"result", "recorded"}};
    const auto grant   = leaf_grant();
    const auto receipt = ForkCompatibilityReceipt(ForkCompatibilityReceiptData{
                                                      kBatchOwner, source_run.run_id(), source_run.program_version_id(),
                                                      "checkpoint-1", source_run.program_version_id(),
                                                      ForkCompatibilityStatus::Compatible, {}})
                             .with_initial_resume_binding(std::string("effect-call"), resume);
    auto fork = mv3::with_run_data(mv3::first_pub(fork_run_id, grant, fork_ms), [&](ProgramRunRecordData& data) {
        data.fork_receipt                   = receipt;
        data.fork_source_run_id             = source_run.run_id();
        data.fork_source_program_version_id = source_run.program_version_id();
        data.fork_source_checkpoint_id      = "checkpoint-1";
        data.pending_effect = mv3::pending_effect().submit("effect-call", "effect-one", resume, fork_ms).value;
    });
    fork.migration_plan = MigrationPlan::create(MigrationPlanData{
        source_run.program_version_id(), fork.run_record.program_version_id(), kBatchOwner,
        MigrationCompatibility::ForkCompatible, {}, {}, {}});
    mv3::attach_initial_lineage(fork);
    fork.fork_source_lineage = ProgramRunLineage::create(ProgramRunLineageData{
        kBatchOwner, source_lineage.lineage_id(), source_lineage.root_run_id(), source_lineage.active_generation(),
        source_lineage.active_generation_id(), source_lineage.active_run_record_id(),
        source_lineage.active_journal_head(),
        debit_fork_budget(source_lineage.remaining_budget(), fork.journal_record.remaining_budget),
        source_lineage.inflight_reservation(), source_lineage.id(), source_lineage.created_at_ms(), fork_ms,
        source_lineage.committed_descendant_budget()});
    return fork;
}

// Two members that extend one lineage: the source run's next publication moves the lineage head, then a fork debits
// that head as the first member left it; the fork reads the lineage ref at its turn, as the calls one by one do.
TEST(SqliteV3Batch, AForkIsPlannedOnTheLineageHeadAnEarlierMemberWrote) {
    BatchAndOracle stores;
    auto           source = mv3::first_pub("run-source", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(source);
    stores.publish_on_both(source);
    auto interrupted = mv3::interrupted_effect_pub(source, 20);
    mv3::attach_same_generation_lineage(interrupted, *source.run_lineage);
    const auto fork  = fork_of(interrupted.run_record, *interrupted.run_lineage, "run-fork", 30);
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of(source.journal_record.id, 1, interrupted));
        out.push_back(call_of("", 1, fork));
        return out;
    };
    stores.reset_checks();
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({}, "after the source's publication and the fork");
    // A fork's source is interrupted, and an interrupted run's record carries its result: the source keeps no hint.
    EXPECT_EQ(hint_of(stores.oracle, "run-source"), "none");
    stores.expect_same_hints({"run-source", "run-fork"}, "after the source's publication and the fork");
    stores.expect_same_checks("after the source's publication and the fork");
    const auto lineage = stores.batch.load_lineage_sync(kBatchOwner, source.run_lineage->lineage_id());
    ASSERT_TRUE(lineage.has_value());
    EXPECT_EQ(lineage->id(), fork.fork_source_lineage->id()) << "the fork did not debit the head the first member wrote";
}

// The store header is raised to write format 3 by the batch's first member that publishes, not by a member rolled back
// to its savepoint: on a fresh store the first member's compare-and-set matches no row and the second publishes. The
// header and the codec profiles then equal those of the calls one by one.
TEST(SqliteV3Batch, TheStoreHeaderIsRaisedByTheFirstMemberThatPublishes) {
    BatchAndOracle stores(format_three(), /*start_header_at_v2=*/true);
    const auto     written_format = format_three().write_format;
    ASSERT_LT(header_write_format(stores.batch), written_format) << "a fresh store already holds the write format";
    ASSERT_EQ(header_write_format(stores.oracle), header_write_format(stores.batch));
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        out.push_back(call_of("", 1, mv3::first_pub("run-head-a", mv3::solo_budget(), 10)));
        out.push_back(call_of("", 1, mv3::first_pub("run-head-b", mv3::solo_budget(), 11)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls(), [&](std::size_t i) {
        if (i == 0) SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.oracle);
    });
    ASSERT_EQ(kinds_of(oracle),
              (std::vector<std::string>{error_of_type<sv3::SqliteStageRefused>(), verdict(Result::Published)}));
    SqliteStoreShadowAccess::force_next_cas_zero_rows(stores.batch);
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    EXPECT_EQ(header_write_format(stores.batch), written_format);
    stores.expect_same_state({}, "after a rolled-back first member and a published second");
}

// Three spawns of one parent whose relation head is kept before the batch: each member reads the parent's relation
// stream at its turn, so the second and the third are planned on the heads their predecessors wrote, as one by one; a
// later member that read the stream as it was before an earlier member's statements would be refused or answered
// otherwise, and the answers (with their reasons), the bytes and the kept frames would differ.
TEST(SqliteV3Batch, ThreeSpawnsOfAParentWithAKeptHeadArePlannedOnTheHeadsBeforeThem) {
    BatchAndOracle stores;
    stores.publish_on_both(mv3::first_pub("par-kept3", wide_parent_budget(), 10));
    stores.publish_on_both(spawn_of("child-k0", "par-kept3", leaf_grant(), 15));
    ASSERT_FALSE(kept_of(stores.batch).empty()) << "nothing kept before the batch";
    const auto calls = [&] {
        std::vector<ProgramPublicationCall> out;
        for (int i = 1; i <= 3; ++i)
            out.push_back(call_of("", 1, spawn_of("child-k" + std::to_string(i), "par-kept3", leaf_grant(), 20 + i)));
        return out;
    };
    const auto oracle = serial_results(stores.oracle, calls());
    ASSERT_EQ(kinds_of(oracle), (std::vector<std::string>(3, verdict(Result::Published))));
    const auto results = stores.batch.compare_publish_batch_sync(calls());
    EXPECT_EQ(answers_of(results), answers_of(oracle));
    stores.expect_same_state({"par-kept3"}, "after three spawns of a parent with a kept head");
    const auto head = stores.batch.load_child_relation_head_sync(kBatchOwner, "par-kept3");
    ASSERT_TRUE(head.has_value());
    EXPECT_EQ(head->epoch(), 4U);
    EXPECT_EQ(head->open_count(), 4U);
}

// Random batches over a set of runs against the same members made one by one on a second store, from a seed: after
// every batch the answers, the stored rows, the own-head hints and the reads of the stored histories each member's
// evaluation made are equal. The members are increments (with and without a command), ends, members refused before
// any state is read, members refused on a head that is not their run's, first publications of new runs, and once a
// fork of an interrupted source. The stores' hints hold fewer runs than the test has, so that a member's publication
// can take the place of a later member's hint.
TEST(SqliteV3Batch, RandomBatchesGiveTheAnswersRowsHintsAndChecksOfTheMembersMadeOneByOne) {
    enum Kind { Increment, IncrementWithCommand, End, RefusedBeforeAnyRead, RefusedOnHead, NewRun, Fork, KindCount };
    constexpr int           kRounds        = 12;
    constexpr std::size_t   kRuns          = 5;
    constexpr std::size_t   kHintCapacity  = 2;
    constexpr std::size_t   kMaxMembers    = 4;
    std::map<int, int>      published_by_kind;
    std::map<int, int>      members_by_kind;
    std::uint64_t           displaced = 0;
    for (const std::uint32_t seed : {1U, 2U, 3U}) {
        SCOPED_TRACE("seed " + std::to_string(seed));
        std::mt19937 random(seed);
        auto         options           = format_three();
        options.own_head_hint_capacity = kHintCapacity;
        BatchAndOracle stores(options);
        std::int64_t   time = 10;
        struct Run {
            ProgramTransitionPublication head;
            std::uint64_t                commands = 0;
        };
        std::map<std::string, Run> live;  // the runs that can still publish
        std::vector<std::string>   runs;  // every run whose hint is compared
        for (std::size_t i = 0; i < kRuns; ++i) {
            const std::string id    = "run-random-" + std::to_string(i);
            auto              first = mv3::first_pub(id, mv3::solo_budget(), time++);
            stores.publish_on_both(first);
            live.emplace(id, Run{std::move(first), 0});
            runs.push_back(id);
        }
        auto source = mv3::first_pub("run-random-source", mv3::parent_budget(), time++);
        mv3::attach_initial_lineage(source);
        stores.publish_on_both(source);
        auto interrupted = mv3::interrupted_effect_pub(source, time++);
        mv3::attach_same_generation_lineage(interrupted, *source.run_lineage);
        stores.publish_on_both(interrupted, source.journal_record.id);
        runs.push_back("run-random-source");
        runs.push_back("run-random-fork");
        const int fork_round = std::uniform_int_distribution<int>(0, kRounds - 1)(random);
        int       new_runs   = 0;

        for (int round = 0; round < kRounds; ++round) {
            SCOPED_TRACE("round " + std::to_string(round));
            std::vector<std::string> ids;
            for (const auto& [id, run] : live) ids.push_back(id);
            std::shuffle(ids.begin(), ids.end(), random);
            const auto count =
                std::min(ids.size(), std::uniform_int_distribution<std::size_t>(1, kMaxMembers)(random));
            std::vector<ProgramPublicationCall> calls;
            std::vector<std::pair<std::string, Kind>> members;  // the run each member publishes, and its kind
            for (std::size_t m = 0; m < count; ++m) {
                const auto& id   = ids[m];
                const auto& run  = live.at(id);
                const auto  kind = static_cast<Kind>(std::uniform_int_distribution<int>(0, NewRun)(random));
                switch (kind) {
                    case Increment:
                        calls.push_back(call_of(run.head.journal_record.id, 1, mv3::next_pub(run.head, time++)));
                        members.emplace_back(id, kind);
                        break;
                    case IncrementWithCommand:
                        calls.push_back(
                            call_of(run.head.journal_record.id, 1, mv3::keep_pub(run.head, time++, run.commands + 1)));
                        members.emplace_back(id, kind);
                        break;
                    case End:
                        calls.push_back(call_of(run.head.journal_record.id, 1, mv3::terminal_pub(run.head, time++)));
                        members.emplace_back(id, kind);
                        break;
                    case RefusedBeforeAnyRead:
                        calls.push_back(call_of(run.head.journal_record.id, 0, mv3::next_pub(run.head, time++)));
                        members.emplace_back(id, kind);
                        break;
                    case RefusedOnHead:
                        calls.push_back(call_of(mv3::digest('9'), 1, mv3::next_pub(run.head, time++)));
                        members.emplace_back(id, kind);
                        break;
                    default: {
                        const std::string fresh = "run-random-new-" + std::to_string(new_runs++);
                        calls.push_back(call_of("", 1, mv3::first_pub(fresh, mv3::solo_budget(), time++)));
                        members.emplace_back(fresh, NewRun);
                        runs.push_back(fresh);
                        break;
                    }
                }
            }
            if (round == fork_round) {
                const auto at = std::uniform_int_distribution<std::size_t>(0, calls.size())(random);
                calls.insert(calls.begin() + static_cast<std::ptrdiff_t>(at),
                             call_of("", 1, fork_of(interrupted.run_record, *interrupted.run_lineage,
                                                    "run-random-fork", time++)));
                members.insert(members.begin() + static_cast<std::ptrdiff_t>(at),
                               std::pair<std::string, Kind>("run-random-fork", Fork));
            }
            if (calls.empty()) {
                const std::string fresh = "run-random-new-" + std::to_string(new_runs++);
                calls.push_back(call_of("", 1, mv3::first_pub(fresh, mv3::solo_budget(), time++)));
                members.emplace_back(fresh, NewRun);
                runs.push_back(fresh);
            }

            const auto before = SqliteStoreShadowAccess::batch_hint_counts(stores.batch);
            stores.reset_checks();
            const auto oracle  = serial_results(stores.oracle, calls);
            const auto results = stores.batch.compare_publish_batch_sync(calls);
            EXPECT_EQ(answers_of(results), answers_of(oracle));
            stores.expect_same_state({}, "after the batch");
            stores.expect_same_hints(runs, "after the batch");
            stores.expect_same_checks("after the batch");
            displaced += SqliteStoreShadowAccess::batch_hint_counts(stores.batch).stored_hint_not_one_by_one -
                         before.stored_hint_not_one_by_one;
            if (::testing::Test::HasFailure()) return;

            // The runs as the calls one by one left them.
            for (std::size_t m = 0; m < members.size(); ++m) {
                const auto& [id, kind] = members[m];
                ++members_by_kind[kind];
                if (oracle[m].error || oracle[m].result != Result::Published) continue;
                ++published_by_kind[kind];
                switch (kind) {
                    case Increment:
                    case IncrementWithCommand: {
                        auto& run = live.at(id);
                        run.head  = calls[m].publication;
                        if (kind == IncrementWithCommand) ++run.commands;
                        break;
                    }
                    case End: live.erase(id); break;
                    case NewRun: live.emplace(id, Run{calls[m].publication, 0}); break;
                    default: break;
                }
            }
        }
    }
    std::cout << "[random batches] members (published) by kind:";
    for (int kind = 0; kind < KindCount; ++kind)
        std::cout << " " << kind << ": " << members_by_kind[kind] << " (" << published_by_kind[kind] << ")";
    std::cout << "; members whose stored hint the calls one by one would not have left: " << displaced << std::endl;
    // What the test is to compare happened at all.
    EXPECT_GT(published_by_kind[Increment], 0);
    EXPECT_GT(published_by_kind[IncrementWithCommand], 0);
    EXPECT_GT(published_by_kind[End], 0);
    EXPECT_GT(members_by_kind[RefusedBeforeAnyRead], 0);
    EXPECT_GT(members_by_kind[RefusedOnHead], 0);
    EXPECT_GT(published_by_kind[Fork], 0);
    EXPECT_GT(displaced, 0U) << "no member's stored hint was one the calls one by one would not have left";
}

TEST(SqliteV3Batch, SeededV2StreamContinuedInSameBatchAndSavepointRollbackPreservesV2) {
    const neograph::graph::test_support::UniqueTempDir dir("neograph-sqlite-v3-batch-seed-");
    const std::string                                  db_path = dir.file("store.db");

    SQLiteProgramTransitionStore::Options v2_opts;
    v2_opts.write_format = 2;

    auto stay1 = mv3::first_pub("batch-stay-v2", mv3::solo_budget(), 10);
    mv3::attach_initial_lineage(stay1);

    auto seed1 = mv3::first_pub("batch-seed-run", mv3::parent_budget(), 10);
    mv3::attach_initial_lineage(seed1);

    auto par1 = mv3::first_pub("batch-seed-parent", wide_parent_budget(), 10);
    mv3::attach_initial_lineage(par1);
    const auto kid0_row =
        mv3::child_record("kid-0", leaf_grant(), "batch-seed-parent", 1, ProgramChildState::Dispatched);

    {
        SQLiteProgramTransitionStore v2_store(db_path, v2_opts);
        ASSERT_EQ(v2_store.compare_publish_sync(kBatchOwner, "", 1, stay1), Result::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kBatchOwner, "", 1, seed1), Result::Published);
        ASSERT_EQ(v2_store.compare_publish_sync(kBatchOwner, "", 1, par1), Result::Published);
        ASSERT_EQ(v2_store.insert_child_relation_sync(kBatchOwner, "batch-seed-parent", 1, kid0_row).status,
                  ProgramChildRelationStatus::Applied);
    }

    SQLiteProgramTransitionStore store(db_path, format_three());
    auto                         stay2 = mv3::next_pub(stay1, 20);
    mv3::attach_same_generation_lineage(stay2, *stay1.run_lineage);
    auto seed2 = mv3::next_pub(seed1, 20);
    mv3::attach_same_generation_lineage(seed2, *seed1.run_lineage);
    auto child_s1 = spawn_of("child-s1", "batch-seed-parent", leaf_grant(), 21);
    auto child_s2 = spawn_of("child-s2", "batch-seed-parent", leaf_grant(), 22);

    // Batch 1: Member 0 hits forced 0-row CAS and rolls back to savepoint, leaving batch-stay-v2 pure v2;
    // Member 1 seeds batch-seed-run; Member 2 seeds batch-seed-parent relation stream; Member 3 continues
    // that now-V3Seeded relation stream inside the SAME batch.
    SqliteStoreShadowAccess::force_next_cas_zero_rows(store);
    std::vector<ProgramPublicationCall> batch1;
    batch1.push_back(call_of(stay1.journal_record.id, 1, stay2));
    batch1.push_back(call_of(seed1.journal_record.id, 1, seed2));
    batch1.push_back(call_of("", 1, child_s1));
    batch1.push_back(call_of("", 1, child_s2));
    const auto r1 = store.compare_publish_batch_sync(std::move(batch1));
    EXPECT_EQ(kinds_of(r1),
              (std::vector<std::string>{error_of_type<sv3::SqliteStageRefused>(), verdict(Result::Published),
                                        verdict(Result::Published), verdict(Result::Published)}));

    // Verify batch-stay-v2 stayed pure V2 while batch-seed-run and batch-seed-parent seeded & advanced cleanly.
    sqlite3* db = db_of(store);
    {
        sqlite3_stmt* stmt = nullptr;
        ASSERT_EQ(sqlite3_prepare_v2(db,
                                     "SELECT COUNT(*) FROM run_ref rr JOIN run r ON r.ordinal = rr.run_ordinal "
                                     "WHERE r.run_id = 'batch-stay-v2';",
                                     -1, &stmt, nullptr),
                  SQLITE_OK);
        ASSERT_EQ(sqlite3_step(stmt), SQLITE_ROW);
        EXPECT_EQ(sqlite3_column_int64(stmt, 0), 0);
        sqlite3_finalize(stmt);
    }
    EXPECT_EQ(store.load_child_relations_sync(kBatchOwner, "batch-seed-parent", false).size(), 3U);
    EXPECT_NO_THROW(store.verify_stored_history_sync(kBatchOwner, "batch-seed-run"));
    EXPECT_NO_THROW(store.verify_stored_history_sync(kBatchOwner, "batch-stay-v2"));

    // Batch 2: continue now-V3Seeded batch-seed-run alongside seeding batch-stay-v2.
    auto seed3 = mv3::next_pub(seed2, 30);
    mv3::attach_same_generation_lineage(seed3, *seed2.run_lineage);
    std::vector<ProgramPublicationCall> batch2;
    batch2.push_back(call_of(seed2.journal_record.id, 1, seed3));
    batch2.push_back(call_of(stay1.journal_record.id, 1, stay2));
    const auto r2 = store.compare_publish_batch_sync(std::move(batch2));
    EXPECT_EQ(kinds_of(r2), (std::vector<std::string>{verdict(Result::Published), verdict(Result::Published)}));
    EXPECT_NO_THROW(store.verify_stored_history_sync(kBatchOwner, "batch-seed-run"));
    EXPECT_NO_THROW(store.verify_stored_history_sync(kBatchOwner, "batch-stay-v2"));
}

}  // namespace
}  // namespace neograph::program

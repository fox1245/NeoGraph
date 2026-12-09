// The SQLite checkpoint store in a build without threads (NEOGRAPH_THREADS=OFF), which cannot build the tests (they
// need OS threads): such a store has no commit queue. Its asynchronous writes keep the base class's calls, which
// refuse with SynchronousCheckpointStoreUnavailable and make no queue and no thread; its synchronous calls store and
// read as in any build. Run as `neograph_sqlite_without_threads_check <scratch directory>`; exit code 0 when every
// check holds, otherwise the number of the first check that failed.

#include <neograph/graph/checkpoint.h>
#include <neograph/graph/sqlite_checkpoint.h>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>

using namespace neograph;
using namespace neograph::graph;

namespace {

Checkpoint make_checkpoint(const std::string& thread_id) {
    Checkpoint cp;
    cp.id              = Checkpoint::generate_id();
    cp.thread_id       = thread_id;
    cp.current_node    = "node";
    cp.next_nodes      = {"__end__"};
    cp.interrupt_phase = CheckpointPhase::Completed;
    cp.channel_values  = json{{"channels", json{{"value", json{{"value", 1}, {"version", 1}}}}},
                              {"global_version", 1}};
    return cp;
}

PendingWrite make_write(const std::string& task_id) {
    PendingWrite pw;
    pw.task_id   = task_id;
    pw.task_path = task_id;
    pw.node_name = "node";
    pw.writes    = json::array({json{{"channel", "log"}, {"value", json::array({1})}}});
    pw.sends     = json::array();
    return pw;
}

int fail(int check, const char* what) {
    std::fprintf(stderr, "check %d failed: %s\n", check, what);
    return check;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) return fail(100, "usage: neograph_sqlite_without_threads_check <scratch directory>");
    const std::filesystem::path scratch(argv[1]);
    std::filesystem::create_directories(scratch);
    const auto path = (scratch / "store.sqlite").string();
    for (const auto* suffix : {"", "-wal", "-shm"}) std::filesystem::remove(path + suffix);

    using Access = test_access::SqliteCheckpointStoreTestAccess;
    // Opened as a host opens it: in a build with threads this store has the commit queue.
    auto       store  = std::make_shared<SqliteCheckpointStore>(path);
    const auto thread = std::string("t-without-threads");
    const auto parent = make_checkpoint(thread);
    store->save(parent);
    const auto latest = store->load_latest(thread);
    if (!latest || latest->id != parent.id) return fail(1, "a synchronous save did not read back");
    store->put_writes(thread, parent.id, make_write("sync"));
    if (store->get_writes(thread, parent.id).size() != 1) return fail(2, "a synchronous pending write was not stored");

    asio::io_context   io;
    std::exception_ptr error;
    bool               ended = false;
    const auto         async_write = make_write("async");
    asio::co_spawn(io, store->put_writes_async(thread, parent.id, async_write), [&](std::exception_ptr e) {
        error = e;
        ended = true;
    });
    io.run();
    if (!ended) return fail(3, "the asynchronous write did not end");
    if (!error) return fail(4, "the asynchronous write was not refused");
    try {
        std::rethrow_exception(error);
    } catch (const SynchronousCheckpointStoreUnavailable&) {
    } catch (...) {
        return fail(5, "the asynchronous write was refused with another error");
    }
    if (Access::commit_queue_made(*store)) return fail(6, "the store made a commit queue");
    if (Access::commit_queue_threads(*store) != 0) return fail(7, "the store started a thread");
    if (store->get_writes(thread, parent.id).size() != 1) return fail(8, "the refused write was stored");
    std::puts("the SQLite checkpoint store without threads: every check holds");
    return 0;
}

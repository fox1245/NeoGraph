// The commit queue of a Program transition store: asynchronous publications that callers make while an earlier batch
// runs share one transaction and one flush (the store's compare_publish_batch_sync), and each keeps its own answer.
#pragma once

#include <neograph/api.h>
#include <neograph/program/transition_store.h>

#include "../core/process_generation.h"
#include "vouched_text.h"

#include <asio/awaitable.hpp>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace neograph::program::detail {

/// A member of a batch whose preparation was made: the checks a publication passes before any state is read, and its
/// vouched canonical text (absent: refused there, answered Conflict); or the member's own error of that preparation.
struct PreparedPublicationCall {
    ProgramPublicationCall                call;
    std::optional<record_v3::VouchedText> vouched;
    std::exception_ptr                    error;
};

/// The store's batch over prepared members (one transaction, as compare_publish_batch_sync after its own preparation).
using PreparedBatch = std::vector<ProgramPublicationMemberResult> (*)(SyncProgramTransitionStore&,
                                                                      std::vector<PreparedPublicationCall>);

/// The caps of one batch. Each splits a batch and never delays one: a batch is what is queued when the previous one
/// ended, up to these.
struct PublicationQueueCaps {
    /// The most publications one transaction takes; at least 1.
    std::size_t max_batch_members = 0;
    /// The most bytes of publication text one transaction takes; at least 1. The first publication of a batch is taken
    /// whatever its size.
    std::size_t max_batch_bytes = 0;
};

#if defined(NEOGRAPH_PROGRAM_TESTING)
/// Seams of the queue for tests (the testing build only). Each runs outside the queue's lock unless it says otherwise.
/// The drain's hooks run on its thread: they may block (the drain waits) or throw (an error of the drain itself), except
/// `waiting`, `after_batch` and `idle`, which the drain calls where it has no publication to answer a throw with,
/// through a call that does not let one pass (a throw ends the process).
struct PublicationQueueTestHooks {
    /// On the caller's thread, right after the queue's lock was released with its publication in the queue: from then
    /// on the drain may take it and answer it, and its caller may destroy the store before this returns.
    std::function<void()> visible;
    /// On the caller's thread, last of all before it returns from queuing (a copy taken under the queue's lock).
    std::function<void()> enqueued;
    /// On the drain's thread with the queue's lock held, when it finds nothing to take and is about to wait: a
    /// publication queued after this has to wake it. It must not block, throw or call the store.
    std::function<void()> waiting;
    /// On the caller's thread that woke the drain, right after it did; the queue's lock is held. It must not call the
    /// store.
    std::function<void()> woken;
    /// Before the drain takes the next batch from a queue that is not empty; the number queued at that moment (the
    /// batch it takes starts with them).
    std::function<void(std::size_t)> before_batch;
    /// After the store's batch call returned (committed or failed), before any member is answered; the members. It
    /// must not throw: it cannot change an answer.
    std::function<void(std::size_t)> after_batch;
    /// After the drain found the queue empty and released "in flight" and the queue's lock. It must not throw.
    std::function<void()> idle;
    /// On the caller's thread with the queue's lock held, when its publication finds no drain in flight, before the
    /// drain's thread is started (if there is none) and woken; a throw is a failed start. It must not block or call
    /// the store.
    std::function<void()> start;
    /// In close(), after the queue was closed and before the drain is waited for.
    std::function<void()> closing;
    /// Before an answer is posted to a caller that is not on a HostLoop: by the drain, or after a failed start, a
    /// failed queuing or a close by the thread that answers; a throw is a post that failed.
    std::function<void()> post;
    /// On the caller's thread with the queue's lock held, when its publication was put at the back of the queue (the
    /// arrival order). It must not block, throw or call the store.
    std::function<void(const ProgramPublicationCall&)> queued;
    /// On the drain's thread with the queue's lock held, for each publication it takes into the next batch, in member
    /// order. It must not block, throw or call the store.
    std::function<void(const ProgramPublicationCall&)> taken;
    /// On the caller's thread with the queue's lock held, right before its publication is put into the queue's
    /// container; a throw is an allocation of that container that failed.
    std::function<void()> push;
    /// On the thread that answers a publication (the drain's, or a caller's after a failed start, a failed queuing or
    /// a close), after the publication was marked answered and before the queue lets go of it. It must not throw.
    std::function<void()> answer_marked;
};
#endif

/// The error every member of a batch is answered with when the store's batch call answered another number of members
/// than it was given: no member is answered from a result of another.
class NEOGRAPH_PROGRAM_API PublicationBatchAnswerCountMismatch : public std::logic_error {
public:
    PublicationBatchAnswerCountMismatch()
        : std::logic_error("the store's batch call answered another number of members than it was given") {}
};

/**
 * One drain thread, started with the first publication queued and joined by close(); none before that. A caller
 * queues its publication and suspends; the drain takes what is queued in arrival order, up to the caps and before a
 * run that would repeat, makes the store's batch call with it, and answers every member by a post to its caller's
 * executor, in member order, after the batch call returned. No member is answered before its batch's commit.
 */
class NEOGRAPH_PROGRAM_API PublicationQueue {
public:
    /// The queue of `store`: the drain calls `batch` with it. A publication is prepared on its caller's thread (the
    /// checks before any state is read, and its vouched text, which the byte cap counts); one refused there is answered
    /// Conflict at once and never queued. Throws std::invalid_argument when a cap is 0.
    PublicationQueue(SyncProgramTransitionStore& store, PublicationQueueCaps caps, PreparedBatch batch);
    /// close().
    ~PublicationQueue();
    PublicationQueue(const PublicationQueue&)            = delete;
    PublicationQueue& operator=(const PublicationQueue&) = delete;

    /// The store the drain calls from now on (its owner was moved). Only while nothing is queued or in flight.
    void rebind(SyncProgramTransitionStore& store) noexcept;

    /// Waits for the batch in flight; publications still queued, and any that arrive from now on, are answered with
    /// ProgramTransitionStoreClosed (one error for all of them). Idempotent.
    void close() noexcept;

    /// Queues `call` and suspends until its batch committed or failed: its verdict, or the error the store's batch
    /// call answered it with (a failed commit's error for every member of that batch), or the error of its queuing (an
    /// allocation that failed: then nothing was queued). The coroutine's end releases what the publication carries on
    /// its own thread once the publication was answered. A coroutine destroyed before its answer (its HostLoop was
    /// destroyed) leaves its publication queued: it is still made (committed, refused, or failed with its batch), its
    /// answer is dropped, and what it carries is released by the thread of a later publication that reaches the queue,
    /// or by close().
    asio::awaitable<ProgramTransitionPublishResult> publish(ProgramPublicationCall call);

#if defined(NEOGRAPH_PROGRAM_TESTING)
    // Test access (the testing build only).
    void set_hooks(const PublicationQueueTestHooks& hooks);
    /// How many batches the queue ran of each size (size -> count; sizes without a batch are left out).
    std::map<std::size_t, std::uint64_t> batch_sizes() const;
    /// The bytes the record of batch sizes holds: a count per size up to the member cap, allocated once.
    std::size_t                  batch_size_record_bytes() const;
    std::uint64_t                answered() const noexcept;
    /// The preparations made on the callers' threads.
    std::uint64_t                preparations() const noexcept;
    bool                         drain_started() const;
    std::unique_lock<std::mutex> hold_lock();
    bool                         lock_is_free();
#endif

private:
    struct Entry;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    using Seams = PublicationQueueTestHooks;
#else
    // An ordinary build has no seams: an empty object, never stored in a queue.
    struct Seams {};
#endif
    void enqueue(std::shared_ptr<Entry> entry);
    void drain() noexcept;
    void drain_batches() noexcept;
    void run_batch(std::vector<std::shared_ptr<Entry>>& batch);
    void answer(std::shared_ptr<Entry> entry, const Seams& seams) noexcept;
    void keep_orphan(std::shared_ptr<Entry> entry) noexcept;
    std::shared_ptr<Entry> take_orphans() noexcept;
    static void release_orphans(std::shared_ptr<Entry> orphans) noexcept;

    // The queue's lock guards everything below but `drain_hooks_` (the drain's own copy), `answered_` and `closed_`
    // (made once, before any publication). A queued entry is shared with its caller's coroutine, which holds it until
    // it ends. The queue and the drain let go of an entry before they answer it; the coroutine's end takes what the
    // entry carries out of an answered entry and releases it on its own thread, so that the reference that is dropped
    // last, on whichever thread, releases an entry that holds none of it.
    neograph::detail::OpenedInProcess   opened_;
    SyncProgramTransitionStore*         store_;
    PublicationQueueCaps                caps_;
    PreparedBatch                       batch_;
    mutable std::mutex                  mutex_;
    std::condition_variable             wake_;
    std::deque<std::shared_ptr<Entry>>  queue_;
    bool                                in_flight_ = false;
    bool                                closing_   = false;
#if defined(NEOGRAPH_PROGRAM_TESTING)
    PublicationQueueTestHooks           hooks_;
    PublicationQueueTestHooks           drain_hooks_;
    // The batches run of each size, indexed by the size (0 to the member cap), allocated once by the constructor.
    std::vector<std::uint64_t>          batch_size_counts_;
    std::atomic<std::uint64_t>          answered_{0};
    std::atomic<std::uint64_t>          preparations_{0};
#else
    static constexpr Seams              hooks_{};
    static constexpr Seams              drain_hooks_{};
#endif
    std::exception_ptr                  closed_;
    std::thread                         drain_;
    // The entries answered after their caller's frame had ended (a HostLoop destroyed it): the queue held the last
    // reference, so it keeps them here instead of releasing them on the drain's thread. The next publication's thread
    // releases them once the queue's lock is released, and close() releases what is left. A list through the entries
    // themselves, so that keeping one allocates nothing. Taken after the queue's lock when both are held.
    std::mutex                          orphans_mutex_;
    std::shared_ptr<Entry>              orphans_;
};

}  // namespace neograph::program::detail

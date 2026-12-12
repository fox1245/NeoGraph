#include <neograph/graph/checkpoint.h>
#include "checkpoint_blob_variants.h"
#include "checkpoint_delta_internal.h"
#include "json_builder.h"
#include "json_tree.h"
#include <neograph/async/host_loop.h>
#include <neograph/async/run_sync.h>
#include "loop_handoff.h"
#include "managed_budget_journal.h"
#include "process_owned.h"

#include <asio/async_result.hpp>
#include <asio/bind_executor.hpp>
#include <asio/post.hpp>
#include <asio/this_coro.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/thread_pool.hpp>
#include <asio/use_awaitable.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <exception>
#include <iomanip>
#include <memory>
#include <optional>
#include <random>
#include <sstream>
#include <stdexcept>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>

namespace neograph::graph {

json checkpoint_storage_metadata(const Checkpoint& checkpoint) {
    if (checkpoint.native_history || checkpoint.native_subgraph_writes ||
        (checkpoint.channel_values.is_object() && checkpoint.channel_values.value("native_checkpoint_required", false)))
        throw std::invalid_argument("In-memory native custody requires explicit archive serialization before durable storage");
    constexpr const char* key = "_neograph_provider_checkpoint";
    if (checkpoint.metadata.is_object() && checkpoint.metadata.contains(key))
        throw std::invalid_argument("Checkpoint metadata uses a reserved provider custody key");
    json state = json::object();
    if (checkpoint.channel_values.is_object())
        for (const auto& [name, value] : checkpoint.channel_values.items())
            if (name != "channels" && name != "global_version") state[name] = value;
    if (state.empty()) return checkpoint.metadata;
    return json{{key, json{{"schema", "neograph.checkpoint-provider-state/v1"},
        {"metadata", checkpoint.metadata}, {"state", std::move(state)}}}};
}

void restore_checkpoint_storage_envelope(Checkpoint& checkpoint) {
    constexpr const char* key = "_neograph_provider_checkpoint";
    if (!checkpoint.metadata.is_object() || !checkpoint.metadata.contains(key)) return;
    const auto envelope = checkpoint.metadata.at(key);
    if (!envelope.is_object() || envelope.value("schema", std::string{}) != "neograph.checkpoint-provider-state/v1" ||
        !envelope.contains("metadata") || !envelope.contains("state") || !envelope.at("state").is_object())
        throw std::invalid_argument("Invalid durable provider checkpoint envelope");
    for (const auto& [name, value] : envelope.at("state").items()) {
        if (name == "channels" || name == "global_version")
            throw std::invalid_argument("Provider checkpoint envelope cannot replace state channels");
        checkpoint.channel_values[name] = value;
    }
    checkpoint.metadata = envelope.at("metadata");
}

static std::atomic<std::uint64_t> blocking_hops{0};
namespace detail {
std::uint64_t blocking_checkpoint_hops() noexcept { return blocking_hops.load(std::memory_order_relaxed); }
}  // namespace detail

SynchronousCheckpointStoreUnavailable::SynchronousCheckpointStoreUnavailable()
    : std::runtime_error("A synchronous checkpoint store needs a worker thread, and this build has none: "
                         "implement AsyncCheckpointStore") {}

namespace {
std::string format_fence_refusal_message(const CheckpointWriteFenceRefusal& refusal) {
    return "Checkpoint write fence refused for run '" + refusal.run_id + "' in scope '" +
           refusal.owner_scope + "': attempted fence " + std::to_string(refusal.writer_fence) +
           " < stored fence " + std::to_string(refusal.stored_fence);
}
}  // namespace

CheckpointWriteFenceError::CheckpointWriteFenceError(CheckpointWriteFenceRefusal refusal)
    : CheckpointException(format_fence_refusal_message(refusal)),
      refusal_(std::move(refusal)) {}

CheckpointWriteFenceError::CheckpointWriteFenceError(CheckpointWriteFenceRefusal refusal, std::string message)
    : CheckpointException(message.empty() ? format_fence_refusal_message(refusal) : std::move(message)),
      refusal_(std::move(refusal)) {}

CheckpointStoredValueDamaged::CheckpointStoredValueDamaged(std::string thread_id, std::string channel,
                                                           std::int64_t version)
    : CheckpointException("checkpoint store: the stored text of the channel value at thread '" + thread_id +
                          "', channel '" + channel + "', version " + std::to_string(version) +
                          " is not JSON text; nothing was saved"),
      thread_id_(std::move(thread_id)),
      channel_(std::move(channel)),
      version_(version) {}

namespace {

asio::thread_pool& blocking_checkpoint_pool() {
    // A process-lifetime bounded pool prevents legacy synchronous stores from
    // pinning the caller's graph executor without creating one thread per
    // checkpoint operation. A child made by fork has none of the parent's
    // threads: it makes a pool of its own and leaves the parent's alone
    // (process_owned.h).
    static ::neograph::detail::ProcessOwned<asio::thread_pool> pool;
    return pool.get([] {
        const auto hardware = std::thread::hardware_concurrency();
        return std::make_unique<asio::thread_pool>(std::max<std::size_t>(
            2, std::min<std::size_t>(hardware == 0 ? 4 : hardware, 4)));
    });
}

template <typename Handler>
void post_checkpoint_completion(asio::any_io_executor& caller_executor,
                                std::shared_ptr<Handler> completion) {
    struct CompletionBarrier {
        std::condition_variable cv;
        std::mutex mutex;
        bool post_returned = false;
    };

    auto barrier = std::make_shared<CompletionBarrier>();
    asio::post(
        caller_executor,
        [completion = std::move(completion), barrier]() mutable {
            std::unique_lock lock(barrier->mutex);
            barrier->cv.wait(lock, [&] { return barrier->post_returned; });
            lock.unlock();
            (*completion)();
        });

    // The resumed coroutine may finish run_sync and destroy its io_context.
    // Release the pool worker's executor before allowing that to happen: a
    // retained strand also touches the context's service during destruction.
    caller_executor = {};
    {
        std::lock_guard lock(barrier->mutex);
        barrier->post_returned = true;
    }
    barrier->cv.notify_one();
}

// Runs `work` (which stores its own result and does not throw) on the pool, then calls `handler` on `caller_executor`.
template <typename Handler, typename Work>
void run_on_checkpoint_pool(const asio::any_io_executor& caller_executor, Handler handler, Work work) {
    if (async::is_host_pumped(caller_executor)) {
        // A HostLoop may be destroyed while the store works, and the host cannot join the pool: the handoff keeps the
        // pool thread from touching the loop after that, and the loop destroys the awaiting coroutine (#605).
        auto handoff = async::detail::LoopHandoff::open(
            caller_executor, [handler = std::move(handler)]() mutable { handler(); });
        asio::post(blocking_checkpoint_pool().get_executor(),
                   [task = std::optional<Work>(std::in_place, std::move(work)),
                    handoff = std::move(handoff)]() mutable {
                       (*task)();
                       // Destroy `task` (and every captured shared_ptr / store reference) before waking
                       // the caller so synchronous scopes cannot outlive or race pool-thread cleanup.
                       task.reset();
                       handoff->finish();
                   });
        return;
    }
    auto completion = std::make_shared<Handler>(std::move(handler));
    asio::post(blocking_checkpoint_pool().get_executor(),
               [task = std::optional<Work>(std::in_place, std::move(work)),
                completion = std::move(completion),
                executor = caller_executor]() mutable {
                   (*task)();
                   task.reset();
                   post_checkpoint_completion(executor, std::move(completion));
               });
}

bool is_exact_in_memory_store(const InMemoryCheckpointStore& store) {
    return typeid(store) == typeid(InMemoryCheckpointStore);
}

template <typename Fn>
asio::awaitable<void> run_blocking_checkpoint(Fn fn) {
    // No worker thread exists to run `fn` on and none can be started: refuse, never wait for one.
    if (!NEOGRAPH_BUILD_THREADS) throw SynchronousCheckpointStoreUnavailable();
    blocking_hops.fetch_add(1, std::memory_order_relaxed);
    struct Result {
        std::exception_ptr error;
    };
    auto result = std::make_shared<Result>();

    auto caller_executor = co_await asio::this_coro::executor;
    // Keeps a native caller's context running while the pool works. A HostLoop does not need it: its turns poll, and
    // the loop destroys this frame itself if it is destroyed first (#605).
    std::optional<asio::executor_work_guard<asio::any_io_executor>> caller_work;
    if (!async::is_host_pumped(caller_executor)) caller_work.emplace(caller_executor);
    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
    co_await asio::async_initiate<decltype(completion_token), void()>(
        [fn = std::move(fn), result, caller_executor](auto handler) mutable {
            run_on_checkpoint_pool(caller_executor, std::move(handler),
                                   [fn = std::move(fn), result]() mutable {
                                       try {
                                           fn();
                                       } catch (...) {
                                           result->error = std::current_exception();
                                       }
                                   });
        },
        completion_token);

    if (result->error) std::rethrow_exception(result->error);
    co_return;
}

template <typename T, typename Fn>
asio::awaitable<T> run_blocking_checkpoint(Fn fn) {
    // No worker thread exists to run `fn` on and none can be started: refuse, never wait for one.
    if (!NEOGRAPH_BUILD_THREADS) throw SynchronousCheckpointStoreUnavailable();
    blocking_hops.fetch_add(1, std::memory_order_relaxed);
    struct Result {
        std::optional<T> value;
        std::exception_ptr error;
    };
    auto result = std::make_shared<Result>();

    auto caller_executor = co_await asio::this_coro::executor;
    // Keeps a native caller's context running while the pool works. A HostLoop does not need it: its turns poll, and
    // the loop destroys this frame itself if it is destroyed first (#605).
    std::optional<asio::executor_work_guard<asio::any_io_executor>> caller_work;
    if (!async::is_host_pumped(caller_executor)) caller_work.emplace(caller_executor);
    auto completion_token = asio::bind_executor(caller_executor, asio::use_awaitable);
    co_await asio::async_initiate<decltype(completion_token), void()>(
        [fn = std::move(fn), result, caller_executor](auto handler) mutable {
            run_on_checkpoint_pool(caller_executor, std::move(handler),
                                   [fn = std::move(fn), result]() mutable {
                                       try {
                                           result->value.emplace(fn());
                                       } catch (...) {
                                           result->error = std::current_exception();
                                       }
                                   });
        },
        completion_token);

    if (result->error) std::rethrow_exception(result->error);
    co_return std::move(*result->value);
}


 

class CapabilityCheckpointStore final : public CheckpointStore {
public:
    explicit CapabilityCheckpointStore(std::shared_ptr<CheckpointStoreCore> core)
        : core_(std::move(core)),
          async_(std::dynamic_pointer_cast<AsyncCheckpointStore>(core_)),
          pending_(std::dynamic_pointer_cast<PendingWritesCheckpointStore>(core_)) {}
    explicit CapabilityCheckpointStore(std::shared_ptr<AsyncCheckpointStore> async)
        : async_(std::move(async)),
          pending_(std::dynamic_pointer_cast<PendingWritesCheckpointStore>(async_)) {}

    bool supports_write_fence() const override {
        return core_ ? core_->supports_write_fence() : async_->supports_write_fence();
    }

    void save(const Checkpoint& cp) override {
        if (core_) core_->save(cp);
        else neograph::async::run_sync(async_->save_async(cp));
    }
    void save(const Checkpoint& cp, const CheckpointWriteFence& fence) override {
        if (core_) core_->save(cp, fence);
        else neograph::async::run_sync(async_->save_async(cp, fence));
    }
    std::optional<Checkpoint> load_latest(const std::string& thread_id) override {
        return core_ ? core_->load_latest(thread_id)
                     : neograph::async::run_sync(async_->load_latest_async(thread_id));
    }
    std::optional<Checkpoint> load_by_id(const std::string& id) override {
        return core_ ? core_->load_by_id(id)
                     : neograph::async::run_sync(async_->load_by_id_async(id));
    }
    std::vector<Checkpoint> list(const std::string& thread_id, int limit) override {
        return core_ ? core_->list(thread_id, limit)
                     : neograph::async::run_sync(async_->list_async(thread_id, limit));
    }
    void delete_thread(const std::string& thread_id) override {
        if (core_) core_->delete_thread(thread_id);
        else neograph::async::run_sync(async_->delete_thread_async(thread_id));
    }
    void delete_thread(const std::string& thread_id,
                       const CheckpointWriteFence& fence) override {
        if (core_) core_->delete_thread(thread_id, fence);
        else neograph::async::run_sync(async_->delete_thread_async(thread_id, fence));
    }

    std::uint64_t raise_fence(const std::string& owner_scope,
                              const std::string& run_id,
                              std::uint64_t min_fence) override {
        return core_ ? core_->raise_fence(owner_scope, run_id, min_fence)
                     : neograph::async::run_sync(
                           async_->raise_fence_async(owner_scope, run_id, min_fence));
    }
    asio::awaitable<std::uint64_t> raise_fence_async(
        std::string owner_scope, std::string run_id, std::uint64_t min_fence) override {
        if (async_) {
            co_return co_await async_->raise_fence_async(
                std::move(owner_scope), std::move(run_id), min_fence);
        }
        auto core = core_;
        co_return co_await run_blocking_checkpoint<std::uint64_t>(
            [core = std::move(core), owner_scope = std::move(owner_scope),
             run_id = std::move(run_id), min_fence] {
                return core->raise_fence(owner_scope, run_id, min_fence);
            });
    }
    std::uint64_t load_fence(const std::string& owner_scope,
                             const std::string& run_id) override {
        return core_ ? core_->load_fence(owner_scope, run_id)
                     : neograph::async::run_sync(
                           async_->load_fence_async(owner_scope, run_id));
    }
    asio::awaitable<std::uint64_t> load_fence_async(
        std::string owner_scope, std::string run_id) override {
        if (async_) {
            co_return co_await async_->load_fence_async(
                std::move(owner_scope), std::move(run_id));
        }
        auto core = core_;
        co_return co_await run_blocking_checkpoint<std::uint64_t>(
            [core = std::move(core), owner_scope = std::move(owner_scope),
             run_id = std::move(run_id)] {
                return core->load_fence(owner_scope, run_id);
            });
    }

    asio::awaitable<void> save_async(const Checkpoint& cp) override {
        struct Impl {
            static asio::awaitable<void> run(CapabilityCheckpointStore* self, Checkpoint cp) {
                if (self->async_) {
                    co_await self->async_->save_async(cp);
                } else {
                    auto core = self->core_;
                    co_await run_blocking_checkpoint(
                        [core = std::move(core), cp = std::move(cp)] { core->save(cp); });
                }
            }
        };
        return Impl::run(this, cp);
    }
    asio::awaitable<void> save_async(const Checkpoint& cp,
                                     CheckpointWriteFence fence) override {
        struct Impl {
            static asio::awaitable<void> run(CapabilityCheckpointStore* self, Checkpoint cp,
                                             CheckpointWriteFence fence) {
                if (self->async_) {
                    co_await self->async_->save_async(cp, std::move(fence));
                } else {
                    auto core = self->core_;
                    co_await run_blocking_checkpoint(
                        [core = std::move(core), cp = std::move(cp), fence = std::move(fence)] {
                            core->save(cp, fence);
                        });
                }
            }
        };
        return Impl::run(this, cp, std::move(fence));
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_latest_async(const std::string& thread_id) override {
        struct Impl {
            static asio::awaitable<std::optional<Checkpoint>> run(CapabilityCheckpointStore* self,
                                                                  std::string thread_id) {
                if (self->async_) co_return co_await self->async_->load_latest_async(thread_id);
                auto core = self->core_;
                co_return co_await run_blocking_checkpoint<std::optional<Checkpoint>>(
                    [core = std::move(core), thread_id = std::move(thread_id)] {
                        return core->load_latest(thread_id);
                    });
            }
        };
        return Impl::run(this, thread_id);
    }
    asio::awaitable<std::optional<Checkpoint>>
    load_by_id_async(const std::string& id) override {
        struct Impl {
            static asio::awaitable<std::optional<Checkpoint>> run(CapabilityCheckpointStore* self,
                                                                  std::string id) {
                if (self->async_) co_return co_await self->async_->load_by_id_async(id);
                auto core = self->core_;
                co_return co_await run_blocking_checkpoint<std::optional<Checkpoint>>(
                    [core = std::move(core), id = std::move(id)] {
                        return core->load_by_id(id);
                    });
            }
        };
        return Impl::run(this, id);
    }
    asio::awaitable<std::vector<Checkpoint>>
    list_async(const std::string& thread_id, int limit) override {
        struct Impl {
            static asio::awaitable<std::vector<Checkpoint>> run(CapabilityCheckpointStore* self,
                                                                std::string thread_id, int limit) {
                if (self->async_) co_return co_await self->async_->list_async(thread_id, limit);
                auto core = self->core_;
                co_return co_await run_blocking_checkpoint<std::vector<Checkpoint>>(
                    [core = std::move(core), thread_id = std::move(thread_id), limit] {
                        return core->list(thread_id, limit);
                    });
            }
        };
        return Impl::run(this, thread_id, limit);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override {
        struct Impl {
            static asio::awaitable<void> run(CapabilityCheckpointStore* self,
                                             std::string thread_id) {
                if (self->async_) {
                    co_await self->async_->delete_thread_async(thread_id);
                } else {
                    auto core = self->core_;
                    co_await run_blocking_checkpoint(
                        [core = std::move(core), thread_id = std::move(thread_id)] {
                            core->delete_thread(thread_id);
                        });
                }
            }
        };
        return Impl::run(this, thread_id);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id,
                                              CheckpointWriteFence fence) override {
        struct Impl {
            static asio::awaitable<void> run(CapabilityCheckpointStore* self,
                                             std::string thread_id,
                                             CheckpointWriteFence fence) {
                if (self->async_) {
                    co_await self->async_->delete_thread_async(thread_id, std::move(fence));
                } else {
                    auto core = self->core_;
                    co_await run_blocking_checkpoint(
                        [core = std::move(core), thread_id = std::move(thread_id),
                         fence = std::move(fence)] {
                            core->delete_thread(thread_id, fence);
                        });
                }
            }
        };
        return Impl::run(this, thread_id, std::move(fence));
    }

    bool requires_managed_budget(const std::string& thread_id) override {
        return core_ ? core_->requires_managed_budget(thread_id)
                     : neograph::async::run_sync(async_->requires_managed_budget_async(thread_id));
    }
    asio::awaitable<bool> requires_managed_budget_async(std::string thread_id) override {
        if (async_) co_return co_await async_->requires_managed_budget_async(std::move(thread_id));
        auto core = core_;
        co_return co_await run_blocking_checkpoint<bool>(
            [core = std::move(core), thread_id = std::move(thread_id)] {
                return core->requires_managed_budget(thread_id);
            });
    }

    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment) override {
        return core_ ? core_->acquire_managed_budget_lease(scope, id, commitment)
            : neograph::async::run_sync(async_->acquire_managed_budget_lease_async(scope, id, commitment));
    }
    std::shared_ptr<OwnedManagedBudgetLease> acquire_managed_budget_lease(
        const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment,
        const CheckpointWriteFence& fence) override {
        return core_ ? core_->acquire_managed_budget_lease(scope, id, commitment, fence)
            : neograph::async::run_sync(async_->acquire_managed_budget_lease_async(scope, id, commitment, fence));
    }
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string id, std::string commitment) override {
        if (async_) co_return co_await async_->acquire_managed_budget_lease_async(
            std::move(scope), std::move(id), std::move(commitment));
        auto core = core_;
        co_return co_await run_blocking_checkpoint<std::shared_ptr<OwnedManagedBudgetLease>>(
            [core = std::move(core), scope = std::move(scope), id = std::move(id),
             commitment = std::move(commitment)] {
                return core->acquire_managed_budget_lease(scope, id, commitment);
            });
    }
    asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        ManagedBudgetLeaseScope scope, std::string id, std::string commitment,
        CheckpointWriteFence fence) override {
        if (async_) co_return co_await async_->acquire_managed_budget_lease_async(
            std::move(scope), std::move(id), std::move(commitment), std::move(fence));
        auto core = core_;
        co_return co_await run_blocking_checkpoint<std::shared_ptr<OwnedManagedBudgetLease>>(
            [core = std::move(core), scope = std::move(scope), id = std::move(id),
             commitment = std::move(commitment), fence = std::move(fence)] {
                return core->acquire_managed_budget_lease(scope, id, commitment, fence);
            });
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
        std::uint64_t amount, const std::string& digest) override {
        return core_ ? core_->begin_managed_budget_effect(lease, id, amount, digest)
            : neograph::async::run_sync(async_->begin_managed_budget_effect_async(lease, id, amount, digest));
    }
    ManagedBudgetEffectReceipt begin_managed_budget_effect(
        const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
        std::uint64_t amount, const std::string& digest,
        const CheckpointWriteFence& fence) override {
        return core_ ? core_->begin_managed_budget_effect(lease, id, amount, digest, fence)
            : neograph::async::run_sync(async_->begin_managed_budget_effect_async(lease, id, amount, digest, fence));
    }
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string id,
        std::uint64_t amount, std::string digest) override {
        if (async_) co_return co_await async_->begin_managed_budget_effect_async(
            std::move(lease), std::move(id), amount, std::move(digest));
        auto core = core_;
        co_return co_await run_blocking_checkpoint<ManagedBudgetEffectReceipt>(
            [core = std::move(core), lease = std::move(lease), id = std::move(id),
             amount, digest = std::move(digest)] {
                return core->begin_managed_budget_effect(lease, id, amount, digest);
            });
    }
    asio::awaitable<ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, std::string id,
        std::uint64_t amount, std::string digest,
        CheckpointWriteFence fence) override {
        if (async_) co_return co_await async_->begin_managed_budget_effect_async(
            std::move(lease), std::move(id), amount, std::move(digest), std::move(fence));
        auto core = core_;
        co_return co_await run_blocking_checkpoint<ManagedBudgetEffectReceipt>(
            [core = std::move(core), lease = std::move(lease), id = std::move(id),
             amount, digest = std::move(digest), fence = std::move(fence)] {
                return core->begin_managed_budget_effect(lease, id, amount, digest, fence);
            });
    }
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result outcome,
        const UsageAccumulator::AuthoritySnapshot& authority) override {
        if (core_) core_->settle_managed_budget_effect(lease, effect, std::move(outcome), authority);
        else neograph::async::run_sync(async_->settle_managed_budget_effect_async(
            lease, effect, std::move(outcome), authority));
    }
    void settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const ManagedBudgetEffectReceipt& effect, sp::runtime::Result outcome,
        const UsageAccumulator::AuthoritySnapshot& authority,
        const CheckpointWriteFence& fence) override {
        if (core_) core_->settle_managed_budget_effect(lease, effect, std::move(outcome), authority, fence);
        else neograph::async::run_sync(async_->settle_managed_budget_effect_async(
            lease, effect, std::move(outcome), authority, fence));
    }
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result outcome, UsageAccumulator::AuthoritySnapshot authority) override {
        if (async_) {
            co_await async_->settle_managed_budget_effect_async(
                std::move(lease), std::move(effect), std::move(outcome), std::move(authority));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease),
            effect = std::move(effect), outcome = std::move(outcome), authority = std::move(authority)] {
                core->settle_managed_budget_effect(lease, effect, outcome, authority);
            });
    }
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
        sp::runtime::Result outcome, UsageAccumulator::AuthoritySnapshot authority,
        CheckpointWriteFence fence) override {
        if (async_) {
            co_await async_->settle_managed_budget_effect_async(
                std::move(lease), std::move(effect), std::move(outcome), std::move(authority),
                std::move(fence));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease),
            effect = std::move(effect), outcome = std::move(outcome),
            authority = std::move(authority), fence = std::move(fence)] {
                core->settle_managed_budget_effect(lease, effect, outcome, authority, fence);
            });
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint) override {
        if (core_) core_->publish_managed_budget_checkpoint(lease, checkpoint);
        else neograph::async::run_sync(async_->publish_managed_budget_checkpoint_async(lease, checkpoint));
    }
    void publish_managed_budget_checkpoint(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const Checkpoint& checkpoint, const CheckpointWriteFence& fence) override {
        if (core_) core_->publish_managed_budget_checkpoint(lease, checkpoint, fence);
        else neograph::async::run_sync(async_->publish_managed_budget_checkpoint_async(lease, checkpoint, fence));
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) override {
        if (async_) {
            co_await async_->publish_managed_budget_checkpoint_async(std::move(lease), std::move(checkpoint));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease),
            checkpoint = std::move(checkpoint)] {
                core->publish_managed_budget_checkpoint(lease, checkpoint);
            });
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
        CheckpointWriteFence fence) override {
        if (async_) {
            co_await async_->publish_managed_budget_checkpoint_async(
                std::move(lease), std::move(checkpoint), std::move(fence));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease),
            checkpoint = std::move(checkpoint), fence = std::move(fence)] {
                core->publish_managed_budget_checkpoint(lease, checkpoint, fence);
            });
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease) override {
        if (core_) core_->release_managed_budget_lease(lease);
        else neograph::async::run_sync(async_->release_managed_budget_lease_async(lease));
    }
    void release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
        const CheckpointWriteFence& fence) override {
        if (core_) core_->release_managed_budget_lease(lease, fence);
        else neograph::async::run_sync(async_->release_managed_budget_lease_async(lease, fence));
    }
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease) override {
        if (async_) {
            co_await async_->release_managed_budget_lease_async(std::move(lease));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease)] {
            core->release_managed_budget_lease(lease);
        });
    }
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) override {
        if (async_) {
            co_await async_->release_managed_budget_lease_async(std::move(lease), std::move(fence));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), lease = std::move(lease),
                                          fence = std::move(fence)] {
            core->release_managed_budget_lease(lease, fence);
        });
    }
    bool retains_native_checkpoint() const noexcept override {
        return core_ ? core_->retains_native_checkpoint() : async_->retains_native_checkpoint();
    }
    void publish_managed_budget_fork(const Checkpoint& source, const Checkpoint& forked) override {
        if (core_) core_->publish_managed_budget_fork(source, forked);
        else neograph::async::run_sync(async_->publish_managed_budget_fork_async(source, forked));
    }
    void publish_managed_budget_fork(const Checkpoint& source, const Checkpoint& forked,
                                     const CheckpointWriteFence& fence) override {
        if (core_) core_->publish_managed_budget_fork(source, forked, fence);
        else neograph::async::run_sync(async_->publish_managed_budget_fork_async(source, forked, fence));
    }
    asio::awaitable<void> publish_managed_budget_fork_async(Checkpoint source, Checkpoint forked) override {
        if (async_) {
            co_await async_->publish_managed_budget_fork_async(std::move(source), std::move(forked));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), source = std::move(source),
                                         forked = std::move(forked)] {
            core->publish_managed_budget_fork(source, forked);
        });
    }
    asio::awaitable<void> publish_managed_budget_fork_async(Checkpoint source, Checkpoint forked,
                                                            CheckpointWriteFence fence) override {
        if (async_) {
            co_await async_->publish_managed_budget_fork_async(
                std::move(source), std::move(forked), std::move(fence));
            co_return;
        }
        auto core = core_;
        co_await run_blocking_checkpoint([core = std::move(core), source = std::move(source),
                                         forked = std::move(forked), fence = std::move(fence)] {
            core->publish_managed_budget_fork(source, forked, fence);
        });
    }

    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write) override {
        if (pending_) pending_->put_writes(thread_id, parent_checkpoint_id, write);
    }
    void put_writes(const std::string& thread_id,
                    const std::string& parent_checkpoint_id,
                    const PendingWrite& write,
                    const CheckpointWriteFence& fence) override {
        if (pending_) {
            pending_->put_writes(thread_id, parent_checkpoint_id, write, fence);
        } else if (resolve_store_write_fence(supports_write_fence(), fence).active()) {
            throw CheckpointException("CheckpointStore does not support write fencing");
        }
    }
    std::vector<PendingWrite> get_writes(
        const std::string& thread_id,
        const std::string& parent_checkpoint_id) override {
        return pending_ ? pending_->get_writes(thread_id, parent_checkpoint_id)
                        : std::vector<PendingWrite>{};
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id) override {
        if (pending_) pending_->clear_writes(thread_id, parent_checkpoint_id);
    }
    void clear_writes(const std::string& thread_id,
                      const std::string& parent_checkpoint_id,
                      const CheckpointWriteFence& fence) override {
        if (pending_) {
            pending_->clear_writes(thread_id, parent_checkpoint_id, fence);
        } else if (resolve_store_write_fence(supports_write_fence(), fence).active()) {
            throw CheckpointException("CheckpointStore does not support write fencing");
        }
    }

private:
    std::shared_ptr<CheckpointStoreCore> core_;
    std::shared_ptr<AsyncCheckpointStore> async_;
    std::shared_ptr<PendingWritesCheckpointStore> pending_;
};

} // namespace

namespace detail {
asio::awaitable<void> run_on_blocking_pool(std::function<void()> work) {
    co_await run_blocking_checkpoint(std::move(work));
}
}  // namespace detail

std::shared_ptr<CheckpointStore>
adapt_checkpoint_store(std::shared_ptr<CheckpointStoreCore> core) {
    if (!core) {
        throw std::invalid_argument("adapt_checkpoint_store requires a non-null core");
    }
    if (auto legacy = std::dynamic_pointer_cast<CheckpointStore>(core)) {
        return legacy;
    }
    return std::make_shared<CapabilityCheckpointStore>(std::move(core));
}
std::shared_ptr<CheckpointStore>
adapt_async_checkpoint_store(std::shared_ptr<AsyncCheckpointStore> backend) {
    if (!backend)
        throw std::invalid_argument("adapt_async_checkpoint_store requires a backend");
    return std::make_shared<CapabilityCheckpointStore>(std::move(backend));
}


// =========================================================================
// CheckpointStore — explicit legacy sync errors; async offloads sync backends
// =========================================================================
// Async-native backends must opt in through adapt_async_checkpoint_store().
// The base sync facade never calls an async method, so an omitted backend
// operation reports a capability error instead of recursing.

[[noreturn]] static void unsupported_write_fence() {
    throw CheckpointException("CheckpointStore does not support write fencing");
}

CheckpointWriteFence resolve_store_write_fence(
    bool supports_fence, const CheckpointWriteFence& fence) {
    fence.validate();
    if (!fence.active()) {
        return {};
    }
    if (supports_fence) {
        return fence;
    }
    if (fence.fence <= kInitialCheckpointWriteFence) {
        return {};
    }
    unsupported_write_fence();
}

void CheckpointStoreCore::save(const Checkpoint& cp, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    save(cp);
}
void CheckpointStoreCore::delete_thread(const std::string& thread_id,
                                        const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    delete_thread(thread_id);
}
std::uint64_t CheckpointStoreCore::raise_fence(const std::string&, const std::string&, std::uint64_t) {
    unsupported_write_fence();
}
std::uint64_t CheckpointStoreCore::load_fence(const std::string&, const std::string&) {
    unsupported_write_fence();
}

asio::awaitable<void> AsyncCheckpointStore::save_async(const Checkpoint& cp,
                                                       CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(AsyncCheckpointStore* self, Checkpoint cp,
                                         CheckpointWriteFence fence) {
            if (resolve_store_write_fence(self->supports_write_fence(), fence).active()) {
                unsupported_write_fence();
            }
            co_await self->save_async(cp);
        }
    };
    return Impl::run(this, cp, std::move(fence));
}
asio::awaitable<void> AsyncCheckpointStore::delete_thread_async(const std::string& thread_id,
                                                                CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(AsyncCheckpointStore* self, std::string thread_id,
                                         CheckpointWriteFence fence) {
            if (resolve_store_write_fence(self->supports_write_fence(), fence).active()) {
                unsupported_write_fence();
            }
            co_await self->delete_thread_async(thread_id);
        }
    };
    return Impl::run(this, thread_id, std::move(fence));
}
asio::awaitable<std::uint64_t> AsyncCheckpointStore::raise_fence_async(
    std::string, std::string, std::uint64_t) {
    unsupported_write_fence();
    co_return 0;
}
asio::awaitable<std::uint64_t> AsyncCheckpointStore::load_fence_async(
    std::string, std::string) {
    unsupported_write_fence();
    co_return 0;
}

void PendingWritesCheckpointStore::put_writes(const std::string& thread_id,
                                              const std::string& parent_checkpoint_id,
                                              const PendingWrite& write,
                                              const CheckpointWriteFence& fence) {
    (void)resolve_store_write_fence(false, fence);
    put_writes(thread_id, parent_checkpoint_id, write);
}
void PendingWritesCheckpointStore::clear_writes(const std::string& thread_id,
                                                const std::string& parent_checkpoint_id,
                                                const CheckpointWriteFence& fence) {
    (void)resolve_store_write_fence(false, fence);
    clear_writes(thread_id, parent_checkpoint_id);
}

void CheckpointStore::save(const Checkpoint&) {
    throw std::logic_error("CheckpointStore::save requires a synchronous backend");
}
void CheckpointStore::save(const Checkpoint& cp, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    save(cp);
}
asio::awaitable<void> CheckpointStore::save_async(const Checkpoint& cp) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, Checkpoint cp) {
            auto shared_cp = std::make_shared<Checkpoint>(std::move(cp));
            co_await run_blocking_checkpoint([self, shared_cp = std::move(shared_cp)] {
                self->save(*shared_cp);
            });
        }
    };
    return Impl::run(this, cp);
}
asio::awaitable<void> CheckpointStore::save_async(const Checkpoint& cp,
                                                  CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, Checkpoint cp,
                                         CheckpointWriteFence fence) {
            const auto resolved = resolve_store_write_fence(self->supports_write_fence(), fence);
            if (!resolved.active()) {
                co_await self->save_async(cp);
                co_return;
            }
            auto shared_cp = std::make_shared<Checkpoint>(std::move(cp));
            co_await run_blocking_checkpoint([self, shared_cp = std::move(shared_cp), resolved] {
                self->save(*shared_cp, resolved);
            });
        }
    };
    return Impl::run(this, cp, std::move(fence));
}

std::optional<Checkpoint>
CheckpointStore::load_latest(const std::string&) {
    throw std::logic_error("CheckpointStore::load_latest requires a synchronous backend");
}
asio::awaitable<std::optional<Checkpoint>>
CheckpointStore::load_latest_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(CheckpointStore* self,
                                                              std::string thread_id) {
            co_return co_await run_blocking_checkpoint<std::optional<Checkpoint>>(
                [self, thread_id = std::move(thread_id)] {
                    return self->load_latest(thread_id);
                });
        }
    };
    return Impl::run(this, thread_id);
}

std::optional<Checkpoint>
CheckpointStore::load_by_id(const std::string&) {
    throw std::logic_error("CheckpointStore::load_by_id requires a synchronous backend");
}
asio::awaitable<std::optional<Checkpoint>>
CheckpointStore::load_by_id_async(const std::string& id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(CheckpointStore* self,
                                                              std::string id) {
            co_return co_await run_blocking_checkpoint<std::optional<Checkpoint>>(
                [self, id = std::move(id)] { return self->load_by_id(id); });
        }
    };
    return Impl::run(this, id);
}

std::vector<Checkpoint>
CheckpointStore::list(const std::string&, int) {
    throw std::logic_error("CheckpointStore::list requires a synchronous backend");
}
asio::awaitable<std::vector<Checkpoint>>
CheckpointStore::list_async(const std::string& thread_id, int limit) {
    struct Impl {
        static asio::awaitable<std::vector<Checkpoint>> run(CheckpointStore* self,
                                                            std::string thread_id, int limit) {
            co_return co_await run_blocking_checkpoint<std::vector<Checkpoint>>(
                [self, thread_id = std::move(thread_id), limit] {
                    return self->list(thread_id, limit);
                });
        }
    };
    return Impl::run(this, thread_id, limit);
}

void CheckpointStore::delete_thread(const std::string&) {
    throw std::logic_error("CheckpointStore::delete_thread requires a synchronous backend");
}
void CheckpointStore::delete_thread(const std::string& thread_id,
                                    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    delete_thread(thread_id);
}
asio::awaitable<void>
CheckpointStore::delete_thread_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id) {
            co_await run_blocking_checkpoint([self, thread_id = std::move(thread_id)] {
                self->delete_thread(thread_id);
            });
        }
    };
    return Impl::run(this, thread_id);
}
asio::awaitable<void>
CheckpointStore::delete_thread_async(const std::string& thread_id,
                                     CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id,
                                         CheckpointWriteFence fence) {
            const auto resolved = resolve_store_write_fence(self->supports_write_fence(), fence);
            if (!resolved.active()) {
                co_await self->delete_thread_async(thread_id);
                co_return;
            }
            co_await run_blocking_checkpoint([self, thread_id = std::move(thread_id), resolved] {
                self->delete_thread(thread_id, resolved);
            });
        }
    };
    return Impl::run(this, thread_id, std::move(fence));
}

void CheckpointStore::put_writes(const std::string& thread_id,
                                 const std::string& parent_checkpoint_id,
                                 const PendingWrite& write,
                                 const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    put_writes(thread_id, parent_checkpoint_id, write);
}
void CheckpointStore::clear_writes(const std::string& thread_id,
                                   const std::string& parent_checkpoint_id,
                                   const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    clear_writes(thread_id, parent_checkpoint_id);
}

asio::awaitable<void> CheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write) {
            auto shared_write = std::make_shared<PendingWrite>(std::move(write));
            co_await run_blocking_checkpoint(
                [self, thread_id = std::move(thread_id),
                 parent_checkpoint_id = std::move(parent_checkpoint_id),
                 shared_write = std::move(shared_write)] {
                    self->put_writes(thread_id, parent_checkpoint_id, *shared_write);
                });
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write);
}
asio::awaitable<void> CheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write,
                                         CheckpointWriteFence fence) {
            const auto resolved = resolve_store_write_fence(self->supports_write_fence(), fence);
            if (!resolved.active()) {
                co_await self->put_writes_async(thread_id, parent_checkpoint_id, write);
                co_return;
            }
            auto shared_write = std::make_shared<PendingWrite>(std::move(write));
            co_await run_blocking_checkpoint(
                [self, thread_id = std::move(thread_id),
                 parent_checkpoint_id = std::move(parent_checkpoint_id),
                 shared_write = std::move(shared_write), resolved] {
                    self->put_writes(thread_id, parent_checkpoint_id, *shared_write, resolved);
                });
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(fence));
}
asio::awaitable<std::vector<PendingWrite>> CheckpointStore::get_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<std::vector<PendingWrite>> run(CheckpointStore* self,
                                                              std::string thread_id,
                                                              std::string parent_checkpoint_id) {
            co_return co_await run_blocking_checkpoint<std::vector<PendingWrite>>(
                [self, thread_id = std::move(thread_id),
                 parent_checkpoint_id = std::move(parent_checkpoint_id)] {
                    return self->get_writes(thread_id, parent_checkpoint_id);
                });
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}
asio::awaitable<void> CheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id) {
            co_await run_blocking_checkpoint(
                [self, thread_id = std::move(thread_id),
                 parent_checkpoint_id = std::move(parent_checkpoint_id)] {
                    self->clear_writes(thread_id, parent_checkpoint_id);
                });
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}
asio::awaitable<void> CheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(CheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         CheckpointWriteFence fence) {
            const auto resolved = resolve_store_write_fence(self->supports_write_fence(), fence);
            if (!resolved.active()) {
                co_await self->clear_writes_async(thread_id, parent_checkpoint_id);
                co_return;
            }
            co_await run_blocking_checkpoint(
                [self, thread_id = std::move(thread_id),
                 parent_checkpoint_id = std::move(parent_checkpoint_id), resolved] {
                    self->clear_writes(thread_id, parent_checkpoint_id, resolved);
                });
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, std::move(fence));
}

void CheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    if (managed_budget_lease) {
        publish_managed_budget_checkpoint(managed_budget_lease, checkpoint);
    } else {
        save(checkpoint);
    }
    if (!clear_writes_parent_id.empty()) {
        clear_writes(checkpoint.thread_id, clear_writes_parent_id);
    }
}
void CheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id);
        return;
    }
    if (managed_budget_lease) {
        publish_managed_budget_checkpoint(managed_budget_lease, checkpoint, resolved);
    } else {
        save(checkpoint, resolved);
    }
    if (!clear_writes_parent_id.empty()) {
        clear_writes(checkpoint.thread_id, clear_writes_parent_id, resolved);
    }
}
asio::awaitable<void> CheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    const std::string thread_id = checkpoint.thread_id;
    if (managed_budget_lease) {
        co_await publish_managed_budget_checkpoint_async(
            std::move(managed_budget_lease), std::move(checkpoint));
    } else {
        co_await save_async(checkpoint);
    }
    if (!clear_writes_parent_id.empty()) {
        co_await clear_writes_async(thread_id, clear_writes_parent_id);
    }
}
asio::awaitable<void> CheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_await commit_step_async(
            std::move(checkpoint), std::move(managed_budget_lease),
            std::move(clear_writes_parent_id));
        co_return;
    }
    const std::string thread_id = checkpoint.thread_id;
    if (managed_budget_lease) {
        co_await publish_managed_budget_checkpoint_async(
            std::move(managed_budget_lease), std::move(checkpoint), resolved);
    } else {
        co_await save_async(checkpoint, resolved);
    }
    if (!clear_writes_parent_id.empty()) {
        co_await clear_writes_async(thread_id, clear_writes_parent_id, resolved);
    }
}

void CheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id);
}
void CheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id, fence);
}
asio::awaitable<void> CheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    co_await commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id));
}
asio::awaitable<void> CheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    co_await commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), std::move(fence));
}
void CheckpointStore::sync_barrier() {}
asio::awaitable<void> CheckpointStore::sync_barrier_async() {
    if (durability() == CheckpointDurability::PerStep) co_return;
    co_await run_blocking_checkpoint([this] { sync_barrier(); });
}

std::uint64_t CheckpointStore::raise_fence(const std::string&, const std::string&, std::uint64_t) {
    unsupported_write_fence();
}
asio::awaitable<std::uint64_t> CheckpointStore::raise_fence_async(
    std::string owner_scope, std::string run_id, std::uint64_t min_fence) {
    co_return co_await run_blocking_checkpoint<std::uint64_t>(
        [this, owner_scope = std::move(owner_scope), run_id = std::move(run_id), min_fence] {
            return raise_fence(owner_scope, run_id, min_fence);
        });
}
std::uint64_t CheckpointStore::load_fence(const std::string&, const std::string&) {
    unsupported_write_fence();
}
asio::awaitable<std::uint64_t> CheckpointStore::load_fence_async(
    std::string owner_scope, std::string run_id) {
    co_return co_await run_blocking_checkpoint<std::uint64_t>(
        [this, owner_scope = std::move(owner_scope), run_id = std::move(run_id)] {
            return load_fence(owner_scope, run_id);
        });
}

[[noreturn]] static bool unsupported_managed_budget_obligations() {
    throw std::logic_error("Checkpoint backend does not support managed-bank custody obligations");
}

bool CheckpointStoreCore::requires_managed_budget(const std::string&) {
    return unsupported_managed_budget_obligations();
}
asio::awaitable<bool> AsyncCheckpointStore::requires_managed_budget_async(std::string) {
    co_return unsupported_managed_budget_obligations();
}
bool CheckpointStore::requires_managed_budget(const std::string&) {
    return unsupported_managed_budget_obligations();
}
asio::awaitable<bool> CheckpointStore::requires_managed_budget_async(std::string thread_id) {
    co_return co_await run_blocking_checkpoint<bool>(
        [this, thread_id = std::move(thread_id)] { return requires_managed_budget(thread_id); });
}

template <typename T>
[[noreturn]] static T unsupported_managed_budget_journal() {
    throw std::logic_error("Checkpoint backend does not support owned managed-bank journals");
}

std::shared_ptr<OwnedManagedBudgetLease> CheckpointStoreCore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope&, const std::string&, const std::string&) {
    return unsupported_managed_budget_journal<std::shared_ptr<OwnedManagedBudgetLease>>();
}
std::shared_ptr<OwnedManagedBudgetLease> CheckpointStoreCore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    return acquire_managed_budget_lease(scope, id, commitment);
}
ManagedBudgetEffectReceipt CheckpointStoreCore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>&, const std::string&, std::uint64_t, const std::string&) {
    return unsupported_managed_budget_journal<ManagedBudgetEffectReceipt>();
}
ManagedBudgetEffectReceipt CheckpointStoreCore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
    std::uint64_t amount, const std::string& digest, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    return begin_managed_budget_effect(lease, id, amount, digest);
}
void CheckpointStoreCore::settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>&,
    const ManagedBudgetEffectReceipt&, sp::runtime::Result, const UsageAccumulator::AuthoritySnapshot&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStoreCore::settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect, sp::runtime::Result outcome,
    const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    settle_managed_budget_effect(lease, effect, std::move(outcome), authority);
}
void CheckpointStoreCore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>&, const Checkpoint&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStoreCore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    publish_managed_budget_checkpoint(lease, checkpoint);
}
void CheckpointStoreCore::release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStoreCore::release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    release_managed_budget_lease(lease);
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> AsyncCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope, std::string, std::string) {
    co_return unsupported_managed_budget_journal<std::shared_ptr<OwnedManagedBudgetLease>>();
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> AsyncCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string id, std::string commitment, CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_return co_await acquire_managed_budget_lease_async(std::move(scope), std::move(id), std::move(commitment));
}
asio::awaitable<ManagedBudgetEffectReceipt> AsyncCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease>, std::string, std::uint64_t, std::string) {
    co_return unsupported_managed_budget_journal<ManagedBudgetEffectReceipt>();
}
asio::awaitable<ManagedBudgetEffectReceipt> AsyncCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string id, std::uint64_t amount,
    std::string digest, CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_return co_await begin_managed_budget_effect_async(
        std::move(lease), std::move(id), amount, std::move(digest));
}
asio::awaitable<void> AsyncCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease>, ManagedBudgetEffectReceipt, sp::runtime::Result,
    UsageAccumulator::AuthoritySnapshot) {
    co_return unsupported_managed_budget_journal<void>();
}
asio::awaitable<void> AsyncCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_await settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(outcome), std::move(authority));
}
asio::awaitable<void> AsyncCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease>, Checkpoint) {
    co_return unsupported_managed_budget_journal<void>();
}
asio::awaitable<void> AsyncCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_await publish_managed_budget_checkpoint_async(std::move(lease), std::move(checkpoint));
}
asio::awaitable<void> AsyncCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease>) {
    co_return unsupported_managed_budget_journal<void>();
}
asio::awaitable<void> AsyncCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_await release_managed_budget_lease_async(std::move(lease));
}
std::shared_ptr<OwnedManagedBudgetLease> CheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope&, const std::string&, const std::string&) {
    return unsupported_managed_budget_journal<std::shared_ptr<OwnedManagedBudgetLease>>();
}
std::shared_ptr<OwnedManagedBudgetLease> CheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    return acquire_managed_budget_lease(scope, id, commitment);
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> CheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string id, std::string commitment) {
    co_return co_await run_blocking_checkpoint<std::shared_ptr<OwnedManagedBudgetLease>>(
        [this, scope = std::move(scope), id = std::move(id), commitment = std::move(commitment)] {
            return acquire_managed_budget_lease(scope, id, commitment);
        });
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> CheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string id, std::string commitment, CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_return co_await acquire_managed_budget_lease_async(
            std::move(scope), std::move(id), std::move(commitment));
    }
    co_return co_await run_blocking_checkpoint<std::shared_ptr<OwnedManagedBudgetLease>>(
        [this, scope = std::move(scope), id = std::move(id), commitment = std::move(commitment),
         resolved] {
            return acquire_managed_budget_lease(scope, id, commitment, resolved);
        });
}
ManagedBudgetEffectReceipt CheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>&, const std::string&, std::uint64_t, const std::string&) {
    return unsupported_managed_budget_journal<ManagedBudgetEffectReceipt>();
}
ManagedBudgetEffectReceipt CheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
    std::uint64_t amount, const std::string& digest, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    return begin_managed_budget_effect(lease, id, amount, digest);
}
asio::awaitable<ManagedBudgetEffectReceipt> CheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string id, std::uint64_t amount, std::string digest) {
    co_return co_await run_blocking_checkpoint<ManagedBudgetEffectReceipt>(
        [this, lease = std::move(lease), id = std::move(id), amount, digest = std::move(digest)] {
            return begin_managed_budget_effect(lease, id, amount, digest);
        });
}
asio::awaitable<ManagedBudgetEffectReceipt> CheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string id, std::uint64_t amount,
    std::string digest, CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_return co_await begin_managed_budget_effect_async(
            std::move(lease), std::move(id), amount, std::move(digest));
    }
    co_return co_await run_blocking_checkpoint<ManagedBudgetEffectReceipt>(
        [this, lease = std::move(lease), id = std::move(id), amount, digest = std::move(digest),
         resolved] {
            return begin_managed_budget_effect(lease, id, amount, digest, resolved);
        });
}
void CheckpointStore::settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>&,
    const ManagedBudgetEffectReceipt&, sp::runtime::Result, const UsageAccumulator::AuthoritySnapshot&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStore::settle_managed_budget_effect(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect, sp::runtime::Result outcome,
    const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    settle_managed_budget_effect(lease, effect, std::move(outcome), authority);
}
asio::awaitable<void> CheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result outcome, UsageAccumulator::AuthoritySnapshot authority) {
    co_await run_blocking_checkpoint([this, lease = std::move(lease), effect = std::move(effect),
        outcome = std::move(outcome), authority = std::move(authority)] {
            settle_managed_budget_effect(lease, effect, outcome, authority);
        });
}
asio::awaitable<void> CheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_await settle_managed_budget_effect_async(
            std::move(lease), std::move(effect), std::move(outcome), std::move(authority));
        co_return;
    }
    co_await run_blocking_checkpoint([this, lease = std::move(lease), effect = std::move(effect),
        outcome = std::move(outcome), authority = std::move(authority), resolved] {
            settle_managed_budget_effect(lease, effect, outcome, authority, resolved);
        });
}
void CheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>&, const Checkpoint&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    publish_managed_budget_checkpoint(lease, checkpoint);
}
asio::awaitable<void> CheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) {
    co_await run_blocking_checkpoint([this, lease = std::move(lease), checkpoint = std::move(checkpoint)] {
        publish_managed_budget_checkpoint(lease, checkpoint);
    });
}
asio::awaitable<void> CheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_await publish_managed_budget_checkpoint_async(std::move(lease), std::move(checkpoint));
        co_return;
    }
    co_await run_blocking_checkpoint([this, lease = std::move(lease), checkpoint = std::move(checkpoint),
                                      resolved] {
        publish_managed_budget_checkpoint(lease, checkpoint, resolved);
    });
}
void CheckpointStore::release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>&) {
    unsupported_managed_budget_journal<void>();
}
void CheckpointStore::release_managed_budget_lease(const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    release_managed_budget_lease(lease);
}
asio::awaitable<void> CheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease) {
    co_await run_blocking_checkpoint([this, lease = std::move(lease)] {
        release_managed_budget_lease(lease);
    });
}
asio::awaitable<void> CheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_await release_managed_budget_lease_async(std::move(lease));
        co_return;
    }
    co_await run_blocking_checkpoint([this, lease = std::move(lease), resolved] {
        release_managed_budget_lease(lease, resolved);
    });
}

void CheckpointStoreCore::publish_managed_budget_fork(const Checkpoint&, const Checkpoint&) {
    throw std::logic_error("Checkpoint backend does not support original C++ shared-bank forks");
}
void CheckpointStoreCore::publish_managed_budget_fork(const Checkpoint& source, const Checkpoint& forked,
                                                      const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    publish_managed_budget_fork(source, forked);
}
asio::awaitable<void> AsyncCheckpointStore::publish_managed_budget_fork_async(Checkpoint, Checkpoint) {
    throw std::logic_error("Checkpoint backend does not support original C++ shared-bank forks");
    co_return;
}
asio::awaitable<void> AsyncCheckpointStore::publish_managed_budget_fork_async(
    Checkpoint source, Checkpoint forked, CheckpointWriteFence fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    co_await publish_managed_budget_fork_async(std::move(source), std::move(forked));
}
void CheckpointStore::publish_managed_budget_fork(const Checkpoint&, const Checkpoint&) {
    throw std::logic_error("Checkpoint backend does not support original C++ shared-bank forks");
}
void CheckpointStore::publish_managed_budget_fork(const Checkpoint& source, const Checkpoint& forked,
                                                  const CheckpointWriteFence& fence) {
    if (resolve_store_write_fence(supports_write_fence(), fence).active()) unsupported_write_fence();
    publish_managed_budget_fork(source, forked);
}
asio::awaitable<void> CheckpointStore::publish_managed_budget_fork_async(Checkpoint source, Checkpoint forked) {
    co_await run_blocking_checkpoint([this, source = std::move(source), forked = std::move(forked)] {
        publish_managed_budget_fork(source, forked);
    });
}
asio::awaitable<void> CheckpointStore::publish_managed_budget_fork_async(
    Checkpoint source, Checkpoint forked, CheckpointWriteFence fence) {
    const auto resolved = resolve_store_write_fence(supports_write_fence(), fence);
    if (!resolved.active()) {
        co_await publish_managed_budget_fork_async(std::move(source), std::move(forked));
        co_return;
    }
    co_await run_blocking_checkpoint([this, source = std::move(source), forked = std::move(forked),
                                      resolved] {
        publish_managed_budget_fork(source, forked, resolved);
    });
}

// =========================================================================
// FencedCheckpointStore
// =========================================================================

FencedCheckpointStore::FencedCheckpointStore(std::shared_ptr<CheckpointStore> inner,
                                             std::string owner_scope,
                                             std::string run_id,
                                             std::uint64_t fence)
    : FencedCheckpointStore(
          std::move(inner),
          CheckpointWriteFence{std::move(owner_scope), std::move(run_id), fence}) {}

FencedCheckpointStore::FencedCheckpointStore(std::shared_ptr<CheckpointStore> inner,
                                             CheckpointWriteFence fence)
    : inner_(std::move(inner)), fence_(std::move(fence)) {
    if (!inner_) {
        throw std::invalid_argument("FencedCheckpointStore requires a non-null inner store");
    }
    fence_.validate();
}

bool FencedCheckpointStore::supports_write_fence() const {
    return inner_->supports_write_fence();
}

CheckpointWriteFence FencedCheckpointStore::effective_fence(
    const CheckpointWriteFence& explicit_fence) const {
    explicit_fence.validate();
    if (explicit_fence.active() && explicit_fence != fence_) {
        throw std::invalid_argument(
            "FencedCheckpointStore explicit write fence does not match the bound run fence");
    }
    const CheckpointWriteFence& chosen = explicit_fence.active() ? explicit_fence : fence_;
    return resolve_store_write_fence(inner_->supports_write_fence(), chosen);
}

void FencedCheckpointStore::save(const Checkpoint& cp) {
    inner_->save(cp, effective_fence());
}
void FencedCheckpointStore::save(const Checkpoint& cp, const CheckpointWriteFence& fence) {
    inner_->save(cp, effective_fence(fence));
}
std::optional<Checkpoint> FencedCheckpointStore::load_latest(const std::string& thread_id) {
    return inner_->load_latest(thread_id);
}
std::optional<Checkpoint> FencedCheckpointStore::load_by_id(const std::string& id) {
    return inner_->load_by_id(id);
}
std::vector<Checkpoint> FencedCheckpointStore::list(const std::string& thread_id, int limit) {
    return inner_->list(thread_id, limit);
}
void FencedCheckpointStore::delete_thread(const std::string& thread_id) {
    inner_->delete_thread(thread_id, effective_fence());
}
void FencedCheckpointStore::delete_thread(const std::string& thread_id,
                                          const CheckpointWriteFence& fence) {
    inner_->delete_thread(thread_id, effective_fence(fence));
}

asio::awaitable<void> FencedCheckpointStore::save_async(const Checkpoint& cp) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, Checkpoint cp) {
            co_await self->inner_->save_async(cp, self->effective_fence());
        }
    };
    return Impl::run(this, cp);
}
asio::awaitable<void> FencedCheckpointStore::save_async(const Checkpoint& cp,
                                                        CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, Checkpoint cp,
                                         CheckpointWriteFence fence) {
            co_await self->inner_->save_async(cp, self->effective_fence(fence));
        }
    };
    return Impl::run(this, cp, std::move(fence));
}
asio::awaitable<std::optional<Checkpoint>>
FencedCheckpointStore::load_latest_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(FencedCheckpointStore* self,
                                                              std::string thread_id) {
            co_return co_await self->inner_->load_latest_async(thread_id);
        }
    };
    return Impl::run(this, thread_id);
}
asio::awaitable<std::optional<Checkpoint>>
FencedCheckpointStore::load_by_id_async(const std::string& id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(FencedCheckpointStore* self,
                                                              std::string id) {
            co_return co_await self->inner_->load_by_id_async(id);
        }
    };
    return Impl::run(this, id);
}
asio::awaitable<std::vector<Checkpoint>>
FencedCheckpointStore::list_async(const std::string& thread_id, int limit) {
    struct Impl {
        static asio::awaitable<std::vector<Checkpoint>> run(FencedCheckpointStore* self,
                                                            std::string thread_id, int limit) {
            co_return co_await self->inner_->list_async(thread_id, limit);
        }
    };
    return Impl::run(this, thread_id, limit);
}
asio::awaitable<void> FencedCheckpointStore::delete_thread_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id) {
            co_await self->inner_->delete_thread_async(thread_id, self->effective_fence());
        }
    };
    return Impl::run(this, thread_id);
}
asio::awaitable<void> FencedCheckpointStore::delete_thread_async(const std::string& thread_id,
                                                                 CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id,
                                         CheckpointWriteFence fence) {
            co_await self->inner_->delete_thread_async(thread_id, self->effective_fence(fence));
        }
    };
    return Impl::run(this, thread_id, std::move(fence));
}

void FencedCheckpointStore::put_writes(const std::string& thread_id,
                                       const std::string& parent_checkpoint_id,
                                       const PendingWrite& write) {
    inner_->put_writes(thread_id, parent_checkpoint_id, write, effective_fence());
}
void FencedCheckpointStore::put_writes(const std::string& thread_id,
                                       const std::string& parent_checkpoint_id,
                                       const PendingWrite& write,
                                       const CheckpointWriteFence& fence) {
    inner_->put_writes(thread_id, parent_checkpoint_id, write, effective_fence(fence));
}
std::vector<PendingWrite> FencedCheckpointStore::get_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    return inner_->get_writes(thread_id, parent_checkpoint_id);
}
void FencedCheckpointStore::clear_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id) {
    inner_->clear_writes(thread_id, parent_checkpoint_id, effective_fence());
}
void FencedCheckpointStore::clear_writes(const std::string& thread_id,
                                         const std::string& parent_checkpoint_id,
                                         const CheckpointWriteFence& fence) {
    inner_->clear_writes(thread_id, parent_checkpoint_id, effective_fence(fence));
}

asio::awaitable<void> FencedCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write) {
            co_await self->inner_->put_writes_async(
                thread_id, parent_checkpoint_id, write, self->effective_fence());
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write);
}
asio::awaitable<void> FencedCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write,
                                         CheckpointWriteFence fence) {
            co_await self->inner_->put_writes_async(
                thread_id, parent_checkpoint_id, write, self->effective_fence(fence));
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(fence));
}
asio::awaitable<std::vector<PendingWrite>> FencedCheckpointStore::get_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<std::vector<PendingWrite>> run(FencedCheckpointStore* self,
                                                              std::string thread_id,
                                                              std::string parent_checkpoint_id) {
            co_return co_await self->inner_->get_writes_async(thread_id, parent_checkpoint_id);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}
asio::awaitable<void> FencedCheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id) {
            co_await self->inner_->clear_writes_async(
                thread_id, parent_checkpoint_id, self->effective_fence());
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}
asio::awaitable<void> FencedCheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(FencedCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         CheckpointWriteFence fence) {
            co_await self->inner_->clear_writes_async(
                thread_id, parent_checkpoint_id, self->effective_fence(fence));
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, std::move(fence));
}

void FencedCheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    inner_->commit_step(
        checkpoint, managed_budget_lease, clear_writes_parent_id, effective_fence());
}
void FencedCheckpointStore::commit_step(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    inner_->commit_step(
        checkpoint, managed_budget_lease, clear_writes_parent_id, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    co_await inner_->commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    co_await inner_->commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), effective_fence(fence));
}
bool FencedCheckpointStore::commits_step_atomically() const noexcept {
    return inner_->commits_step_atomically();
}
CheckpointDurability FencedCheckpointStore::durability() const noexcept {
    return inner_->durability();
}
void FencedCheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id) {
    inner_->commit_step_interior(
        checkpoint, managed_budget_lease, clear_writes_parent_id, effective_fence());
}
void FencedCheckpointStore::commit_step_interior(
    const Checkpoint& checkpoint,
    const std::shared_ptr<OwnedManagedBudgetLease>& managed_budget_lease,
    const std::string& clear_writes_parent_id,
    const CheckpointWriteFence& fence) {
    inner_->commit_step_interior(
        checkpoint, managed_budget_lease, clear_writes_parent_id, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    co_await inner_->commit_step_interior_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    co_await inner_->commit_step_interior_async(
        std::move(checkpoint), std::move(managed_budget_lease),
        std::move(clear_writes_parent_id), effective_fence(fence));
}
void FencedCheckpointStore::sync_barrier() { inner_->sync_barrier(); }
asio::awaitable<void> FencedCheckpointStore::sync_barrier_async() {
    co_await inner_->sync_barrier_async();
}

std::uint64_t FencedCheckpointStore::raise_fence(const std::string& owner_scope,
                                                 const std::string& run_id,
                                                 std::uint64_t min_fence) {
    return inner_->raise_fence(owner_scope, run_id, min_fence);
}
asio::awaitable<std::uint64_t> FencedCheckpointStore::raise_fence_async(
    std::string owner_scope, std::string run_id, std::uint64_t min_fence) {
    co_return co_await inner_->raise_fence_async(
        std::move(owner_scope), std::move(run_id), min_fence);
}
std::uint64_t FencedCheckpointStore::load_fence(const std::string& owner_scope,
                                                const std::string& run_id) {
    return inner_->load_fence(owner_scope, run_id);
}
asio::awaitable<std::uint64_t> FencedCheckpointStore::load_fence_async(
    std::string owner_scope, std::string run_id) {
    co_return co_await inner_->load_fence_async(
        std::move(owner_scope), std::move(run_id));
}

bool FencedCheckpointStore::requires_managed_budget(const std::string& thread_id) {
    return inner_->requires_managed_budget(thread_id);
}
asio::awaitable<bool> FencedCheckpointStore::requires_managed_budget_async(std::string thread_id) {
    co_return co_await inner_->requires_managed_budget_async(std::move(thread_id));
}

std::shared_ptr<OwnedManagedBudgetLease> FencedCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment) {
    return inner_->acquire_managed_budget_lease(
        scope, expected_checkpoint_id, expected_checkpoint_commitment, effective_fence());
}
std::shared_ptr<OwnedManagedBudgetLease> FencedCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& expected_checkpoint_id,
    const std::string& expected_checkpoint_commitment, const CheckpointWriteFence& fence) {
    return inner_->acquire_managed_budget_lease(
        scope, expected_checkpoint_id, expected_checkpoint_commitment, effective_fence(fence));
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
FencedCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment) {
    co_return co_await inner_->acquire_managed_budget_lease_async(
        std::move(scope), std::move(expected_checkpoint_id),
        std::move(expected_checkpoint_commitment), effective_fence());
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>>
FencedCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id,
    std::string expected_checkpoint_commitment, CheckpointWriteFence fence) {
    co_return co_await inner_->acquire_managed_budget_lease_async(
        std::move(scope), std::move(expected_checkpoint_id),
        std::move(expected_checkpoint_commitment), effective_fence(fence));
}
ManagedBudgetEffectReceipt FencedCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest) {
    return inner_->begin_managed_budget_effect(
        lease, effect_id, exact_claim_amount, prepared_request_digest, effective_fence());
}
ManagedBudgetEffectReceipt FencedCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& effect_id,
    std::uint64_t exact_claim_amount, const std::string& prepared_request_digest,
    const CheckpointWriteFence& fence) {
    return inner_->begin_managed_budget_effect(
        lease, effect_id, exact_claim_amount, prepared_request_digest, effective_fence(fence));
}
asio::awaitable<ManagedBudgetEffectReceipt>
FencedCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest) {
    co_return co_await inner_->begin_managed_budget_effect_async(
        std::move(lease), std::move(effect_id), exact_claim_amount,
        std::move(prepared_request_digest), effective_fence());
}
asio::awaitable<ManagedBudgetEffectReceipt>
FencedCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id,
    std::uint64_t exact_claim_amount, std::string prepared_request_digest,
    CheckpointWriteFence fence) {
    co_return co_await inner_->begin_managed_budget_effect_async(
        std::move(lease), std::move(effect_id), exact_claim_amount,
        std::move(prepared_request_digest), effective_fence(fence));
}
void FencedCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
    const UsageAccumulator::AuthoritySnapshot& authority) {
    inner_->settle_managed_budget_effect(
        lease, effect, std::move(genuine_outcome), authority, effective_fence());
}
void FencedCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const ManagedBudgetEffectReceipt& effect, sp::runtime::Result genuine_outcome,
    const UsageAccumulator::AuthoritySnapshot& authority, const CheckpointWriteFence& fence) {
    inner_->settle_managed_budget_effect(
        lease, effect, std::move(genuine_outcome), authority, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) {
    co_await inner_->settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(genuine_outcome),
        std::move(authority), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence fence) {
    co_await inner_->settle_managed_budget_effect_async(
        std::move(lease), std::move(effect), std::move(genuine_outcome),
        std::move(authority), effective_fence(fence));
}
void FencedCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) {
    inner_->publish_managed_budget_checkpoint(lease, checkpoint, effective_fence());
}
void FencedCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence) {
    inner_->publish_managed_budget_checkpoint(lease, checkpoint, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) {
    co_await inner_->publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(checkpoint), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence fence) {
    co_await inner_->publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(checkpoint), effective_fence(fence));
}
void FencedCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    inner_->release_managed_budget_lease(lease, effective_fence());
}
void FencedCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const CheckpointWriteFence& fence) {
    inner_->release_managed_budget_lease(lease, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease) {
    co_await inner_->release_managed_budget_lease_async(std::move(lease), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) {
    co_await inner_->release_managed_budget_lease_async(
        std::move(lease), effective_fence(fence));
}
bool FencedCheckpointStore::retains_native_checkpoint() const noexcept {
    return inner_->retains_native_checkpoint();
}
void FencedCheckpointStore::publish_managed_budget_fork(
    const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork) {
    inner_->publish_managed_budget_fork(
        authenticated_source, genuine_shared_bank_fork, effective_fence());
}
void FencedCheckpointStore::publish_managed_budget_fork(
    const Checkpoint& authenticated_source, const Checkpoint& genuine_shared_bank_fork,
    const CheckpointWriteFence& fence) {
    inner_->publish_managed_budget_fork(
        authenticated_source, genuine_shared_bank_fork, effective_fence(fence));
}
asio::awaitable<void> FencedCheckpointStore::publish_managed_budget_fork_async(
    Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) {
    co_await inner_->publish_managed_budget_fork_async(
        std::move(authenticated_source), std::move(genuine_shared_bank_fork), effective_fence());
}
asio::awaitable<void> FencedCheckpointStore::publish_managed_budget_fork_async(
    Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
    CheckpointWriteFence fence) {
    co_await inner_->publish_managed_budget_fork_async(
        std::move(authenticated_source), std::move(genuine_shared_bank_fork), effective_fence(fence));
}

// =========================================================================
// CheckpointPhase <-> string
// =========================================================================
const char* to_string(CheckpointPhase phase) {
    switch (phase) {
        case CheckpointPhase::Before:        return "before";
        case CheckpointPhase::After:         return "after";
        case CheckpointPhase::Completed:     return "completed";
        case CheckpointPhase::NodeInterrupt: return "node_interrupt";
        case CheckpointPhase::Updated:       return "updated";
    }
    return "unknown";  // unreachable — all enum values handled
}

CheckpointPhase parse_checkpoint_phase(std::string_view s) {
    if (s == "before")         return CheckpointPhase::Before;
    if (s == "after")          return CheckpointPhase::After;
    if (s == "completed")      return CheckpointPhase::Completed;
    if (s == "node_interrupt") return CheckpointPhase::NodeInterrupt;
    if (s == "updated")        return CheckpointPhase::Updated;
    throw std::invalid_argument(
        "parse_checkpoint_phase: unknown phase '" + std::string(s) + "'");
}

// =========================================================================
// UUID v4 generation
// =========================================================================
std::string Checkpoint::generate_id() {
    static thread_local std::mt19937 gen{std::random_device{}()};
    std::uniform_int_distribution<uint32_t> dist(0, 0xFFFFFFFF);

    auto r = [&]() { return dist(gen); };

    uint32_t a = r(), b = r(), c = r(), d = r();
    // Set version (4) and variant (10xx)
    b = (b & 0xFFFF0FFF) | 0x00004000;
    c = (c & 0x3FFFFFFF) | 0x80000000;

    std::ostringstream ss;
    ss << std::hex << std::setfill('0')
       << std::setw(8) << a << '-'
       << std::setw(4) << (b >> 16) << '-'
       << std::setw(4) << (b & 0xFFFF) << '-'
       << std::setw(4) << (c >> 16) << '-'
       << std::setw(4) << (c & 0xFFFF)
       << std::setw(8) << d;
    return ss.str();
}

// =========================================================================
// InMemoryCheckpointStore
// =========================================================================
//
// Channel-blob deduplication
// ──────────────────────────
// On `save()` each channel value is moved out of the cp's inline
// `channel_values["channels"][n]["value"]` and into `blobs_`, keyed by
// (thread_id, channel_name, version). The cp itself is stored as a
// shell that retains only `version` per channel. On `load_*()` the
// shell is rehydrated by joining the pointers back with the blob map.
//
// A key can meet two values: a second line of history in a thread counts
// the versions of its channels from the checkpoint it continues, and
// reaches a number the first line used. A value that is the same as the
// one at its key (detail::checkpoint_blob_values_equal) shares it; another
// value is kept beside it in `blob_variants_`, and the shell names its place.
//
// Why this is helpful: a typical super-step touches only a handful of
// channels; the rest carry over unchanged at the same version. Without
// dedup, every cp would re-store every channel — `O(steps × channels)`
// blobs. With dedup it's `O(distinct (channel, version) pairs)`, which
// in steady state is `O(steps + channels)`.

// The neograph::json wrapper has no in-place erase and `items()` yields
// pairs by value, so split_/join_ rebuild a fresh `channels` object
// rather than mutating in place. The cost is one extra deep copy per cp
// transition; in exchange we keep blob dedup on the persistence path.

Checkpoint InMemoryCheckpointStore::split_blobs_locked(
    Checkpoint cp, const detail::CheckpointSaveDelta* delta) {
    using neograph::detail::JsonBuilder;
    using neograph::detail::JsonNode;
    using neograph::detail::JsonTree;
    const JsonNode root = JsonTree::root(cp.channel_values);
    if (!root.is_object()) return cp;
    const JsonNode channels_in = root.member("channels");
    if (!channels_in.is_object()) return cp;

    JsonNode parent_channels{};
    bool     lineage_ok = false;
    if (delta != nullptr && delta->parent_token != 0 &&
        !delta->inherited_channels.empty() && cp.parent_id == delta->parent_id) {
        const auto parent_it = by_id_.find(delta->parent_id);
        if (parent_it != by_id_.end() &&
            parent_it->second.save_token == delta->parent_token &&
            parent_it->second.cp.thread_id == cp.thread_id) {
            const JsonNode p_root = JsonTree::root(parent_it->second.cp.channel_values);
            if (p_root.is_object()) {
                parent_channels = p_root.member("channels");
                if (parent_channels.is_object()) lineage_ok = true;
            }
        }
    }

    JsonBuilder        b;
    JsonBuilder::Value shell_channels = b.object();
    std::string        lookup_name;
    // The other values this save finds, stored after the loop: a save that throws in it stores none of
    // them. Allocated only when one is found.
    std::vector<std::pair<std::tuple<std::string, std::string, uint64_t>, json>> found_others;
    for (const auto member : channels_in.members()) {
        const std::string_view name_sv = member.name();
        const JsonNode         ch      = member.value();
        const JsonNode         version_node = ch.is_object() ? ch.member("version") : JsonNode{};
        if (!version_node.is_valid()) {
            // Unknown shape — pass through verbatim so we don't lose data.
            b.add(shell_channels, name_sv, b.copy(ch));
            continue;
        }
        const JsonNode value_node = ch.member("value");
        if (!value_node.is_valid()) {
            // A version and no value: nothing to keep apart. The shell holds the channel as it was saved,
            // as the object its "variant" names (the shell of a stored value names a number there).
            const JsonBuilder::Value kept = b.object();
            b.add(kept, "version", b.copy(version_node));
            b.add(kept, "variant", b.copy(ch));
            b.add(shell_channels, name_sv, kept);
            continue;
        }
        const uint64_t ver = version_node.is_unsigned()
                                 ? version_node.as_unsigned()
                                 : (version_node.is_signed()
                                        ? static_cast<uint64_t>(version_node.as_signed())
                                        : JsonTree::view(cp.channel_values, version_node).get<uint64_t>());

        if (lineage_ok) {
            lookup_name.assign(name_sv);
            if (delta->inherited_channels.contains(lookup_name)) {
                const JsonNode parent_ch = parent_channels.member(name_sv);
                if (parent_ch.is_object() && !parent_ch.member("value").is_valid()) {
                    const JsonNode p_ver_node = parent_ch.member("version");
                    bool           ver_match  = false;
                    if (p_ver_node.is_valid()) {
                        if (p_ver_node.is_unsigned()) {
                            ver_match = (p_ver_node.as_unsigned() == ver);
                        } else if (p_ver_node.is_signed()) {
                            const auto s = p_ver_node.as_signed();
                            ver_match    = (s >= 0 && static_cast<uint64_t>(s) == ver);
                        }
                    }
                    if (ver_match) {
                        const JsonNode p_var_node = parent_ch.member("variant");
                        if (!p_var_node.is_valid()) {
                            const JsonBuilder::Value entry = b.object();
                            b.add(entry, "version", b.make(static_cast<unsigned long long>(ver)));
                            b.add(shell_channels, name_sv, entry);
                            continue;
                        }
                        if (p_var_node.is_unsigned() || p_var_node.is_signed()) {
                            const JsonBuilder::Value entry = b.object();
                            b.add(entry, "version", b.make(static_cast<unsigned long long>(ver)));
                            b.add(entry, "variant", b.copy(p_var_node));
                            b.add(shell_channels, name_sv, entry);
                            continue;
                        }
                    }
                }
            }
        }

        uint64_t   place  = 0;
        auto       key    = std::make_tuple(cp.thread_id, std::string(name_sv), ver);
        const auto stored = blobs_.lower_bound(key);
        if (stored == blobs_.end() || stored->first != key) {
            blobs_.emplace_hint(stored, std::move(key), JsonTree::detached_view(cp.channel_values, value_node));
        } else {
            ++blob_comparisons_;
            if (!detail::checkpoint_blob_values_equal_nodes(
                    JsonTree::root(stored->second), value_node, &blob_values_walked_)) {
                const auto        others = blob_variants_.find(key);
                const std::size_t kept   = others == blob_variants_.end() ? 0 : others->second.size();
                for (std::size_t index = 0; index < kept && place == 0; ++index) {
                    ++blob_comparisons_;
                    if (detail::checkpoint_blob_values_equal_nodes(
                            JsonTree::root(others->second[index]), value_node,
                            &blob_values_walked_)) {
                        place = index + 1;
                    }
                }
                if (place == 0) {
                    place = kept + 1;
                    found_others.emplace_back(std::move(key),
                                              JsonTree::detached_view(cp.channel_values, value_node));
                }
            }
        }
        const JsonBuilder::Value entry = b.object();
        b.add(entry, "version", b.make(static_cast<unsigned long long>(ver)));
        if (place != 0) b.add(entry, "variant", b.make(static_cast<unsigned long long>(place)));
        b.add(shell_channels, name_sv, entry);
    }
    for (auto& [key, value] : found_others) blob_variants_[key].push_back(std::move(value));

    JsonTree::append_member(cp.channel_values, "channels", std::move(b).finish(shell_channels));
    return cp;
}

bool InMemoryCheckpointStore::same_blob_value_locked(const json& stored, const json& value) {
    ++blob_comparisons_;
    return detail::checkpoint_blob_values_equal(stored, value, &blob_values_walked_);
}

Checkpoint InMemoryCheckpointStore::join_blobs_locked(Checkpoint cp) const {
    if (!cp.channel_values.is_object()) return cp;
    if (!cp.channel_values.contains("channels")) return cp;
    json channels_in = cp.channel_values["channels"];
    if (!channels_in.is_object()) return cp;

    json full_channels = json::object();
    for (auto [name, ch] : channels_in.items()) {
        if (!ch.is_object() || !ch.contains("version")) {
            full_channels[name] = ch;
            continue;
        }
        if (!ch.contains("value") && ch.contains("variant") && ch["variant"].is_object()) {
            // A channel saved with a version and no value, as it was saved.
            full_channels[name] = ch["variant"];
            continue;
        }
        json entry = json::object();
        entry["version"] = ch["version"];
        if (ch.contains("value")) {
            // Already inline (legacy blob never went through split_, or a
            // shape we deliberately preserved) — keep as-is.
            entry["value"] = ch["value"];
        } else {
            uint64_t ver = ch["version"].get<uint64_t>();
            auto key = std::make_tuple(cp.thread_id, name, ver);
            // Defensive: missing blob yields null, never throws. Indicates
            // store corruption (cp shell present, blob evicted) — caller
            // sees a deserializable but stale value rather than a crash.
            if (ch.contains("variant")) {
                // Another value stored at the key: "variant" n is the n-th.
                const uint64_t place = ch["variant"].get<uint64_t>();
                auto it = blob_variants_.find(key);
                entry["value"] = (it != blob_variants_.end() && place >= 1 && place <= it->second.size())
                                     ? it->second[place - 1] : json();
            } else {
                auto it = blobs_.find(key);
                entry["value"] = (it != blobs_.end()) ? it->second : json();
            }
        }
        full_channels[name] = entry;
    }

    cp.channel_values["channels"] = std::move(full_channels);
    return cp;
}

void InMemoryCheckpointStore::erase_thread_blobs_locked(const std::string& thread_id) {
    for (auto bit = blobs_.begin(); bit != blobs_.end(); ) {
        if (std::get<0>(bit->first) == thread_id) {
            bit = blobs_.erase(bit);
        } else {
            ++bit;
        }
    }
    for (auto bit = blob_variants_.begin(); bit != blob_variants_.end(); ) {
        if (std::get<0>(bit->first) == thread_id) {
            bit = blob_variants_.erase(bit);
        } else {
            ++bit;
        }
    }
}

void InMemoryCheckpointStore::set_write_guard(WriteGuard write_guard) {
    std::lock_guard lock(hook_mutex_);
    write_guard_ = std::move(write_guard);
}

void InMemoryCheckpointStore::set_raise_guard(RaiseGuard raise_guard) {
    std::lock_guard lock(hook_mutex_);
    raise_guard_ = std::move(raise_guard);
}

void InMemoryCheckpointStore::set_before_write_hook(BeforeWriteHook before_write_hook) {
    std::lock_guard lock(hook_mutex_);
    before_write_hook_ = std::move(before_write_hook);
}

void InMemoryCheckpointStore::invoke_before_write_hook(const CheckpointWriteFence& fence) {
    if (!fence.active()) return;
    BeforeWriteHook hook;
    {
        std::lock_guard hook_lock(hook_mutex_);
        hook = before_write_hook_;
    }
    if (hook) hook(fence);
}

void InMemoryCheckpointStore::check_and_upsert_fence_locked(
    const CheckpointWriteFence& fence) {
    fence.validate();
    if (!fence.active()) return;
    auto& stored = fences_[{fence.owner_scope, fence.run_id}];
    if (stored > fence.fence) {
        throw CheckpointWriteFenceError(CheckpointWriteFenceRefusal{
            fence.owner_scope, fence.run_id, fence.fence, stored});
    }
    if (fence.fence > stored) {
        stored = fence.fence;
    }
    WriteGuard guard;
    {
        std::lock_guard hook_lock(hook_mutex_);
        guard = write_guard_;
    }
    if (guard) guard(fence);
}

std::uint64_t InMemoryCheckpointStore::raise_fence(
    const std::string& owner_scope,
    const std::string& run_id,
    std::uint64_t min_fence) {
    if (run_id.empty() || min_fence == 0) {
        throw std::invalid_argument(
            "InMemoryCheckpointStore::raise_fence requires non-empty run_id and min_fence > 0");
    }
    std::lock_guard write_lock(write_mutex_);
    std::uint64_t result = 0;
    {
        std::lock_guard lock(mutex_);
        auto& stored = fences_[{owner_scope, run_id}];
        if (min_fence > stored) {
            stored = min_fence;
        }
        result = stored;
    }
    RaiseGuard guard;
    {
        std::lock_guard hook_lock(hook_mutex_);
        guard = raise_guard_;
    }
    if (guard) guard(owner_scope, run_id, result);
    return result;
}

asio::awaitable<std::uint64_t> InMemoryCheckpointStore::raise_fence_async(
    std::string owner_scope, std::string run_id, std::uint64_t min_fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_return co_await CheckpointStore::raise_fence_async(
            std::move(owner_scope), std::move(run_id), min_fence);
    }
    co_return raise_fence(owner_scope, run_id, min_fence);
}

std::uint64_t InMemoryCheckpointStore::load_fence(
    const std::string& owner_scope,
    const std::string& run_id) {
    if (run_id.empty()) return 0;
    std::lock_guard lock(mutex_);
    auto it = fences_.find({owner_scope, run_id});
    return it == fences_.end() ? 0 : it->second;
}

asio::awaitable<std::uint64_t> InMemoryCheckpointStore::load_fence_async(
    std::string owner_scope, std::string run_id) {
    if (!is_exact_in_memory_store(*this)) {
        co_return co_await CheckpointStore::load_fence_async(
            std::move(owner_scope), std::move(run_id));
    }
    co_return load_fence(owner_scope, run_id);
}

void InMemoryCheckpointStore::save(const Checkpoint& cp) {
    (void)save_with_delta_impl(cp, nullptr, nullptr);
}

void InMemoryCheckpointStore::save(const Checkpoint& cp,
                                   const CheckpointWriteFence& fence) {
    (void)save_with_delta_impl(cp, &fence, nullptr);
}

std::uint64_t InMemoryCheckpointStore::save_with_delta_impl(
    const Checkpoint& cp,
    const CheckpointWriteFence* fence,
    const detail::CheckpointSaveDelta* delta) {
    std::optional<std::lock_guard<std::mutex>> write_lock;
    if (fence) {
        fence->validate();
        invoke_before_write_hook(*fence);
        write_lock.emplace(write_mutex_);
        if (!is_exact_in_memory_store(*this)) {
            {
                std::lock_guard lock(mutex_);
                check_and_upsert_fence_locked(*fence);
            }
            this->save(cp);
            return 0;
        }
    }
    std::lock_guard lock(mutex_);
    if (fence) check_and_upsert_fence_locked(*fence);
    // Ordinary new rows never advance the trusted current branch. Replacing
    // that exact ID with edited content or custody permanently invalidates it.
    const auto previous = by_id_.lower_bound(cp.id);
    const bool resaved  = previous != by_id_.end() && previous->first == cp.id;
    if (resaved) {
        if (const auto branch = managed_budget_branch_heads_.find(previous->second.cp.thread_id);
            branch != managed_budget_branch_heads_.end() && branch->second.checkpoint_id == cp.id &&
            (branch->second.commitment != managed_budget_checkpoint_commitment(cp) ||
             branch->second.native_history != cp.native_history))
            branch->second.valid = false;
    }
    if (detail::ManagedBudgetJournalAccess::checkpoint_requires_obligation(cp))
        managed_budget_obligations_.insert(cp.thread_id);
    Checkpoint          shell = split_blobs_locked(cp, delta);
    const std::uint64_t token = next_save_token_++;
    if (resaved) {
        previous->second.cp         = shell;
        previous->second.save_token = token;
    } else {
        by_id_.emplace_hint(previous, shell.id, StoredCheckpoint{shell, token});
    }
    // A thread's history is its save order, newest last, one entry per ID:
    // load_latest returns the checkpoint saved last, and a re-saved ID moves
    // to the newest position, as in the SQLite and PostgreSQL stores.
    auto& history = by_thread_[shell.thread_id];
    bool  replaced = false;
    if (resaved) {
        const auto stale = std::find_if(history.begin(), history.end(),
            [&](const Checkpoint& saved) { return saved.id == shell.id; });
        if (stale != history.end()) {
            *stale = std::move(shell);
            std::rotate(stale, stale + 1, history.end());
            replaced = true;
        }
    }
    if (!replaced) history.push_back(std::move(shell));
    return token;
}

std::optional<Checkpoint> InMemoryCheckpointStore::load_latest(
    const std::string& thread_id) {
    std::lock_guard lock(mutex_);
    auto it = by_thread_.find(thread_id);
    if (it == by_thread_.end() || it->second.empty()) return std::nullopt;
    return join_blobs_locked(it->second.back());
}

std::optional<Checkpoint> InMemoryCheckpointStore::load_by_id(
    const std::string& id) {
    std::lock_guard lock(mutex_);
    auto it = by_id_.find(id);
    if (it == by_id_.end()) return std::nullopt;
    return join_blobs_locked(it->second.cp);
}

std::vector<Checkpoint> InMemoryCheckpointStore::list(
    const std::string& thread_id, int limit) {
    std::lock_guard lock(mutex_);
    auto it = by_thread_.find(thread_id);
    if (it == by_thread_.end()) return {};

    auto& vec = it->second;
    int count = std::min(limit, static_cast<int>(vec.size()));

    // Materialize each shell on the way out so callers always see full
    // inline values, matching pre-dedup behavior.
    std::vector<Checkpoint> result;
    result.reserve(count);
    for (auto rit = vec.rbegin(); rit != vec.rbegin() + count; ++rit) {
        result.push_back(join_blobs_locked(*rit));
    }
    return result;
}

void InMemoryCheckpointStore::delete_thread(const std::string& thread_id) {
    std::lock_guard lock(mutex_);
    if (const auto branch = managed_budget_branch_heads_.find(thread_id);
        branch != managed_budget_branch_heads_.end()) branch->second.valid = false;
    auto it = by_thread_.find(thread_id);
    if (it != by_thread_.end()) {
        for (const auto& cp : it->second) {
            by_id_.erase(cp.id);
        }
        by_thread_.erase(it);
    }
    // Drop blobs for the thread. Linear scan; acceptable because
    // delete_thread is administrative, not on the hot path.
    erase_thread_blobs_locked(thread_id);
}

void InMemoryCheckpointStore::delete_thread(const std::string& thread_id,
                                            const CheckpointWriteFence& fence) {
    fence.validate();
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    if (!is_exact_in_memory_store(*this)) {
        {
            std::lock_guard lock(mutex_);
            check_and_upsert_fence_locked(fence);
        }
        this->delete_thread(thread_id);
        return;
    }
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    if (const auto branch = managed_budget_branch_heads_.find(thread_id);
        branch != managed_budget_branch_heads_.end()) branch->second.valid = false;
    auto it = by_thread_.find(thread_id);
    if (it != by_thread_.end()) {
        for (const auto& cp : it->second) {
            by_id_.erase(cp.id);
        }
        by_thread_.erase(it);
    }
    erase_thread_blobs_locked(thread_id);
}

asio::awaitable<void> InMemoryCheckpointStore::save_async(const Checkpoint& cp) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, Checkpoint cp) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::save_async(cp);
                co_return;
            }
            self->save(cp);
        }
    };
    return Impl::run(this, cp);
}

asio::awaitable<void> InMemoryCheckpointStore::save_async(
    const Checkpoint& cp, CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, Checkpoint cp,
                                         CheckpointWriteFence fence) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::save_async(cp, std::move(fence));
                co_return;
            }
            self->save(cp, fence);
        }
    };
    return Impl::run(this, cp, std::move(fence));
}

asio::awaitable<std::optional<Checkpoint>>
InMemoryCheckpointStore::load_latest_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(InMemoryCheckpointStore* self,
                                                              std::string thread_id) {
            if (!is_exact_in_memory_store(*self)) {
                co_return co_await self->CheckpointStore::load_latest_async(thread_id);
            }
            co_return self->load_latest(thread_id);
        }
    };
    return Impl::run(this, thread_id);
}

asio::awaitable<std::optional<Checkpoint>>
InMemoryCheckpointStore::load_by_id_async(const std::string& id) {
    struct Impl {
        static asio::awaitable<std::optional<Checkpoint>> run(InMemoryCheckpointStore* self,
                                                              std::string id) {
            if (!is_exact_in_memory_store(*self)) {
                co_return co_await self->CheckpointStore::load_by_id_async(id);
            }
            co_return self->load_by_id(id);
        }
    };
    return Impl::run(this, id);
}

asio::awaitable<std::vector<Checkpoint>>
InMemoryCheckpointStore::list_async(const std::string& thread_id, int limit) {
    struct Impl {
        static asio::awaitable<std::vector<Checkpoint>> run(InMemoryCheckpointStore* self,
                                                            std::string thread_id, int limit) {
            if (!is_exact_in_memory_store(*self)) {
                co_return co_await self->CheckpointStore::list_async(thread_id, limit);
            }
            co_return self->list(thread_id, limit);
        }
    };
    return Impl::run(this, thread_id, limit);
}

asio::awaitable<void>
InMemoryCheckpointStore::delete_thread_async(const std::string& thread_id) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::delete_thread_async(thread_id);
                co_return;
            }
            self->delete_thread(thread_id);
        }
    };
    return Impl::run(this, thread_id);
}

asio::awaitable<void>
InMemoryCheckpointStore::delete_thread_async(const std::string& thread_id,
                                             CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id,
                                         CheckpointWriteFence fence) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::delete_thread_async(thread_id, std::move(fence));
                co_return;
            }
            self->delete_thread(thread_id, fence);
        }
    };
    return Impl::run(this, thread_id, std::move(fence));
}

asio::awaitable<void> InMemoryCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::put_writes_async(
                    thread_id, parent_checkpoint_id, write);
                co_return;
            }
            self->put_writes(thread_id, parent_checkpoint_id, write);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write);
}

asio::awaitable<void> InMemoryCheckpointStore::put_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id, PendingWrite write,
                                         CheckpointWriteFence fence) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::put_writes_async(
                    thread_id, parent_checkpoint_id, write, std::move(fence));
                co_return;
            }
            self->put_writes(thread_id, parent_checkpoint_id, write, fence);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(fence));
}

asio::awaitable<std::vector<PendingWrite>>
InMemoryCheckpointStore::get_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<std::vector<PendingWrite>> run(InMemoryCheckpointStore* self,
                                                              std::string thread_id,
                                                              std::string parent_checkpoint_id) {
            if (!is_exact_in_memory_store(*self)) {
                co_return co_await self->CheckpointStore::get_writes_async(
                    thread_id, parent_checkpoint_id);
            }
            co_return self->get_writes(thread_id, parent_checkpoint_id);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}

asio::awaitable<void> InMemoryCheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::clear_writes_async(
                    thread_id, parent_checkpoint_id);
                co_return;
            }
            self->clear_writes(thread_id, parent_checkpoint_id);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id);
}

asio::awaitable<void> InMemoryCheckpointStore::clear_writes_async(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    CheckpointWriteFence fence) {
    struct Impl {
        static asio::awaitable<void> run(InMemoryCheckpointStore* self, std::string thread_id,
                                         std::string parent_checkpoint_id,
                                         CheckpointWriteFence fence) {
            if (!is_exact_in_memory_store(*self)) {
                co_await self->CheckpointStore::clear_writes_async(
                    thread_id, parent_checkpoint_id, std::move(fence));
                co_return;
            }
            self->clear_writes(thread_id, parent_checkpoint_id, fence);
        }
    };
    return Impl::run(this, thread_id, parent_checkpoint_id, std::move(fence));
}

asio::awaitable<void> InMemoryCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::commit_step_async(
            std::move(checkpoint), std::move(managed_budget_lease), std::move(clear_writes_parent_id));
        co_return;
    }
    commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id);
}

asio::awaitable<void> InMemoryCheckpointStore::commit_step_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::commit_step_async(
            std::move(checkpoint), std::move(managed_budget_lease), std::move(clear_writes_parent_id),
            std::move(fence));
        co_return;
    }
    commit_step(checkpoint, managed_budget_lease, clear_writes_parent_id, fence);
}
asio::awaitable<void> InMemoryCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id) {
    co_await commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease), std::move(clear_writes_parent_id));
}
asio::awaitable<void> InMemoryCheckpointStore::commit_step_interior_async(
    Checkpoint checkpoint,
    std::shared_ptr<OwnedManagedBudgetLease> managed_budget_lease,
    std::string clear_writes_parent_id,
    CheckpointWriteFence fence) {
    co_await commit_step_async(
        std::move(checkpoint), std::move(managed_budget_lease), std::move(clear_writes_parent_id),
        std::move(fence));
}

bool InMemoryCheckpointStore::requires_managed_budget(const std::string& thread_id) {
    std::lock_guard lock(mutex_);
    return managed_budget_obligations_.contains(thread_id);
}
asio::awaitable<bool> InMemoryCheckpointStore::requires_managed_budget_async(std::string thread_id) {
    if (!is_exact_in_memory_store(*this))
        co_return co_await CheckpointStore::requires_managed_budget_async(std::move(thread_id));
    co_return requires_managed_budget(thread_id);
}

// The managed-budget operations of the exact in-memory store, as the checkpoint operations above: on the calling
// thread. A subclass may override the synchronous forms, so it takes the base class's path.
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> InMemoryCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id, std::string expected_checkpoint_commitment) {
    if (!is_exact_in_memory_store(*this))
        co_return co_await CheckpointStore::acquire_managed_budget_lease_async(
            std::move(scope), std::move(expected_checkpoint_id), std::move(expected_checkpoint_commitment));
    co_return acquire_managed_budget_lease(scope, expected_checkpoint_id, expected_checkpoint_commitment);
}
asio::awaitable<std::shared_ptr<OwnedManagedBudgetLease>> InMemoryCheckpointStore::acquire_managed_budget_lease_async(
    ManagedBudgetLeaseScope scope, std::string expected_checkpoint_id, std::string expected_checkpoint_commitment,
    CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this))
        co_return co_await CheckpointStore::acquire_managed_budget_lease_async(
            std::move(scope), std::move(expected_checkpoint_id), std::move(expected_checkpoint_commitment),
            std::move(fence));
    co_return acquire_managed_budget_lease(scope, expected_checkpoint_id, expected_checkpoint_commitment, fence);
}
asio::awaitable<ManagedBudgetEffectReceipt> InMemoryCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id, std::uint64_t exact_claim_amount,
    std::string prepared_request_digest) {
    if (!is_exact_in_memory_store(*this))
        co_return co_await CheckpointStore::begin_managed_budget_effect_async(
            std::move(lease), std::move(effect_id), exact_claim_amount, std::move(prepared_request_digest));
    co_return begin_managed_budget_effect(lease, effect_id, exact_claim_amount, prepared_request_digest);
}
asio::awaitable<ManagedBudgetEffectReceipt> InMemoryCheckpointStore::begin_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, std::string effect_id, std::uint64_t exact_claim_amount,
    std::string prepared_request_digest, CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this))
        co_return co_await CheckpointStore::begin_managed_budget_effect_async(
            std::move(lease), std::move(effect_id), exact_claim_amount, std::move(prepared_request_digest),
            std::move(fence));
    co_return begin_managed_budget_effect(lease, effect_id, exact_claim_amount, prepared_request_digest, fence);
}
asio::awaitable<void> InMemoryCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::settle_managed_budget_effect_async(
            std::move(lease), std::move(effect), std::move(genuine_outcome), std::move(authority));
        co_return;
    }
    settle_managed_budget_effect(lease, effect, genuine_outcome, authority);
}
asio::awaitable<void> InMemoryCheckpointStore::settle_managed_budget_effect_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, ManagedBudgetEffectReceipt effect,
    sp::runtime::Result genuine_outcome, UsageAccumulator::AuthoritySnapshot authority,
    CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::settle_managed_budget_effect_async(
            std::move(lease), std::move(effect), std::move(genuine_outcome), std::move(authority),
            std::move(fence));
        co_return;
    }
    settle_managed_budget_effect(lease, effect, genuine_outcome, authority, fence);
}
asio::awaitable<void> InMemoryCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::publish_managed_budget_checkpoint_async(std::move(lease), std::move(checkpoint));
        co_return;
    }
    publish_managed_budget_checkpoint(lease, checkpoint);
}
asio::awaitable<void> InMemoryCheckpointStore::publish_managed_budget_checkpoint_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, Checkpoint checkpoint,
    CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::publish_managed_budget_checkpoint_async(
            std::move(lease), std::move(checkpoint), std::move(fence));
        co_return;
    }
    publish_managed_budget_checkpoint(lease, checkpoint, fence);
}
asio::awaitable<void> InMemoryCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::release_managed_budget_lease_async(std::move(lease));
        co_return;
    }
    release_managed_budget_lease(lease);
}
asio::awaitable<void> InMemoryCheckpointStore::release_managed_budget_lease_async(
    std::shared_ptr<OwnedManagedBudgetLease> lease, CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::release_managed_budget_lease_async(
            std::move(lease), std::move(fence));
        co_return;
    }
    release_managed_budget_lease(lease, fence);
}
asio::awaitable<void> InMemoryCheckpointStore::publish_managed_budget_fork_async(
    Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::publish_managed_budget_fork_async(
            std::move(authenticated_source), std::move(genuine_shared_bank_fork));
        co_return;
    }
    publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork);
}
asio::awaitable<void> InMemoryCheckpointStore::publish_managed_budget_fork_async(
    Checkpoint authenticated_source, Checkpoint genuine_shared_bank_fork,
    CheckpointWriteFence fence) {
    if (!is_exact_in_memory_store(*this)) {
        co_await CheckpointStore::publish_managed_budget_fork_async(
            std::move(authenticated_source), std::move(genuine_shared_bank_fork), std::move(fence));
        co_return;
    }
    publish_managed_budget_fork(authenticated_source, genuine_shared_bank_fork, fence);
}

const InMemoryCheckpointStore::ManagedBudgetBranchHead&
InMemoryCheckpointStore::authenticate_managed_budget_branch_locked(
    const Checkpoint& source, const std::string& commitment) const {
    const auto branch = managed_budget_branch_heads_.find(source.thread_id);
    const auto stored = by_id_.find(source.id);
    if (branch == managed_budget_branch_heads_.end() || !branch->second.valid ||
        branch->second.checkpoint_id != source.id || branch->second.commitment != commitment ||
        branch->second.native_history != source.native_history || stored == by_id_.end() ||
        stored->second.cp.thread_id != source.thread_id || stored->second.cp.native_history != source.native_history ||
        managed_budget_checkpoint_commitment(source) != commitment ||
        managed_budget_checkpoint_commitment(join_blobs_locked(stored->second.cp)) != commitment)
        throw std::invalid_argument("Managed-bank source is not the actual trusted current branch head");
    return branch->second;
}

void InMemoryCheckpointStore::validate_managed_budget_execution_locked(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const json& head) const {
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
    const auto& execution_key = lease->execution_storage_thread_id();
    const auto id = head.at("head_checkpoint_id").get<std::string_view>();
    if (id.empty()) {
        if (execution_key != key || lease->execution_thread_id() != lease->scope().thread_id)
            throw std::invalid_argument("Managed-bank unpublished root cannot acquire branch execution authority");
        return;
    }
    const auto branch = managed_budget_branch_heads_.find(execution_key);
    if (branch == managed_budget_branch_heads_.end() ||
        branch->second.financial_storage_thread_id != key ||
        branch->second.execution_thread_id != lease->execution_thread_id() ||
        branch->second.checkpoint_id != id ||
        branch->second.commitment != head.at("head_commitment").get<std::string_view>())
        throw std::invalid_argument("Managed-bank receipt does not select the current trusted execution branch");
}

std::shared_ptr<OwnedManagedBudgetLease> InMemoryCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment) {
    return acquire_managed_budget_lease(scope, id, commitment, CheckpointWriteFence{});
}
std::shared_ptr<OwnedManagedBudgetLease> InMemoryCheckpointStore::acquire_managed_budget_lease(
    const ManagedBudgetLeaseScope& scope, const std::string& id, const std::string& commitment,
    const CheckpointWriteFence& fence) {
    fence.validate();
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(scope);
    std::string execution_key = key;
    std::string execution_thread = scope.thread_id;
    if (!id.empty()) {
        const auto source = by_id_.find(id);
        if (source == by_id_.end())
            throw std::invalid_argument("Managed-bank source checkpoint is missing");
        auto complete_source = join_blobs_locked(source->second.cp);
        const auto& branch = authenticate_managed_budget_branch_locked(complete_source, commitment);
        if (branch.financial_storage_thread_id != key)
            throw std::invalid_argument("Managed-bank branch changed its original financial namespace");
        execution_key = complete_source.thread_id;
        execution_thread = branch.execution_thread_id;
    }
    const auto found = managed_budget_journals_.find(key);
    json candidate = found == managed_budget_journals_.end() ? json() : found->second;
    if (!id.empty()) detail::ManagedBudgetJournalAccess::select_branch_head(candidate, id, commitment);
    auto lease = detail::ManagedBudgetJournalAccess::acquire_branch(candidate,
        managed_budget_obligations_.contains(key), scope, id, commitment, execution_thread, execution_key);
    managed_budget_obligations_.insert(key);
    managed_budget_journals_[key] = std::move(candidate);
    detail::ManagedBudgetJournalAccess::refresh(lease, managed_budget_journals_.at(key));
    detail::ManagedBudgetJournalAccess::bind_cpp_native_retention(lease, managed_budget_journals_.at(key));
    return lease;
}
ManagedBudgetEffectReceipt InMemoryCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
    std::uint64_t amount, const std::string& digest) {
    return begin_managed_budget_effect(lease, id, amount, digest, CheckpointWriteFence{});
}
ManagedBudgetEffectReceipt InMemoryCheckpointStore::begin_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const std::string& id,
    std::uint64_t amount, const std::string& digest, const CheckpointWriteFence& fence) {
    fence.validate();
    if (!lease) throw std::invalid_argument("Managed-bank effect requires an owned lease");
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
    const auto head = managed_budget_journals_.find(key);
    if (head == managed_budget_journals_.end()) throw std::invalid_argument("Managed-bank journal is missing");
    validate_managed_budget_execution_locked(lease, head->second);
    detail::ManagedBudgetJournalAccess::bind_cpp_native_retention(lease, head->second);
    auto candidate = head->second;
    const auto effect_key = std::make_tuple(key, lease->bank_generation(), id);
    const auto found = managed_budget_effects_.find(effect_key);
    json effect = found == managed_budget_effects_.end() ? json() : found->second;
    auto receipt = detail::ManagedBudgetJournalAccess::begin(candidate, effect, lease, id, amount, digest);
    managed_budget_effects_[effect_key] = std::move(effect);
    head->second = std::move(candidate);
    detail::ManagedBudgetJournalAccess::refresh(lease, head->second);
    return receipt;
}
void InMemoryCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& receipt,
    sp::runtime::Result outcome, const UsageAccumulator::AuthoritySnapshot& authority) {
    settle_managed_budget_effect(lease, receipt, std::move(outcome), authority, CheckpointWriteFence{});
}
void InMemoryCheckpointStore::settle_managed_budget_effect(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const ManagedBudgetEffectReceipt& receipt,
    sp::runtime::Result outcome, const UsageAccumulator::AuthoritySnapshot& authority,
    const CheckpointWriteFence& fence) {
    fence.validate();
    if (!lease || !receipt.active()) throw std::invalid_argument("Managed-bank settlement requires owned custody");
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
    const auto head = managed_budget_journals_.find(key);
    const auto effect_key = std::make_tuple(key, lease->bank_generation(), receipt.effect_id());
    const auto found = managed_budget_effects_.find(effect_key);
    if (head == managed_budget_journals_.end() || found == managed_budget_effects_.end())
        throw std::invalid_argument("Managed-bank settlement lacks its original journal effect");
    validate_managed_budget_execution_locked(lease, head->second);
    auto candidate = head->second;
    auto effect = found->second;
    detail::ManagedBudgetJournalAccess::settle(candidate, effect, lease, receipt, outcome, authority);
    // Real immutable C++ outcome retains native seals when no archive exists.
    // Financial JSON is not a public native replay import.
    managed_budget_results_[effect_key] = std::move(outcome);
    found->second = std::move(effect);
    head->second = std::move(candidate);
    detail::ManagedBudgetJournalAccess::refresh(lease, head->second);
}
void InMemoryCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint) {
    publish_managed_budget_checkpoint(lease, checkpoint, CheckpointWriteFence{});
}
void InMemoryCheckpointStore::publish_managed_budget_checkpoint(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence) {
    (void)publish_managed_budget_with_delta_impl(lease, checkpoint, fence, nullptr);
}

std::uint64_t InMemoryCheckpointStore::publish_managed_budget_with_delta_impl(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease, const Checkpoint& checkpoint,
    const CheckpointWriteFence& fence, const detail::CheckpointSaveDelta* delta) {
    fence.validate();
    if (!lease) throw std::invalid_argument("Managed-bank checkpoint requires an owned lease");
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
    const auto head = managed_budget_journals_.find(key);
    if (head == managed_budget_journals_.end()) throw std::invalid_argument("Managed-bank journal is missing");
    if (by_id_.contains(checkpoint.id)) throw std::invalid_argument("Managed-bank checkpoint ID has already been used");
    const auto execution_key = lease->execution_storage_thread_id();
    const auto branch = managed_budget_branch_heads_.find(execution_key);
    if (!lease->head_checkpoint_id().empty()) {
        const auto source = by_id_.find(lease->head_checkpoint_id());
        if (source == by_id_.end())
            throw std::invalid_argument("Managed-bank publication source was removed");
        const auto& current = authenticate_managed_budget_branch_locked(
            join_blobs_locked(source->second.cp), lease->head_commitment());
        if (current.financial_storage_thread_id != key ||
            current.execution_thread_id != lease->execution_thread_id() ||
            source->second.cp.thread_id != execution_key)
            throw std::invalid_argument("Managed-bank publication changed its trusted execution branch");
    } else if (branch != managed_budget_branch_heads_.end() ||
               by_thread_.contains(execution_key) || execution_key != key) {
        throw std::invalid_argument("Managed-bank first publication target is not a fresh original branch");
    }
    auto candidate = head->second;
    detail::ManagedBudgetJournalAccess::publish(candidate, lease, checkpoint);
    auto shell = split_blobs_locked(checkpoint, delta);
    if (managed_budget_checkpoint_commitment(join_blobs_locked(shell)) !=
        managed_budget_checkpoint_commitment(checkpoint))
        throw std::invalid_argument("Managed-bank checkpoint cannot preserve its complete source state");
    ManagedBudgetBranchHead next_branch{key, lease->execution_thread_id(), checkpoint.id,
        candidate.at("head_commitment").get<std::string>(), checkpoint.native_history, true};
    const bool existing_branch = branch != managed_budget_branch_heads_.end();
    bool created_history = false;
    bool inserted_checkpoint = false;
    bool inserted_branch = false;
    std::uint64_t token = 0;
    try {
        auto [history, created] = by_thread_.try_emplace(execution_key);
        created_history = created;
        token = next_save_token_++;
        by_id_.emplace(checkpoint.id, StoredCheckpoint{shell, token});
        inserted_checkpoint = true;
        if (!existing_branch) {
            managed_budget_branch_heads_.emplace(execution_key, std::move(next_branch));
            inserted_branch = true;
        }
        history->second.push_back(std::move(shell));
    } catch (...) {
        if (inserted_branch) managed_budget_branch_heads_.erase(execution_key);
        if (inserted_checkpoint) by_id_.erase(checkpoint.id);
        if (created_history) by_thread_.erase(execution_key);
        throw;
    }
    if (existing_branch) branch->second = std::move(next_branch);
    head->second = std::move(candidate);
    detail::ManagedBudgetJournalAccess::refresh(lease, head->second);
    return token;
}

void InMemoryCheckpointStore::publish_managed_budget_fork(
    const Checkpoint& source, const Checkpoint& forked) {
    publish_managed_budget_fork(source, forked, CheckpointWriteFence{});
}
void InMemoryCheckpointStore::publish_managed_budget_fork(
    const Checkpoint& source, const Checkpoint& forked,
    const CheckpointWriteFence& fence) {
    fence.validate();
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto commitment = managed_budget_checkpoint_commitment(source);
    const auto& source_branch = authenticate_managed_budget_branch_locked(source, commitment);
    const auto head = managed_budget_journals_.find(source_branch.financial_storage_thread_id);
    if (head == managed_budget_journals_.end())
        throw std::invalid_argument("Managed-bank fork source has no original financial journal");
    auto candidate = head->second;
    detail::ManagedBudgetJournalAccess::select_branch_head(candidate, source.id, commitment);
    const auto execution_thread =
        detail::ManagedBudgetJournalAccess::validate_shared_bank_fork(candidate, source, forked);
    const auto pending_target = pending_.lower_bound({forked.thread_id, {}});
    if (by_id_.contains(forked.id) || by_thread_.contains(forked.thread_id) ||
        managed_budget_obligations_.contains(forked.thread_id) ||
        managed_budget_journals_.contains(forked.thread_id) ||
        managed_budget_branch_heads_.contains(forked.thread_id) ||
        (pending_target != pending_.end() && pending_target->first.first == forked.thread_id))
        throw std::invalid_argument("Managed-bank fork target namespace or checkpoint ID is not fresh");

    const auto fork_commitment = managed_budget_checkpoint_commitment(forked);
    ManagedBudgetBranchHead branch{source_branch.financial_storage_thread_id, execution_thread,
        forked.id, fork_commitment, forked.native_history, true};
    // All real authority records commit under this store lock. If allocation
    // fails, no target head/alias/obligation is left authoritative. The fork's
    // channel values are kept at their keys, as every save keeps them. Its
    // target thread is fresh (checked above), so no checkpoint names a value
    // stored under that thread, and a fork that fails removes them all and
    // leaves no part of itself.
    try {
        auto shell = split_blobs_locked(forked);
        by_id_.emplace(shell.id, StoredCheckpoint{shell, next_save_token_++});
        by_thread_.emplace(forked.thread_id, std::vector<Checkpoint>{std::move(shell)});
        managed_budget_branch_heads_.emplace(forked.thread_id, std::move(branch));
        managed_budget_obligations_.insert(forked.thread_id);
    } catch (...) {
        by_id_.erase(forked.id);
        by_thread_.erase(forked.thread_id);
        managed_budget_branch_heads_.erase(forked.thread_id);
        managed_budget_obligations_.erase(forked.thread_id);
        erase_thread_blobs_locked(forked.thread_id);
        throw;
    }
    // Structural fork grants no currency: the original financial generation,
    // actor/revision/frontier and source branch head are deliberately unchanged.
}
void InMemoryCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease) {
    release_managed_budget_lease(lease, CheckpointWriteFence{});
}
void InMemoryCheckpointStore::release_managed_budget_lease(
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const CheckpointWriteFence& fence) {
    fence.validate();
    if (!lease) throw std::invalid_argument("Managed-bank release requires an owned lease");
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    const auto key = detail::ManagedBudgetJournalAccess::storage_key(lease->scope());
    const auto head = managed_budget_journals_.find(key);
    if (head == managed_budget_journals_.end()) throw std::invalid_argument("Managed-bank journal is missing");
    validate_managed_budget_execution_locked(lease, head->second);
    auto candidate = head->second;
    detail::ManagedBudgetJournalAccess::release(candidate, lease);
    head->second = std::move(candidate);
    detail::ManagedBudgetJournalAccess::refresh(lease, head->second);
}

size_t InMemoryCheckpointStore::size() const {
    std::lock_guard lock(mutex_);
    return by_id_.size();
}

size_t InMemoryCheckpointStore::blob_count() const {
    std::lock_guard lock(mutex_);
    size_t count = blobs_.size();
    for (const auto& [key, values] : blob_variants_) count += values.size();
    return count;
}

std::uint64_t InMemoryCheckpointStore::blob_comparisons_for_test() const {
    std::lock_guard lock(mutex_);
    return blob_comparisons_;
}

std::uint64_t InMemoryCheckpointStore::blob_values_walked_for_test() const {
    std::lock_guard lock(mutex_);
    return blob_values_walked_;
}

void detail::InMemoryCheckpointStoreTestAccess::erase_other_values(InMemoryCheckpointStore& store) {
    std::lock_guard lock(store.mutex_);
    store.blob_variants_.clear();
}

// =========================================================================
// Pending writes (fine-grained progress log)
// =========================================================================

void InMemoryCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write) {
    std::lock_guard lock(mutex_);
    pending_[{thread_id, parent_checkpoint_id}].push_back(write);
}
void InMemoryCheckpointStore::put_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const PendingWrite& write,
    const CheckpointWriteFence& fence) {
    fence.validate();
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    if (!is_exact_in_memory_store(*this)) {
        {
            std::lock_guard lock(mutex_);
            check_and_upsert_fence_locked(fence);
        }
        this->put_writes(thread_id, parent_checkpoint_id, write);
        return;
    }
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    pending_[{thread_id, parent_checkpoint_id}].push_back(write);
}

std::vector<PendingWrite> InMemoryCheckpointStore::get_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    std::lock_guard lock(mutex_);
    auto it = pending_.find({thread_id, parent_checkpoint_id});
    if (it == pending_.end()) return {};
    return it->second;
}

void InMemoryCheckpointStore::clear_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) {
    std::lock_guard lock(mutex_);
    pending_.erase({thread_id, parent_checkpoint_id});
}
void InMemoryCheckpointStore::clear_writes(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id,
    const CheckpointWriteFence& fence) {
    fence.validate();
    invoke_before_write_hook(fence);
    std::lock_guard write_lock(write_mutex_);
    if (!is_exact_in_memory_store(*this)) {
        {
            std::lock_guard lock(mutex_);
            check_and_upsert_fence_locked(fence);
        }
        this->clear_writes(thread_id, parent_checkpoint_id);
        return;
    }
    std::lock_guard lock(mutex_);
    check_and_upsert_fence_locked(fence);
    pending_.erase({thread_id, parent_checkpoint_id});
}

size_t InMemoryCheckpointStore::pending_writes_count(
    const std::string& thread_id,
    const std::string& parent_checkpoint_id) const {
    std::lock_guard lock(mutex_);
    auto it = pending_.find({thread_id, parent_checkpoint_id});
    if (it == pending_.end()) return 0;
    return it->second.size();
}

namespace {

struct DeltaStoreEntry {
    const std::type_info*             type = nullptr;
    const detail::CheckpointDeltaOps* ops  = nullptr;
};

std::array<std::atomic<const DeltaStoreEntry*>, 8>& delta_store_registry() noexcept {
    static std::array<std::atomic<const DeltaStoreEntry*>, 8> slots{};
    return slots;
}

const detail::CheckpointDeltaOps* find_delta_ops(const CheckpointStore& store) noexcept {
    const std::type_info& target = typeid(store);
    const auto&           slots  = delta_store_registry();
    for (const auto& slot : slots) {
        const DeltaStoreEntry* entry = slot.load(std::memory_order_acquire);
        if (entry == nullptr) break;
        if (entry->type != nullptr && *entry->type == target && entry->ops != nullptr) {
            return entry->ops;
        }
    }
    return nullptr;
}

}  // namespace

namespace detail {

std::pair<CheckpointStore*, CheckpointWriteFence> CheckpointDeltaAccess::unwrap_fenced_sync(
    CheckpointStore& store, CheckpointWriteFence fence) {
    CheckpointStore* cur = &store;
    while (cur != nullptr && typeid(*cur) == typeid(FencedCheckpointStore)) {
        auto& fenced = static_cast<FencedCheckpointStore&>(*cur);
        fence        = fenced.effective_fence(fence);
        cur          = fenced.inner_.get();
    }
    return {cur, std::move(fence)};
}

std::pair<std::shared_ptr<CheckpointStore>, CheckpointWriteFence>
CheckpointDeltaAccess::unwrap_fenced_async(
    std::shared_ptr<CheckpointStore> store, CheckpointWriteFence fence) {
    while (store) {
        CheckpointStore* raw = store.get();
        if (typeid(*raw) != typeid(FencedCheckpointStore)) break;
        auto& fenced = static_cast<FencedCheckpointStore&>(*raw);
        fence        = fenced.effective_fence(fence);
        store        = fenced.inner_;
    }
    return {std::move(store), std::move(fence)};
}

CheckpointWriteStoreError::~CheckpointWriteStoreError() noexcept = default;

void CheckpointDeltaAccess::register_store_ops(
    const std::type_info& type, const CheckpointDeltaOps* ops) noexcept {
    if (ops == nullptr) return;
    auto& slots = delta_store_registry();
    for (auto& slot : slots) {
        const DeltaStoreEntry* cur = slot.load(std::memory_order_acquire);
        if (cur != nullptr) {
            if (cur->type != nullptr && *cur->type == type) return;
            continue;
        }
        auto* created = new (std::nothrow) DeltaStoreEntry{&type, ops};
        if (created == nullptr) return;
        const DeltaStoreEntry* expected = nullptr;
        if (slot.compare_exchange_strong(expected, created,
                std::memory_order_release, std::memory_order_acquire)) {
            return;
        }
        delete created;
        if (expected != nullptr && expected->type != nullptr && *expected->type == type) {
            return;
        }
    }
}

std::pair<std::optional<Checkpoint>, std::uint64_t> CheckpointDeltaAccess::load_latest_with_token(
    CheckpointStore& store, const std::string& thread_id) {
    auto [cur, ignored_fence] = unwrap_fenced_sync(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (cur != nullptr) {
        if (typeid(*cur) == typeid(InMemoryCheckpointStore)) {
            auto&           inmem = static_cast<InMemoryCheckpointStore&>(*cur);
            std::lock_guard lock(inmem.mutex_);
            const auto      it = inmem.by_thread_.find(thread_id);
            if (it == inmem.by_thread_.end() || it->second.empty()) return {std::nullopt, 0};
            const auto&         shell  = it->second.back();
            const auto          id_it  = inmem.by_id_.find(shell.id);
            const std::uint64_t token  = (id_it != inmem.by_id_.end()) ? id_it->second.save_token : 0;
            return {inmem.join_blobs_locked(shell), token};
        }
        if (const auto* ops = find_delta_ops(*cur); ops != nullptr && ops->load_latest != nullptr) {
            return ops->load_latest(*cur, thread_id);
        }
    }
    return {store.load_latest(thread_id), 0};
}

asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>>
CheckpointDeltaAccess::load_latest_with_token_async(
    std::shared_ptr<CheckpointStore> store, std::string thread_id) {
    auto [cur, ignored_fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            co_return load_latest_with_token(*raw, thread_id);
        }
        if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->load_latest_async != nullptr) {
            co_return co_await ops->load_latest_async(std::move(cur), std::move(thread_id));
        }
    }
    co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{
        co_await store->load_latest_async(thread_id), 0};
}

asio::awaitable<std::pair<std::optional<Checkpoint>, std::uint64_t>>
CheckpointDeltaAccess::load_by_id_with_token_async(
    std::shared_ptr<CheckpointStore> store, std::string checkpoint_id) {
    auto [cur, ignored_fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            auto&           inmem = static_cast<InMemoryCheckpointStore&>(*raw);
            std::lock_guard lock(inmem.mutex_);
            const auto it = inmem.by_id_.find(checkpoint_id);
            if (it == inmem.by_id_.end()) co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{std::nullopt, 0};
            co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{
                inmem.join_blobs_locked(it->second.cp), it->second.save_token};
        }
        if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->load_by_id_async != nullptr) {
            co_return co_await ops->load_by_id_async(std::move(cur), std::move(checkpoint_id));
        }
    }
    co_return std::pair<std::optional<Checkpoint>, std::uint64_t>{
        co_await store->load_by_id_async(checkpoint_id), 0};
}

asio::awaitable<std::optional<CheckpointIdentityMetadata>> CheckpointDeltaAccess::load_metadata_by_id_async(
    std::shared_ptr<CheckpointStore> store, std::string checkpoint_id) {
    auto [cur, ignored_fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            auto&           inmem = static_cast<InMemoryCheckpointStore&>(*raw);
            std::lock_guard lock(inmem.mutex_);
            const auto      it = inmem.by_id_.find(checkpoint_id);
            if (it == inmem.by_id_.end()) co_return std::nullopt;
            co_return CheckpointIdentityMetadata{
                it->second.cp.thread_id, it->second.cp.id, it->second.cp.schema_version};
        }
        if (const auto* ops = find_delta_ops(*raw);
            ops != nullptr && ops->load_metadata_by_id_async != nullptr) {
            co_return co_await ops->load_metadata_by_id_async(
                std::move(cur), std::move(checkpoint_id));
        }
    }
    const auto cp = co_await store->load_by_id_async(checkpoint_id);
    if (!cp) co_return std::nullopt;
    co_return CheckpointIdentityMetadata{cp->thread_id, cp->id, cp->schema_version};
}

std::optional<CheckpointIdentityMetadata> CheckpointDeltaAccess::peek_saved_metadata(
    const std::shared_ptr<CheckpointStore>& store,
    const std::string& checkpoint_id,
    const std::string& expected_thread_id) {
    if (!store || checkpoint_id.empty() || expected_thread_id.empty()) return std::nullopt;
    auto [cur, ignored_fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (!cur) return std::nullopt;
    CheckpointStore* raw = cur.get();
    if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
        auto&           inmem = static_cast<InMemoryCheckpointStore&>(*raw);
        std::lock_guard lock(inmem.mutex_);
        const auto      it = inmem.by_id_.find(checkpoint_id);
        if (it == inmem.by_id_.end() || it->second.cp.thread_id != expected_thread_id) {
            return std::nullopt;
        }
        return CheckpointIdentityMetadata{
            it->second.cp.thread_id, it->second.cp.id, it->second.cp.schema_version};
    }
    if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->peek_saved_metadata != nullptr) {
        return ops->peek_saved_metadata(*raw, checkpoint_id, expected_thread_id);
    }
    return std::nullopt;
}

void CheckpointDeltaAccess::note_fresh_unmanaged_thread(
    const std::shared_ptr<CheckpointStore>& store,
    const std::string& thread_id) {
    if (!store || thread_id.empty()) return;
    auto [cur, ignored_fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    (void)ignored_fence;
    if (!cur) return;
    CheckpointStore* raw = cur.get();
    if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->note_fresh_unmanaged_thread != nullptr) {
        ops->note_fresh_unmanaged_thread(*raw, thread_id);
    }
}

InMemoryCheckpointStore* CheckpointDeltaAccess::unwrap_in_memory_sync(
    CheckpointStore& store, std::optional<CheckpointWriteFence>& out_fence) {
    if (typeid(store) == typeid(InMemoryCheckpointStore)) {
        return &static_cast<InMemoryCheckpointStore&>(store);
    }
    if (typeid(store) == typeid(FencedCheckpointStore)) {
        auto [cur, fence] = unwrap_fenced_sync(store, CheckpointWriteFence{});
        if (cur != nullptr && typeid(*cur) == typeid(InMemoryCheckpointStore)) {
            if (fence.active()) out_fence.emplace(std::move(fence));
            return &static_cast<InMemoryCheckpointStore&>(*cur);
        }
    }
    return nullptr;
}

std::uint64_t CheckpointDeltaAccess::save_with_delta(
    CheckpointStore& store, const Checkpoint& cp, const CheckpointSaveDelta* delta) {
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    auto [cur, fence] = unwrap_fenced_sync(store, CheckpointWriteFence{});
    if (cur != nullptr) {
        if (typeid(*cur) == typeid(InMemoryCheckpointStore)) {
            return static_cast<InMemoryCheckpointStore&>(*cur).save_with_delta_impl(
                cp, fence.active() ? &fence : nullptr, delta);
        }
        if (const auto* ops = find_delta_ops(*cur); ops != nullptr && ops->save != nullptr) {
            return ops->save(*cur, cp, fence, delta);
        }
    }
    store.save(cp);
    return 0;
}

bool CheckpointDeltaAccess::try_save_with_delta_inline(
    CheckpointStore& store,
    const Checkpoint& cp,
    const CheckpointSaveDelta* delta,
    std::uint64_t& out_token) {
    std::optional<CheckpointWriteFence> fence;
    auto* inmem = unwrap_in_memory_sync(store, fence);
    if (!inmem) return false;
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    out_token = inmem->save_with_delta_impl(cp, fence ? &*fence : nullptr, delta);
    return true;
}

asio::awaitable<std::uint64_t> CheckpointDeltaAccess::save_with_delta_async(
    std::shared_ptr<CheckpointStore> store,
    Checkpoint cp,
    std::shared_ptr<const CheckpointSaveDelta> delta) {
    if (delta && delta->inherited_channels.empty()) delta.reset();
    auto [cur, fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            co_return static_cast<InMemoryCheckpointStore&>(*raw).save_with_delta_impl(
                cp, fence.active() ? &fence : nullptr, delta.get());
        }
        if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->save_async != nullptr) {
            co_return co_await ops->save_async(
                std::move(cur), std::move(cp), std::move(fence), std::move(delta));
        }
    }
    co_await store->save_async(cp);
    co_return 0;
}

std::uint64_t CheckpointDeltaAccess::commit_step_with_delta(
    CheckpointStore& store,
    const Checkpoint& cp,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const std::string& clear_writes_parent_id,
    const CheckpointSaveDelta* delta,
    bool barrier) {
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    auto [cur, fence] = unwrap_fenced_sync(store, CheckpointWriteFence{});
    if (cur != nullptr) {
        if (typeid(*cur) == typeid(InMemoryCheckpointStore)) {
            auto&               inmem     = static_cast<InMemoryCheckpointStore&>(*cur);
            const std::uint64_t token     = lease
                ? inmem.publish_managed_budget_with_delta_impl(lease, cp, fence, delta)
                : inmem.save_with_delta_impl(cp, fence.active() ? &fence : nullptr, delta);
            if (!clear_writes_parent_id.empty()) {
                if (fence.active()) {
                    inmem.clear_writes(cp.thread_id, clear_writes_parent_id, fence);
                } else {
                    inmem.clear_writes(cp.thread_id, clear_writes_parent_id);
                }
            }
            return token;
        }
        if (const auto* ops = find_delta_ops(*cur); ops != nullptr) {
            if (ops->commit_step != nullptr) {
                return ops->commit_step(
                    *cur, cp, lease, clear_writes_parent_id, fence, delta, barrier);
            }
            const auto fallback_save = lease ? nullptr : ops->save;
            const auto fallback_pub  = lease ? ops->publish_managed_budget : nullptr;
            if (lease ? (fallback_pub != nullptr) : (fallback_save != nullptr)) {
                const std::string   thread_id = cp.thread_id;
                const std::uint64_t token     = lease
                    ? fallback_pub(*cur, lease, cp, fence, delta)
                    : fallback_save(*cur, cp, fence, delta);
                if (!clear_writes_parent_id.empty()) {
                    if (fence.active()) {
                        cur->clear_writes(thread_id, clear_writes_parent_id, fence);
                    } else {
                        cur->clear_writes(thread_id, clear_writes_parent_id);
                    }
                }
                return token;
            }
        }
    }
    if (barrier) {
        store.commit_step(cp, lease, clear_writes_parent_id);
    } else {
        store.commit_step_interior(cp, lease, clear_writes_parent_id);
    }
    return 0;
}

bool CheckpointDeltaAccess::try_commit_step_with_delta_inline(
    CheckpointStore& store,
    const Checkpoint& cp,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const std::string& clear_writes_parent_id,
    const CheckpointSaveDelta* delta,
    std::uint64_t& out_token) {
    std::optional<CheckpointWriteFence> fence;
    auto* inmem = unwrap_in_memory_sync(store, fence);
    if (!inmem) return false;
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    static const CheckpointWriteFence kNoFence{};
    out_token = lease
        ? inmem->publish_managed_budget_with_delta_impl(lease, cp, fence ? *fence : kNoFence, delta)
        : inmem->save_with_delta_impl(cp, fence ? &*fence : nullptr, delta);
    if (!clear_writes_parent_id.empty()) {
        if (fence) {
            inmem->clear_writes(cp.thread_id, clear_writes_parent_id, *fence);
        } else {
            inmem->clear_writes(cp.thread_id, clear_writes_parent_id);
        }
    }
    return true;
}

asio::awaitable<std::uint64_t> CheckpointDeltaAccess::commit_step_with_delta_async(
    std::shared_ptr<CheckpointStore> store,
    Checkpoint cp,
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    std::string clear_writes_parent_id,
    std::shared_ptr<const CheckpointSaveDelta> delta,
    bool barrier) {
    if (delta && delta->inherited_channels.empty()) delta.reset();
    auto [cur, fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            auto&               inmem     = static_cast<InMemoryCheckpointStore&>(*raw);
            const std::uint64_t token     = lease
                ? inmem.publish_managed_budget_with_delta_impl(lease, cp, fence, delta.get())
                : inmem.save_with_delta_impl(cp, fence.active() ? &fence : nullptr, delta.get());
            if (!clear_writes_parent_id.empty()) {
                if (fence.active()) {
                    inmem.clear_writes(cp.thread_id, clear_writes_parent_id, fence);
                } else {
                    inmem.clear_writes(cp.thread_id, clear_writes_parent_id);
                }
            }
            co_return token;
        }
        if (const auto* ops = find_delta_ops(*raw); ops != nullptr) {
            if (ops->commit_step_async != nullptr) {
                co_return co_await ops->commit_step_async(
                    std::move(cur), std::move(cp), std::move(lease),
                    std::move(clear_writes_parent_id), std::move(fence), std::move(delta), barrier);
            }
            const bool have_op = lease ? (ops->publish_managed_budget_async != nullptr)
                                       : (ops->save_async != nullptr);
            if (have_op) {
                const std::string   thread_id = cp.thread_id;
                const std::uint64_t token     = lease
                    ? co_await ops->publish_managed_budget_async(
                          cur, std::move(lease), std::move(cp), fence, std::move(delta))
                    : co_await ops->save_async(
                          cur, std::move(cp), fence, std::move(delta));
                if (!clear_writes_parent_id.empty()) {
                    if (fence.active()) {
                        co_await cur->clear_writes_async(thread_id, clear_writes_parent_id, fence);
                    } else {
                        co_await cur->clear_writes_async(thread_id, clear_writes_parent_id);
                    }
                }
                co_return token;
            }
        }
    }
    if (barrier) {
        co_await store->commit_step_async(
            std::move(cp), std::move(lease), std::move(clear_writes_parent_id));
    } else {
        co_await store->commit_step_interior_async(
            std::move(cp), std::move(lease), std::move(clear_writes_parent_id));
    }
    co_return 0;
}

std::uint64_t CheckpointDeltaAccess::publish_managed_budget_with_delta(
    CheckpointStore& store,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& cp,
    const CheckpointSaveDelta* delta) {
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    auto [cur, fence] = unwrap_fenced_sync(store, CheckpointWriteFence{});
    if (cur != nullptr) {
        if (typeid(*cur) == typeid(InMemoryCheckpointStore)) {
            return static_cast<InMemoryCheckpointStore&>(*cur).publish_managed_budget_with_delta_impl(
                lease, cp, fence, delta);
        }
        if (const auto* ops = find_delta_ops(*cur); ops != nullptr && ops->publish_managed_budget != nullptr) {
            return ops->publish_managed_budget(*cur, lease, cp, fence, delta);
        }
    }
    store.publish_managed_budget_checkpoint(lease, cp);
    return 0;
}

bool CheckpointDeltaAccess::try_publish_managed_budget_with_delta_inline(
    CheckpointStore& store,
    const std::shared_ptr<OwnedManagedBudgetLease>& lease,
    const Checkpoint& cp,
    const CheckpointSaveDelta* delta,
    std::uint64_t& out_token) {
    std::optional<CheckpointWriteFence> fence;
    auto* inmem = unwrap_in_memory_sync(store, fence);
    if (!inmem) return false;
    if (delta != nullptr && delta->inherited_channels.empty()) delta = nullptr;
    static const CheckpointWriteFence kNoFence{};
    out_token = inmem->publish_managed_budget_with_delta_impl(
        lease, cp, fence ? *fence : kNoFence, delta);
    return true;
}

asio::awaitable<std::uint64_t> CheckpointDeltaAccess::publish_managed_budget_with_delta_async(
    std::shared_ptr<CheckpointStore> store,
    std::shared_ptr<OwnedManagedBudgetLease> lease,
    Checkpoint cp,
    std::shared_ptr<const CheckpointSaveDelta> delta) {
    if (delta && delta->inherited_channels.empty()) delta.reset();
    auto [cur, fence] = unwrap_fenced_async(store, CheckpointWriteFence{});
    if (cur) {
        CheckpointStore* raw = cur.get();
        if (typeid(*raw) == typeid(InMemoryCheckpointStore)) {
            co_return static_cast<InMemoryCheckpointStore&>(*raw).publish_managed_budget_with_delta_impl(
                lease, cp, fence, delta.get());
        }
        if (const auto* ops = find_delta_ops(*raw); ops != nullptr && ops->publish_managed_budget_async != nullptr) {
            co_return co_await ops->publish_managed_budget_async(
                std::move(cur), std::move(lease), std::move(cp), std::move(fence), std::move(delta));
        }
    }
    co_await store->publish_managed_budget_checkpoint_async(
        std::move(lease), std::move(cp));
    co_return 0;
}

}  // namespace detail

} // namespace neograph::graph

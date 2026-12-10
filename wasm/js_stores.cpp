// The adapters from a JavaScript stores object to the five awaitable Program store interfaces (js_stores.h).
//
// A store call is a method call on the host's object, made through functions that wasm/stores.mjs installs on the module
// (installStoreBridge). The call answers in one of three ways:
//   a value     the method returned something that is not a Promise: the awaiting coroutine goes on at once, without
//               suspending, so a Blocking...Store view over the adapter waits for nothing;
//   a failure   the method threw: a C++ exception is thrown from the awaiting call, nothing is defaulted;
//   a Promise   the coroutine waits on an Asio timer that never expires and is cancelled when the Promise settles.
//               The bridge reports the outcome through ng_store_resolve / ng_store_reject, which post a task that
//               cancels the timer. Everything the coroutine owns lives in its frame, so a coroutine that is destroyed
//               while it waits (its loop closed, its run cancelled) takes the wait with it, and an outcome that arrives
//               afterwards finds nothing and is dropped.
#include "js_stores.h"

#include "js_store_codec.h"
#include "js_v3_internal.h"
#include "js_v3_reads.h"
#include "js_v3_writes.h"

#include "command_publication_head.h"

// Step one of the state machine that every backend of the transition store runs (src/program/transition_validator.h).
#include "transition_validator.h"

#include <emscripten.h>

#include <asio/awaitable.hpp>
#include <asio/error.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/system_error.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>

#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace neograph::wasm {
namespace {

// The JavaScript half. Module.ngStore* are installed by installStoreBridge (wasm/stores.mjs). A missing bridge answers
// -3 instead of throwing: a JavaScript exception must not cross into the module.
EM_JS(int, ng_js_store_has, (int handle, const char* member, const char* method), {
  if (typeof Module.ngStoreHas !== 'function') return -3;
  return Module.ngStoreHas(handle, UTF8ToString(member), method ? UTF8ToString(method) : null);
});

// 0: the method returned a value (the reply is its JSON text); 1: it failed (the reply is {"kind", "message"}); 2: it
// returned a Promise, which reports through ng_store_resolve / ng_store_reject; -3: no bridge.
EM_JS(int, ng_js_store_call, (int handle, const char* member, const char* method, const char* args, int call), {
  if (typeof Module.ngStoreCall !== 'function') return -3;
  return Module.ngStoreCall(handle, UTF8ToString(member), UTF8ToString(method), UTF8ToString(args), call);
});

EM_JS(int, ng_js_store_meta, (int handle, const char* member), {
  if (typeof Module.ngStoreMeta !== 'function') return -3;
  return Module.ngStoreMeta(handle, UTF8ToString(member));
});

EM_JS(int, ng_js_store_call_binary, (int handle, const char* member, const char* method,
                                      const std::uint8_t* req, int req_len, int has_arg, int call), {
  if (typeof Module.ngStoreCallBinary !== 'function') return -3;
  return Module.ngStoreCallBinary(handle, UTF8ToString(member), UTF8ToString(method),
                                  req, req_len, has_arg !== 0, call);
});

EM_JS(int, ng_js_store_binary_reply_len, (), {
  const reply = Module.ngStoreBinaryReply;
  if (!(reply instanceof Uint8Array)) return -1;
  if (reply.byteLength > 0x7fffffff) {
    Module.ngStoreBinaryReply = null;
    return -2;
  }
  return reply.byteLength | 0;
});

EM_JS(void, ng_js_store_binary_reply_take, (std::uint8_t* dst, int dst_len), {
  const reply = Module.ngStoreBinaryReply;
  Module.ngStoreBinaryReply = null;
  if (reply instanceof Uint8Array && dst_len > 0) {
    HEAPU8.set(reply.subarray(0, dst_len), dst >>> 0);
  }
});

// The reply, in memory that the module allocated (ng_store_alloc) and take_reply frees.
EM_JS(char*, ng_js_store_reply, (), {
  const text = Module.ngStoreReply ?? "";
  Module.ngStoreReply = "";
  const size = lengthBytesUTF8(text) + 1;
  const pointer = _ng_store_alloc(size);
  stringToUTF8(text, pointer, size);
  return pointer;
});
EM_JS_DEPS(ng_js_store_deps, "$UTF8ToString,$lengthBytesUTF8,$stringToUTF8");

std::string take_reply() {
    char* reply = ng_js_store_reply();
    std::string text = reply ? reply : "";
    ::operator delete(reply);
    return text;
}

std::vector<std::uint8_t> take_binary_reply() {
    const int len = ng_js_store_binary_reply_len();
    if (len < 0) {
        throw std::runtime_error(len == -2 ? "JavaScript binary store reply exceeded 32-bit length"
                                           : "JavaScript binary store reply is missing");
    }
    std::vector<std::uint8_t> out(static_cast<std::size_t>(len));
    ng_js_store_binary_reply_take(out.empty() ? nullptr : out.data(), len);
    return out;
}

// How a call ended in JavaScript.
struct Outcome {
    bool                      ok = true;
    std::string               text;    // the result's JSON text, or the message of a failure
    std::string               kind;    // a failure's C++ exception class
    std::vector<std::uint8_t> binary;  // Uint8Array result of a binary call
};

// One call that returned a Promise. The awaiting coroutine owns the shared pointer; the table holds a weak one.
struct PendingCall {
    std::optional<Outcome> outcome;
    asio::steady_timer*    wait = nullptr;  // the timer that the coroutine waits on; null once it stopped waiting
    asio::any_io_executor  home;            // the executor the coroutine runs on
};

struct Bridge {
    std::unordered_map<int, std::weak_ptr<PendingCall>> calls;
    int                                                 last_call = 0;
    asio::any_io_executor                               executor;
    JsStoreStats                                        stats;
};

// Never destroyed: a coroutine that is destroyed during exit still unregisters its call.
Bridge& bridge() {
    static Bridge* instance = new Bridge;
    return *instance;
}

// The C++ exception class that a JavaScript failure names. A host's own errors name none, and are runtime errors.
[[noreturn]] void throw_failure(const std::string& kind, const std::string& message) {
    if (kind == graph::CheckpointWriteFenceError::kErrorCode) {
        graph::CheckpointWriteFenceRefusal refusal;
        try {
            const auto parsed = json::parse(message);
            if (!parsed.is_object() ||
                !parsed.contains("run_id") || !parsed["run_id"].is_string() ||
                !parsed.contains("stored_fence") || !parsed.contains("writer_fence")) {
                throw std::runtime_error("missing required fields");
            }
            refusal.owner_scope  = parsed.value("owner_scope", std::string{});
            refusal.run_id       = parsed["run_id"].get<std::string>();
            refusal.stored_fence = Codec<FenceToken>::decode(parsed["stored_fence"]).value;
            refusal.writer_fence = Codec<FenceToken>::decode(parsed["writer_fence"]).value;
        } catch (const std::exception& error) {
            throw std::runtime_error(
                "Malformed checkpoint write fence refusal from JavaScript store: " +
                std::string(error.what()));
        }
        if (refusal.run_id.empty() || refusal.stored_fence == 0 || refusal.writer_fence == 0) {
            throw std::runtime_error(
                "Malformed checkpoint write fence refusal from JavaScript store: empty run_id or zero fence");
        }
        throw graph::CheckpointWriteFenceError(std::move(refusal));
    }
    if (kind == "invalid_argument") throw std::invalid_argument(message);
    if (kind == "out_of_range") throw std::out_of_range(message);
    if (kind == "domain_error") throw std::domain_error(message);
    if (kind == "length_error") throw std::length_error(message);
    if (kind == "logic_error") throw std::logic_error(message);
    throw std::runtime_error(message);
}

[[noreturn]] void throw_failure_reply(const std::string& reply) {
    std::string kind, message = reply;
    try {
        const auto parsed = json::parse(reply);
        kind              = parsed.value("kind", "");
        message           = parsed.value("message", "");
    } catch (const std::exception&) {
        // The reply is the message itself.
    }
    throw_failure(kind, message);
}

// Makes the call and returns its result's JSON text. A value completes it without suspending.
asio::awaitable<std::string> exchange(int handle, std::string member, const char* method, std::string arguments) {
    auto& state = bridge();
    const int call = ++state.last_call;
    ++state.stats.calls;
    const int status = ng_js_store_call(handle, member.c_str(), method, arguments.c_str(), call);
    if (status == 0) {
        ++state.stats.immediate;
        co_return take_reply();
    }
    if (status == 1) {
        ++state.stats.immediate;
        throw_failure_reply(take_reply());
    }
    if (status != 2)
        throw std::runtime_error("the JavaScript store bridge is not installed (installStoreBridge): " + member + "." +
                                 method);

    // A Promise. The call is registered before this coroutine can suspend, and JavaScript settles it from a later
    // task, so the outcome always finds the entry.
    ++state.stats.pending;
    auto pending  = std::make_shared<PendingCall>();
    pending->home = co_await asio::this_coro::executor;
    state.calls.emplace(call, pending);
    struct Registration {
        int call;
        ~Registration() {
            auto& table = bridge();
            table.calls.erase(call);
        }
    } registration{call};

    asio::steady_timer wait(pending->home, asio::steady_timer::time_point::max());
    pending->wait = &wait;
    asio::error_code ec;
    co_await wait.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    pending->wait = nullptr;
    if (!pending->outcome) throw asio::system_error(ec ? ec : asio::error::operation_aborted);
    ++bridge().stats.completed;
    Outcome outcome = std::move(*pending->outcome);
    if (!outcome.ok) throw_failure(outcome.kind, outcome.text);
    co_return std::move(outcome.text);
}

asio::awaitable<std::vector<std::uint8_t>> exchange_binary(int handle, std::string member, std::string method,
                                                           std::vector<std::uint8_t> request, bool has_arg,
                                                           std::shared_ptr<const void> lease) {
    (void)lease;
    if (request.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        throw std::invalid_argument("binary store request exceeds 32-bit length");
    }
    auto&     state = bridge();
    const int call  = ++state.last_call;
    ++state.stats.calls;
    ++state.stats.binary_calls;
    const int status = ng_js_store_call_binary(handle, member.c_str(), method.c_str(), request.data(),
                                               static_cast<int>(request.size()), has_arg ? 1 : 0, call);
    if (status == 0) {
        ++state.stats.immediate;
        co_return take_binary_reply();
    }
    if (status == 1) {
        ++state.stats.immediate;
        throw_failure_reply(take_reply());
    }
    if (status != 2) {
        throw std::runtime_error("the JavaScript store bridge is not installed (installStoreBridge): " + member + "." +
                                 method);
    }

    ++state.stats.pending;
    auto pending  = std::make_shared<PendingCall>();
    pending->home = co_await asio::this_coro::executor;
    state.calls.emplace(call, pending);
    struct Registration {
        int call;
        ~Registration() { bridge().calls.erase(call); }
    } registration{call};

    asio::steady_timer wait(pending->home, asio::steady_timer::time_point::max());
    pending->wait = &wait;
    asio::error_code ec;
    co_await wait.async_wait(asio::redirect_error(asio::use_awaitable, ec));
    pending->wait = nullptr;
    if (!pending->outcome) throw asio::system_error(ec ? ec : asio::error::operation_aborted);
    ++bridge().stats.completed;
    Outcome outcome = std::move(*pending->outcome);
    if (!outcome.ok) throw_failure(outcome.kind, outcome.text);
    co_return std::move(outcome.binary);
}

// Hands the outcome of call `call` to its coroutine, from a task of the executor it runs on.
void settle(int call, Outcome outcome) {
    auto& state = bridge();
    std::shared_ptr<PendingCall> pending;
    if (const auto found = state.calls.find(call); found != state.calls.end()) pending = found->second.lock();
    if (!pending || pending->outcome) {
        ++state.stats.dropped;  // the coroutine is gone, or the call already has its outcome
        return;
    }
    pending->outcome = std::move(outcome);
    const auto target = state.executor ? state.executor : pending->home;
    asio::post(target, [weak = std::weak_ptr<PendingCall>(pending)] {
        if (const auto call = weak.lock(); call && call->wait) call->wait->cancel();
    });
}

template <class R>
R decode_reply(const std::string& member, const char* method, const std::string& text) {
    try {
        return Codec<R>::decode(json::parse(text));
    } catch (const std::exception& error) {
        throw std::runtime_error("JavaScript store method '" + member + "." + method +
                                 "' returned a malformed value: " + error.what());
    }
}

template <class R>
asio::awaitable<R> invoke(int handle, std::string member, const char* method, std::string arguments) {
    const std::string text = co_await exchange(handle, member, method, std::move(arguments));
    if constexpr (std::is_void_v<R>) {
        co_return;
    } else {
        co_return decode_reply<R>(member, method, text);
    }
}

// One member of the host's object: the methods it has, and how to call them.
class Member {
public:
    using Methods = std::set<std::string, std::less<>>;

    Member(int handle, std::string name, std::shared_ptr<const Methods> methods, std::shared_ptr<const void> lease)
        : handle_(handle), name_(std::move(name)), methods_(std::move(methods)), lease_(std::move(lease)) {}

    template <class R, class... A>
    bool has(const Op<R, A...>& op) const {
        return methods_->find(std::string_view(op.method)) != methods_->end();
    }

    /// The arguments are copied into the call here, before the coroutine exists.
    template <class R, class... A, class... Given>
    asio::awaitable<R> call(const Op<R, A...>& op, const Given&... given) const {
        return invoke<R>(handle_, name_, op.method, encode_call(op, given...));
    }

    std::string coordination_key() const { return "neograph-js-stores:" + std::to_string(handle_); }
    int         handle() const noexcept { return handle_; }
    const std::string& name() const noexcept { return name_; }
    const std::shared_ptr<const void>& lease() const noexcept { return lease_; }

private:
    int                            handle_;
    std::string                    name_;
    std::shared_ptr<const Methods> methods_;
    std::shared_ptr<const void>    lease_;  // held for the registration of the object, if the caller gave one
};

namespace tr = transition_ops;
namespace pr = program_ops;
namespace gr = grant_ops;
namespace fr = fragment_ops;
namespace mo = module_ops;
namespace ck = checkpoint_ops;

template <class T>
asio::awaitable<std::optional<T>> nullopt_awaitable() {
    co_return std::nullopt;
}

template <class T>
asio::awaitable<T> unsupported_awaitable(const char* message) {
    throw std::runtime_error(message);
    co_return T{};
}

asio::awaitable<void> noop_void_awaitable() { co_return; }

// Mirror ProgramTransitionStore's compatibility fences against the raw v2 JS Member without
// capturing `this` or re-entering JsTransitionStore -> v3_.
asio::awaitable<std::optional<program::ProgramRunPublicationHead>> fallback_v2_run_publication_head(
    Member m, std::string owner_scope, std::string run_id) {
    for (int retry = 0; retry < 3; ++retry) {
        auto run = co_await m.call(tr::load, owner_scope, run_id);
        if (!run) co_return std::nullopt;
        auto journal = co_await m.call(tr::latest, owner_scope, run_id);
        const auto after = co_await m.call(tr::load, owner_scope, run_id);
        if (!after) co_return std::nullopt;
        if (after->id() != run->id()) continue;
        if (!journal) co_return std::nullopt;
        program::detail::validate_run_publication_head(*run, *journal, owner_scope, run_id);
        co_return program::ProgramRunPublicationHead{std::move(*run), std::move(*journal)};
    }
    co_return std::nullopt;
}

asio::awaitable<std::optional<program::ProgramCommandPublicationHead>> fallback_v2_command_publication_head(
    Member m, std::string owner_scope, std::string run_id) {
    const auto run = co_await m.call(tr::load, owner_scope, run_id);
    if (!run) co_return std::nullopt;
    const auto journal = co_await m.call(tr::latest, owner_scope, run_id);
    if (!journal || run->journal_head() != journal->id) co_return std::nullopt;
    if (!m.has(tr::load_javascript_commands)) {
        throw std::runtime_error("ProgramTransitionStore does not support durable JavaScript command-history reads");
    }
    const auto commands = co_await m.call(tr::load_javascript_commands, owner_scope, run_id, std::uint64_t{0});
    const auto after = co_await m.call(tr::load, owner_scope, run_id);
    if (!after || after->id() != run->id()) co_return std::nullopt;
    program::ProgramCommandPublicationHead head{
        *run, *journal,
        commands.empty() ? std::nullopt
                         : std::optional<program::ProgramJavaScriptCommandJournalEntry>(commands.back())};
    program::detail::validate_command_publication_head(head, owner_scope, run_id);
    co_return head;
}

// ---------------------------------------------------------------------------------------------------------------
// The adapters. An operation that the interface does not require and the object lacks keeps the interface's default.

class JsTransitionStore final : public program::ProgramTransitionStore {
public:
    explicit JsTransitionStore(Member member, bool has_v2_data = true, bool enable_v3 = false,
                               bool has_v3_commit = false, bool has_v3_load_dictionary = false,
                               JsStoreAdaptOptions options = {})
        : member_(std::move(member)),
          contract_version_(enable_v3 ? kJsTransitionContractV3 : kJsTransitionContractV2),
          has_v2_data_(has_v2_data) {
        if (enable_v3) {
            Member     m          = member_;
            JsBinaryCallFn bin_fn = [handle = m.handle(), name = m.name(), lease = m.lease()](
                                        std::string_view method, std::span<const std::uint8_t> req,
                                        bool has_arg) -> asio::awaitable<std::vector<std::uint8_t>> {
                return exchange_binary(handle, name, std::string(method),
                                       std::vector<std::uint8_t>(req.begin(), req.end()), has_arg, lease);
            };
            JsV2Fallback fallback;
            fallback.load = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load)) {
                    return unsupported_awaitable<std::optional<program::ProgramRunRecord>>(
                        "stores.transitions.load is unavailable");
                }
                return m.call(tr::load, owner_scope, run_id);
            };
            fallback.latest = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::latest)) {
                    return unsupported_awaitable<std::optional<program::ProgramJournalRecord>>(
                        "stores.transitions.latest is unavailable");
                }
                return m.call(tr::latest, owner_scope, run_id);
            };
            fallback.load_run_publication_head = [m](std::string_view owner_scope, std::string_view run_id) {
                if (m.has(tr::load_run_publication_head)) {
                    return m.call(tr::load_run_publication_head, owner_scope, run_id);
                }
                if (!m.has(tr::load) || !m.has(tr::latest)) {
                    return unsupported_awaitable<std::optional<program::ProgramRunPublicationHead>>(
                        "stores.transitions.loadRunPublicationHead is unavailable");
                }
                return fallback_v2_run_publication_head(m, std::string(owner_scope), std::string(run_id));
            };
            fallback.load_events = [m](std::string_view owner_scope, std::string_view run_id,
                                       std::uint64_t after_sequence) {
                if (!m.has(tr::load_events)) {
                    return unsupported_awaitable<std::vector<program::ProgramEvent>>(
                        "stores.transitions.loadEvents is unavailable");
                }
                return m.call(tr::load_events, owner_scope, run_id, after_sequence);
            };
            fallback.load_effects = [m](std::string_view owner_scope, std::string_view run_id,
                                        std::uint64_t after_sequence) {
                if (!m.has(tr::load_effects)) {
                    return unsupported_awaitable<std::vector<program::ProgramEffectOutboxEntry>>(
                        "stores.transitions.loadEffects is unavailable");
                }
                return m.call(tr::load_effects, owner_scope, run_id, after_sequence);
            };
            fallback.load_javascript_commands = [m](std::string_view owner_scope, std::string_view run_id,
                                                    std::uint64_t after_sequence) {
                if (!m.has(tr::load_javascript_commands)) {
                    return unsupported_awaitable<std::vector<program::ProgramJavaScriptCommandJournalEntry>>(
                        "ProgramTransitionStore does not support durable JavaScript command-history reads");
                }
                return m.call(tr::load_javascript_commands, owner_scope, run_id, after_sequence);
            };
            fallback.load_command_publication_head = [m](std::string_view owner_scope, std::string_view run_id) {
                if (m.has(tr::load_command_publication_head)) {
                    return m.call(tr::load_command_publication_head, owner_scope, run_id);
                }
                if (!m.has(tr::load) || !m.has(tr::latest)) {
                    return unsupported_awaitable<std::optional<program::ProgramCommandPublicationHead>>(
                        "stores.transitions.loadCommandPublicationHead is unavailable");
                }
                return fallback_v2_command_publication_head(m, std::string(owner_scope), std::string(run_id));
            };
            fallback.load_context_publications = [m](std::string_view owner_scope, std::string_view run_id,
                                                     std::uint64_t after_sequence) {
                if (!m.has(tr::load_context_publications)) {
                    return unsupported_awaitable<std::vector<program::ProgramContextPublication>>(
                        "ProgramTransitionStore does not support durable context-publication reads");
                }
                return m.call(tr::load_context_publications, owner_scope, run_id, after_sequence);
            };
            fallback.load_hook_outbox_entries = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load_hook_outbox_entries)) {
                    return unsupported_awaitable<std::vector<HookOutboxEntry>>(
                        "ProgramTransitionStore does not support durable hook-outbox reads");
                }
                return m.call(tr::load_hook_outbox_entries, owner_scope, run_id);
            };
            fallback.verify_stored_history = [](std::string_view, std::string_view) {
                return noop_void_awaitable();
            };
            fallback.load_child_syntheses = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load_child_syntheses)) {
                    return unsupported_awaitable<std::vector<program::ProgramChildSynthesisRecord>>(
                        "ProgramTransitionStore does not support durable child synthesis reads");
                }
                return m.call(tr::load_child_syntheses, owner_scope, run_id);
            };
            fallback.load_migration_plan = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load_migration_plan)) return nullopt_awaitable<program::MigrationPlan>();
                return m.call(tr::load_migration_plan, owner_scope, run_id);
            };
            fallback.load_lineage = [m](std::string_view owner_scope, std::string_view lineage_id) {
                if (!m.has(tr::load_lineage)) return nullopt_awaitable<program::ProgramRunLineage>();
                return m.call(tr::load_lineage, owner_scope, lineage_id);
            };
            fallback.load_run_lineage = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load_run_lineage)) return nullopt_awaitable<program::ProgramRunLineage>();
                return m.call(tr::load_run_lineage, owner_scope, run_id);
            };
            fallback.load_lineage_head = [m](std::string_view owner_scope, std::string_view lineage_id,
                                             std::string_view head_id) {
                if (!m.has(tr::load_lineage_head)) return nullopt_awaitable<program::ProgramRunLineage>();
                return m.call(tr::load_lineage_head, owner_scope, lineage_id, head_id);
            };
            fallback.load_generation = [m](std::string_view owner_scope, std::string_view lineage_id,
                                           std::uint64_t generation) {
                if (!m.has(tr::load_generation)) return nullopt_awaitable<program::ProgramRunGeneration>();
                return m.call(tr::load_generation, owner_scope, lineage_id, generation);
            };
            fallback.load_generation_initial_publication = [m](std::string_view owner_scope,
                                                               std::string_view lineage_id,
                                                               std::uint64_t generation) {
                if (!m.has(tr::load_generation_initial_publication)) {
                    return unsupported_awaitable<std::optional<program::ProgramTransitionPublication>>(
                        "ProgramTransitionStore does not support generation publication-history reads");
                }
                return m.call(tr::load_generation_initial_publication, owner_scope, lineage_id, generation);
            };
            fallback.load_graph_migration_capsule = [m](std::string_view owner_scope, std::string_view source_run_id,
                                                        std::string_view source_lineage_head_id) {
                if (!m.has(tr::load_graph_migration_capsule)) {
                    return nullopt_awaitable<program::GraphMigrationCapsule>();
                }
                return m.call(tr::load_graph_migration_capsule, owner_scope, source_run_id, source_lineage_head_id);
            };
            fallback.load_execution_lease = [m](std::string_view owner_scope, std::string_view run_id) {
                if (!m.has(tr::load_execution_lease)) return nullopt_awaitable<program::ProgramExecutionLease>();
                return m.call(tr::load_execution_lease, owner_scope, run_id);
            };
            fallback.load_child_relation_head = [m](std::string_view owner_scope, std::string_view parent_run_id) {
                if (!m.has(tr::load_child_relation_head)) {
                    return unsupported_awaitable<std::optional<program::ProgramChildRelationHead>>(
                        "stores.transitions.loadChildRelationHead is unavailable");
                }
                return m.call(tr::load_child_relation_head, owner_scope, parent_run_id);
            };
            fallback.load_child_relation = [m](std::string_view owner_scope, std::string_view parent_run_id,
                                               std::string_view child_run_id) {
                if (!m.has(tr::load_child_relation)) {
                    return unsupported_awaitable<std::optional<program::ProgramChildRelation>>(
                        "stores.transitions.loadChildRelation is unavailable");
                }
                return m.call(tr::load_child_relation, owner_scope, parent_run_id, child_run_id);
            };
            fallback.load_child_relations = [m](std::string_view owner_scope, std::string_view parent_run_id,
                                                bool open_only) {
                if (!m.has(tr::load_child_relations)) {
                    return unsupported_awaitable<std::vector<program::ProgramChildRelation>>(
                        "stores.transitions.loadChildRelations is unavailable");
                }
                return m.call(tr::load_child_relations, owner_scope, parent_run_id, open_only);
            };
            auto v3_state = std::make_shared<detail::JsV3State>(
                std::move(bin_fn), std::move(fallback), has_v2_data, has_v3_commit, has_v3_load_dictionary,
                std::move(options));
            v3_ = std::make_shared<JsV3Reads>(v3_state);
            if (has_v3_commit) {
                v3_writes_ = std::make_shared<JsV3Writes>(std::move(v3_state), v3_);
            }
        }
    }

    std::string process_coordination_key() const override { return member_.coordination_key(); }

    asio::awaitable<std::optional<program::ProgramRunRecord>> load(std::string_view owner_scope,
                                                                    std::string_view run_id) const override {
        if (v3_) return v3_->load(owner_scope, run_id);
        return member_.call(tr::load, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::ProgramJournalRecord>> latest(std::string_view owner_scope,
                                                                          std::string_view run_id) const override {
        if (v3_) return v3_->latest(owner_scope, run_id);
        return member_.call(tr::latest, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::ProgramRunPublicationHead>> load_run_publication_head(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_run_publication_head(owner_scope, run_id);
        if (!member_.has(tr::load_run_publication_head))
            return ProgramTransitionStore::load_run_publication_head(owner_scope, run_id);
        return member_.call(tr::load_run_publication_head, owner_scope, run_id);
    }
    asio::awaitable<std::vector<program::ProgramEvent>> load_events(std::string_view owner_scope,
                                                                     std::string_view run_id,
                                                                     std::uint64_t after_sequence) const override {
        if (v3_) return v3_->load_events(owner_scope, run_id, after_sequence);
        return member_.call(tr::load_events, owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<program::ProgramEffectOutboxEntry>> load_effects(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        if (v3_) return v3_->load_effects(owner_scope, run_id, after_sequence);
        return member_.call(tr::load_effects, owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<program::ProgramJavaScriptCommandJournalEntry>> load_javascript_commands(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        if (v3_) return v3_->load_javascript_commands(owner_scope, run_id, after_sequence);
        if (!member_.has(tr::load_javascript_commands))
            return ProgramTransitionStore::load_javascript_commands(owner_scope, run_id, after_sequence);
        return member_.call(tr::load_javascript_commands, owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::optional<program::ProgramCommandPublicationHead>> load_command_publication_head(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_command_publication_head(owner_scope, run_id);
        if (!member_.has(tr::load_command_publication_head))
            return ProgramTransitionStore::load_command_publication_head(owner_scope, run_id);
        return member_.call(tr::load_command_publication_head, owner_scope, run_id);
    }
    asio::awaitable<std::vector<program::ProgramContextPublication>> load_context_publications(
        std::string_view owner_scope, std::string_view run_id, std::uint64_t after_sequence) const override {
        if (v3_) return v3_->load_context_publications(owner_scope, run_id, after_sequence);
        if (!member_.has(tr::load_context_publications))
            return ProgramTransitionStore::load_context_publications(owner_scope, run_id, after_sequence);
        return member_.call(tr::load_context_publications, owner_scope, run_id, after_sequence);
    }
    asio::awaitable<std::vector<HookOutboxEntry>> load_hook_outbox_entries(std::string_view owner_scope,
                                                                            std::string_view run_id) const override {
        if (v3_) return v3_->load_hook_outbox_entries(owner_scope, run_id);
        if (!member_.has(tr::load_hook_outbox_entries))
            return ProgramTransitionStore::load_hook_outbox_entries(owner_scope, run_id);
        return member_.call(tr::load_hook_outbox_entries, owner_scope, run_id);
    }
    asio::awaitable<void> verify_stored_history(std::string_view owner_scope,
                                                std::string_view run_id) const override {
        if (v3_) return v3_->verify_stored_history(owner_scope, run_id);
        return ProgramTransitionStore::verify_stored_history(owner_scope, run_id);
    }
    asio::awaitable<program::ProgramEffectiveRuntimeState> load_effective_runtime_state(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_ || !member_.has(tr::load_effective_runtime_state))
            return ProgramTransitionStore::load_effective_runtime_state(owner_scope, run_id);
        return member_.call(tr::load_effective_runtime_state, owner_scope, run_id);
    }
    asio::awaitable<std::vector<program::ProgramChildSynthesisRecord>> load_child_syntheses(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_child_syntheses(owner_scope, run_id);
        if (!member_.has(tr::load_child_syntheses))
            return ProgramTransitionStore::load_child_syntheses(owner_scope, run_id);
        return member_.call(tr::load_child_syntheses, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::MigrationPlan>> load_migration_plan(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_migration_plan(owner_scope, run_id);
        if (!member_.has(tr::load_migration_plan))
            return ProgramTransitionStore::load_migration_plan(owner_scope, run_id);
        return member_.call(tr::load_migration_plan, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::ProgramRunLineage>> load_lineage(
        std::string_view owner_scope, std::string_view lineage_id) const override {
        if (v3_) return v3_->load_lineage(owner_scope, lineage_id);
        if (!member_.has(tr::load_lineage)) return ProgramTransitionStore::load_lineage(owner_scope, lineage_id);
        return member_.call(tr::load_lineage, owner_scope, lineage_id);
    }
    asio::awaitable<std::optional<program::ProgramRunLineage>> load_run_lineage(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_run_lineage(owner_scope, run_id);
        if (!member_.has(tr::load_run_lineage)) return ProgramTransitionStore::load_run_lineage(owner_scope, run_id);
        return member_.call(tr::load_run_lineage, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::ProgramRunLineage>> load_lineage_head(
        std::string_view owner_scope, std::string_view lineage_id, std::string_view head_id) const override {
        if (v3_) return v3_->load_lineage_head(owner_scope, lineage_id, head_id);
        if (!member_.has(tr::load_lineage_head))
            return ProgramTransitionStore::load_lineage_head(owner_scope, lineage_id, head_id);
        return member_.call(tr::load_lineage_head, owner_scope, lineage_id, head_id);
    }
    asio::awaitable<std::optional<program::ProgramRunGeneration>> load_generation(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        if (v3_) return v3_->load_generation(owner_scope, lineage_id, generation);
        if (!member_.has(tr::load_generation))
            return ProgramTransitionStore::load_generation(owner_scope, lineage_id, generation);
        return member_.call(tr::load_generation, owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<program::ProgramTransitionPublication>> load_generation_initial_publication(
        std::string_view owner_scope, std::string_view lineage_id, std::uint64_t generation) const override {
        if (v3_) return v3_->load_generation_initial_publication(owner_scope, lineage_id, generation);
        if (!member_.has(tr::load_generation_initial_publication))
            return ProgramTransitionStore::load_generation_initial_publication(owner_scope, lineage_id, generation);
        return member_.call(tr::load_generation_initial_publication, owner_scope, lineage_id, generation);
    }
    asio::awaitable<std::optional<program::GraphMigrationCapsule>> load_graph_migration_capsule(
        std::string_view owner_scope, std::string_view source_run_id,
        std::string_view source_lineage_head_id) const override {
        if (v3_) return v3_->load_graph_migration_capsule(owner_scope, source_run_id, source_lineage_head_id);
        if (!member_.has(tr::load_graph_migration_capsule))
            return ProgramTransitionStore::load_graph_migration_capsule(owner_scope, source_run_id,
                                                                        source_lineage_head_id);
        return member_.call(tr::load_graph_migration_capsule, owner_scope, source_run_id, source_lineage_head_id);
    }
    asio::awaitable<std::optional<program::ProgramExecutionLease>> load_execution_lease(
        std::string_view owner_scope, std::string_view run_id) const override {
        if (v3_) return v3_->load_execution_lease(owner_scope, run_id);
        if (!member_.has(tr::load_execution_lease))
            return ProgramTransitionStore::load_execution_lease(owner_scope, run_id);
        return member_.call(tr::load_execution_lease, owner_scope, run_id);
    }
    asio::awaitable<std::optional<program::ProgramChildRelationHead>> load_child_relation_head(
        std::string_view owner_scope, std::string_view parent_run_id) const override {
        if (v3_) return v3_->load_child_relation_head(owner_scope, parent_run_id);
        return member_.call(tr::load_child_relation_head, owner_scope, parent_run_id);
    }
    asio::awaitable<std::optional<program::ProgramChildRelation>> load_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::string_view child_run_id) const override {
        if (v3_) return v3_->load_child_relation(owner_scope, parent_run_id, child_run_id);
        return member_.call(tr::load_child_relation, owner_scope, parent_run_id, child_run_id);
    }
    asio::awaitable<std::vector<program::ProgramChildRelation>> load_child_relations(
        std::string_view owner_scope, std::string_view parent_run_id, bool open_only) const override {
        if (v3_) return v3_->load_child_relations(owner_scope, parent_run_id, open_only);
        return member_.call(tr::load_child_relations, owner_scope, parent_run_id, open_only);
    }
    asio::awaitable<program::ProgramChildRelationOutcome> insert_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
        program::ProgramChildRecord child) override {
        if (v3_writes_) {
            return v3_writes_->insert_child_relation(owner_scope, parent_run_id, expected_parent_fence,
                                                     std::move(child));
        }
        if (!has_v2_data_ || !member_.has(tr::insert_child_relation))
            return readonly_write_awaitable<program::ProgramChildRelationOutcome>(member_.name(),
                                                                                   tr::insert_child_relation.method);
        return member_.call(tr::insert_child_relation, owner_scope, parent_run_id, expected_parent_fence, child);
    }
    asio::awaitable<program::ProgramChildRelationOutcome> update_child_relation(
        std::string_view owner_scope, std::string_view parent_run_id, std::uint64_t expected_parent_fence,
        std::optional<std::uint64_t> expected_row_version, program::ProgramChildRecord next) override {
        if (v3_writes_) {
            return v3_writes_->update_child_relation(owner_scope, parent_run_id, expected_parent_fence,
                                                     expected_row_version, std::move(next));
        }
        if (!has_v2_data_ || !member_.has(tr::update_child_relation))
            return readonly_write_awaitable<program::ProgramChildRelationOutcome>(member_.name(),
                                                                                   tr::update_child_relation.method);
        return member_.call(tr::update_child_relation, owner_scope, parent_run_id, expected_parent_fence,
                            expected_row_version, next);
    }
    // Every backend of the transition store begins a publication with prepare_transition: the checks that need no stored
    // state, which also write the publication's canonical text. A publication it refuses is a Conflict, and never reaches
    // JavaScript; the text it returns is what crosses. What the stored state says about the publication is the store's.
    asio::awaitable<program::ProgramTransitionPublishResult> compare_publish(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication) override {
        if (v3_writes_) {
            return v3_writes_->compare_publish(owner_scope, expected_journal_head, expected_fence,
                                               std::move(publication));
        }
        if (!has_v2_data_ || !member_.has(tr::compare_publish))
            return readonly_write_awaitable<program::ProgramTransitionPublishResult>(member_.name(),
                                                                                     tr::compare_publish.method);
        const auto text = program::detail::transition::prepare_transition(
            owner_scope, expected_journal_head, expected_fence, publication, nullptr, nullptr, nullptr, nullptr);
        if (!text) return refused();
        return member_.call(tr::compare_publish, owner_scope, expected_journal_head, expected_fence,
                            PreparedText{*text});
    }
    asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_execution(
        std::string_view owner_scope, std::string_view expected_journal_head, std::uint64_t expected_fence,
        program::ProgramTransitionPublication publication, std::optional<program::ProgramExecutionLease> expected_lease,
        std::optional<program::ProgramExecutionLease> next_lease) override {
        if (v3_writes_) {
            return v3_writes_->compare_publish_execution(owner_scope, expected_journal_head, expected_fence,
                                                         std::move(publication), std::move(expected_lease),
                                                         std::move(next_lease));
        }
        if (!has_v2_data_)
            return readonly_write_awaitable<program::ProgramTransitionPublishResult>(
                member_.name(), tr::compare_publish_execution.method);
        if (!member_.has(tr::compare_publish_execution))
            return ProgramTransitionStore::compare_publish_execution(
                owner_scope, expected_journal_head, expected_fence, std::move(publication),
                std::move(expected_lease), std::move(next_lease));
        const auto text = program::detail::transition::prepare_transition(
            owner_scope, expected_journal_head, expected_fence, publication, nullptr, nullptr,
            expected_lease ? &*expected_lease : nullptr, next_lease ? &*next_lease : nullptr);
        if (!text) return refused();
        return member_.call(tr::compare_publish_execution, owner_scope, expected_journal_head, expected_fence,
                            PreparedText{*text}, expected_lease, next_lease);
    }
    asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_takeover(
        std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
        std::uint64_t expected_fence) override {
        if (v3_writes_) {
            return v3_writes_->compare_publish_takeover(owner_scope, run_id, expected_journal_head, expected_fence);
        }
        if (!has_v2_data_ || !member_.has(tr::compare_publish_takeover))
            return readonly_write_awaitable<program::ProgramTransitionPublishResult>(
                member_.name(), tr::compare_publish_takeover.method);
        if (!program::detail::transition::valid_takeover_request(owner_scope, run_id,
                                                                 expected_journal_head, expected_fence))
            return refused();
        return member_.call(tr::compare_publish_takeover, owner_scope, run_id, expected_journal_head,
                            expected_fence);
    }
    asio::awaitable<program::ProgramTransitionPublishResult> compare_publish_takeover_execution(
        std::string_view owner_scope, std::string_view run_id, std::string_view expected_journal_head,
        std::uint64_t expected_fence, program::ProgramExecutionLease expected_lease) override {
        if (v3_writes_) {
            return v3_writes_->compare_publish_takeover_execution(owner_scope, run_id, expected_journal_head,
                                                                  expected_fence, std::move(expected_lease));
        }
        if (!has_v2_data_)
            return readonly_write_awaitable<program::ProgramTransitionPublishResult>(
                member_.name(), tr::compare_publish_takeover_execution.method);
        if (!member_.has(tr::compare_publish_takeover_execution))
            return ProgramTransitionStore::compare_publish_takeover_execution(
                owner_scope, run_id, expected_journal_head, expected_fence, std::move(expected_lease));
        if (!program::detail::transition::valid_takeover_request(owner_scope, run_id,
                                                                 expected_journal_head, expected_fence))
            return refused();
        return member_.call(tr::compare_publish_takeover_execution, owner_scope, run_id, expected_journal_head,
                            expected_fence, expected_lease);
    }
    // compare_publish_graph_safe_point carries evidence that is never serialized: the base class answers Conflict.

    [[nodiscard]] std::optional<JsV3ContextCacheStats> context_cache_stats() const {
        return v3_writes_ ? v3_writes_->context_cache_stats() : std::nullopt;
    }

private:
    template <class R>
    static asio::awaitable<R> readonly_write_awaitable(std::string member_name, const char* method) {
        throw std::logic_error("stores." + std::move(member_name) + "." + method +
                               " is unavailable on read-only v3 transition store");
        co_return R{};
    }

    static asio::awaitable<program::ProgramTransitionPublishResult> refused() {
        co_return program::ProgramTransitionPublishResult::Conflict;
    }

    Member                      member_;
    int                         contract_version_ = kJsTransitionContractV2;
    bool                        has_v2_data_      = true;
    std::shared_ptr<JsV3Reads>  v3_;
    std::shared_ptr<JsV3Writes> v3_writes_;
};

class JsProgramStore final : public program::ProgramStore {
public:
    explicit JsProgramStore(Member member) : member_(std::move(member)) {}

    asio::awaitable<void> publish_admitted(const program::ProgramBundle& bundle,
                                           const program::ProgramVersion& version) override {
        return member_.call(pr::publish_admitted, bundle, version);
    }
    asio::awaitable<std::optional<program::ProgramBundle>> get_bundle(std::string_view id) const override {
        return member_.call(pr::get_bundle, id);
    }
    asio::awaitable<std::optional<program::ProgramVersion>> get_version(std::string_view id) const override {
        return member_.call(pr::get_version, id);
    }
    // The owner-qualified overloads call the same methods with the owner first.
    asio::awaitable<std::optional<program::ProgramBundle>> get_bundle(std::string_view owner_scope,
                                                                       std::string_view id) const override {
        return member_.call(pr::get_bundle_owned, owner_scope, id);
    }
    asio::awaitable<std::optional<program::ProgramVersion>> get_version(std::string_view owner_scope,
                                                                         std::string_view id) const override {
        return member_.call(pr::get_version_owned, owner_scope, id);
    }
    asio::awaitable<std::optional<program::ProgramActivation>> get_activation(
        std::string_view owner_scope) const override {
        if (!member_.has(pr::get_activation)) return ProgramStore::get_activation(owner_scope);
        return member_.call(pr::get_activation, owner_scope);
    }
    asio::awaitable<std::optional<program::ProgramActivationBinding>> get_active_binding(
        std::string_view owner_scope) const override {
        if (!member_.has(pr::get_active_binding)) return ProgramStore::get_active_binding(owner_scope);
        return member_.call(pr::get_active_binding, owner_scope);
    }
    asio::awaitable<program::ProgramActivationResult> compare_activate(
        std::string_view owner_scope, std::uint64_t expected_generation, std::string_view version_id,
        std::string_view policy_snapshot_hash) override {
        if (!member_.has(pr::compare_activate))
            return ProgramStore::compare_activate(owner_scope, expected_generation, version_id, policy_snapshot_hash);
        return member_.call(pr::compare_activate, owner_scope, expected_generation, version_id,
                            policy_snapshot_hash);
    }
    asio::awaitable<std::vector<program::ProgramVersion>> list_versions(std::string_view owner_scope) const override {
        if (!member_.has(pr::list_versions)) return ProgramStore::list_versions(owner_scope);
        return member_.call(pr::list_versions, owner_scope);
    }
    asio::awaitable<program::ProgramRetentionReport> collect_garbage(
        std::string_view owner_scope, const std::vector<std::string>& pinned_version_ids) override {
        if (!member_.has(pr::collect_garbage)) return ProgramStore::collect_garbage(owner_scope, pinned_version_ids);
        return member_.call(pr::collect_garbage, owner_scope, pinned_version_ids);
    }

private:
    Member member_;
};

class JsGrantStore final : public program::ProgramCoreToolGrantStore {
public:
    explicit JsGrantStore(Member member) : member_(std::move(member)) {}

    asio::awaitable<program::ProgramCoreToolGrantAdmission> admit(
        const program::ProgramCoreToolGrantRecord& record) override {
        return member_.call(gr::admit, record);
    }
    asio::awaitable<std::optional<program::ProgramCoreToolGrantRecord>> load(
        const program::ProgramCoreToolGrantContext& context) const override {
        return member_.call(gr::load, context);
    }
    asio::awaitable<bool> revoke(const program::ProgramCoreToolGrantContext& context) override {
        return member_.call(gr::revoke, context);
    }

private:
    Member member_;
};

class JsFragmentStore final : public program::TaskGraphFragmentStore {
public:
    explicit JsFragmentStore(Member member) : member_(std::move(member)) {}

    asio::awaitable<program::TaskGraphPublishResult> publish(const program::TaskGraphFragmentRecord& record) override {
        return member_.call(fr::publish, record);
    }
    asio::awaitable<std::optional<program::TaskGraphFragmentRecord>> load(std::string_view fragment_id) const override {
        return member_.call(fr::load, fragment_id);
    }
    asio::awaitable<std::optional<program::TaskGraphFragmentRecord>> find_published_lineage(
        std::string_view owner_scope, std::string_view parent_run_id,
        std::string_view expansion_operation_id) const override {
        if (!member_.has(fr::find_published_lineage))
            return TaskGraphFragmentStore::find_published_lineage(owner_scope, parent_run_id, expansion_operation_id);
        return member_.call(fr::find_published_lineage, owner_scope, parent_run_id, expansion_operation_id);
    }
    asio::awaitable<std::optional<program::TaskGraphFragmentRecord>> find_published(
        std::string_view owner_scope, std::string_view parent_run_id, std::string_view expansion_operation_id,
        std::string_view proposal_hash) const override {
        if (!member_.has(fr::find_published))
            return TaskGraphFragmentStore::find_published(owner_scope, parent_run_id, expansion_operation_id,
                                                          proposal_hash);
        return member_.call(fr::find_published, owner_scope, parent_run_id, expansion_operation_id, proposal_hash);
    }
    asio::awaitable<program::TaskGraphPublishResult> compare_update(
        std::string_view fragment_id, std::uint64_t expected_revision,
        const program::TaskGraphFragmentRecord& record) override {
        return member_.call(fr::compare_update, fragment_id, expected_revision, record);
    }

private:
    Member member_;
};

class JsModuleStore final : public program::ModuleStore {
public:
    explicit JsModuleStore(Member member) : member_(std::move(member)) {}

    asio::awaitable<void> publish(const program::ProgramModule& module) override {
        return member_.call(mo::publish, module);
    }
    asio::awaitable<std::optional<program::ProgramModule>> get(std::string_view content_identity) const override {
        return member_.call(mo::get, content_identity);
    }
    asio::awaitable<std::optional<program::ProgramModule>> get(std::string_view owner_scope,
                                                                std::string_view content_identity) const override {
        return member_.call(mo::get_owned, owner_scope, content_identity);
    }
    asio::awaitable<void> set_lifecycle(std::string_view content_identity,
                                        program::ModuleLifecycle lifecycle) override {
        return member_.call(mo::set_lifecycle, content_identity, lifecycle);
    }

private:
    Member member_;
};

class JsCheckpointStore final : public graph::CheckpointStore {
public:
    JsCheckpointStore(Member member, bool supports_write_fence)
        : member_(std::move(member)), supports_write_fence_(supports_write_fence) {}

    bool supports_write_fence() const override { return supports_write_fence_; }

    void save(const graph::Checkpoint& cp) override {
        program::detail::block_on_store(save_async(cp), {}, "CheckpointStore::save");
    }
    void save(const graph::Checkpoint& cp, const graph::CheckpointWriteFence& fence) override {
        program::detail::block_on_store(save_async(cp, fence), {}, "CheckpointStore::save");
    }
    std::optional<graph::Checkpoint> load_latest(const std::string& thread_id) override {
        return program::detail::block_on_store(load_latest_async(thread_id), {}, "CheckpointStore::load_latest");
    }
    std::optional<graph::Checkpoint> load_by_id(const std::string& id) override {
        return program::detail::block_on_store(load_by_id_async(id), {}, "CheckpointStore::load_by_id");
    }
    std::vector<graph::Checkpoint> list(const std::string& thread_id, int limit) override {
        return program::detail::block_on_store(list_async(thread_id, limit), {}, "CheckpointStore::list");
    }
    void delete_thread(const std::string& thread_id) override {
        program::detail::block_on_store(delete_thread_async(thread_id), {}, "CheckpointStore::delete_thread");
    }
    void delete_thread(const std::string& thread_id, const graph::CheckpointWriteFence& fence) override {
        program::detail::block_on_store(delete_thread_async(thread_id, fence), {}, "CheckpointStore::delete_thread");
    }
    void put_writes(const std::string& thread_id, const std::string& parent_checkpoint_id,
                    const graph::PendingWrite& write) override {
        program::detail::block_on_store(put_writes_async(thread_id, parent_checkpoint_id, write), {},
                                        "CheckpointStore::put_writes");
    }
    void put_writes(const std::string& thread_id, const std::string& parent_checkpoint_id,
                    const graph::PendingWrite& write, const graph::CheckpointWriteFence& fence) override {
        program::detail::block_on_store(put_writes_async(thread_id, parent_checkpoint_id, write, fence), {},
                                        "CheckpointStore::put_writes");
    }
    std::vector<graph::PendingWrite> get_writes(const std::string& thread_id,
                                                const std::string& parent_checkpoint_id) override {
        return program::detail::block_on_store(get_writes_async(thread_id, parent_checkpoint_id), {},
                                               "CheckpointStore::get_writes");
    }
    void clear_writes(const std::string& thread_id, const std::string& parent_checkpoint_id) override {
        program::detail::block_on_store(clear_writes_async(thread_id, parent_checkpoint_id), {},
                                        "CheckpointStore::clear_writes");
    }
    void clear_writes(const std::string& thread_id, const std::string& parent_checkpoint_id,
                      const graph::CheckpointWriteFence& fence) override {
        program::detail::block_on_store(clear_writes_async(thread_id, parent_checkpoint_id, fence), {},
                                        "CheckpointStore::clear_writes");
    }
    std::uint64_t raise_fence(const std::string& owner_scope, const std::string& run_id,
                              std::uint64_t min_fence) override {
        return program::detail::block_on_store(raise_fence_async(owner_scope, run_id, min_fence), {},
                                               "CheckpointStore::raise_fence");
    }
    std::uint64_t load_fence(const std::string& owner_scope, const std::string& run_id) override {
        return program::detail::block_on_store(load_fence_async(owner_scope, run_id), {},
                                               "CheckpointStore::load_fence");
    }

    asio::awaitable<void> save_async(const graph::Checkpoint& cp) override {
        return member_.call(ck::save, cp);
    }
    asio::awaitable<void> save_async(const graph::Checkpoint& cp, graph::CheckpointWriteFence fence) override {
        fence.validate();
        if (!fence.active()) return save_async(cp);
        if (!supports_write_fence_) {
            if (fence.fence > graph::kInitialCheckpointWriteFence) {
                throw graph::CheckpointException("CheckpointStore does not support write fencing");
            }
            return save_async(cp);
        }
        return member_.call(ck::save_fenced, cp, fence);
    }
    asio::awaitable<std::optional<graph::Checkpoint>> load_latest_async(const std::string& thread_id) override {
        return member_.call(ck::load_latest, thread_id);
    }
    asio::awaitable<std::optional<graph::Checkpoint>> load_by_id_async(const std::string& id) override {
        return member_.call(ck::load_by_id, id);
    }
    asio::awaitable<std::vector<graph::Checkpoint>> list_async(const std::string& thread_id, int limit) override {
        return member_.call(ck::list, thread_id, limit);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id) override {
        return member_.call(ck::delete_thread, thread_id);
    }
    asio::awaitable<void> delete_thread_async(const std::string& thread_id,
                                              graph::CheckpointWriteFence fence) override {
        fence.validate();
        if (!fence.active()) return delete_thread_async(thread_id);
        if (!supports_write_fence_) {
            if (fence.fence > graph::kInitialCheckpointWriteFence) {
                throw graph::CheckpointException("CheckpointStore does not support write fencing");
            }
            return delete_thread_async(thread_id);
        }
        return member_.call(ck::delete_thread_fenced, thread_id, fence);
    }
    asio::awaitable<void> put_writes_async(const std::string& thread_id, const std::string& parent_checkpoint_id,
                                           const graph::PendingWrite& write) override {
        struct Impl {
            static asio::awaitable<void> run(JsCheckpointStore* self, std::string thread_id,
                                             std::string parent_checkpoint_id,
                                             graph::PendingWrite write) {
                if (!self->member_.has(ck::put_writes)) co_return;
                co_await self->member_.call(ck::put_writes, thread_id, parent_checkpoint_id, write);
            }
        };
        return Impl::run(this, thread_id, parent_checkpoint_id, write);
    }
    asio::awaitable<void> put_writes_async(const std::string& thread_id, const std::string& parent_checkpoint_id,
                                           const graph::PendingWrite& write,
                                           graph::CheckpointWriteFence fence) override {
        struct Impl {
            static asio::awaitable<void> run(JsCheckpointStore* self, std::string thread_id,
                                             std::string parent_checkpoint_id,
                                             graph::PendingWrite write,
                                             graph::CheckpointWriteFence fence) {
                fence.validate();
                if (!fence.active()) {
                    co_await self->put_writes_async(thread_id, parent_checkpoint_id, write);
                    co_return;
                }
                if (!self->supports_write_fence_) {
                    if (fence.fence > graph::kInitialCheckpointWriteFence) {
                        throw graph::CheckpointException("CheckpointStore does not support write fencing");
                    }
                    co_await self->put_writes_async(thread_id, parent_checkpoint_id, write);
                    co_return;
                }
                if (!self->member_.has(ck::put_writes_fenced)) co_return;
                co_await self->member_.call(
                    ck::put_writes_fenced, thread_id, parent_checkpoint_id, write, fence);
            }
        };
        return Impl::run(this, thread_id, parent_checkpoint_id, write, std::move(fence));
    }
    asio::awaitable<std::vector<graph::PendingWrite>> get_writes_async(
        const std::string& thread_id, const std::string& parent_checkpoint_id) override {
        struct Impl {
            static asio::awaitable<std::vector<graph::PendingWrite>> run(
                JsCheckpointStore* self, std::string thread_id,
                std::string parent_checkpoint_id) {
                if (!self->member_.has(ck::get_writes)) {
                    co_return std::vector<graph::PendingWrite>{};
                }
                co_return co_await self->member_.call(
                    ck::get_writes, thread_id, parent_checkpoint_id);
            }
        };
        return Impl::run(this, thread_id, parent_checkpoint_id);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id) override {
        struct Impl {
            static asio::awaitable<void> run(JsCheckpointStore* self, std::string thread_id,
                                             std::string parent_checkpoint_id) {
                if (!self->member_.has(ck::clear_writes)) co_return;
                co_await self->member_.call(ck::clear_writes, thread_id, parent_checkpoint_id);
            }
        };
        return Impl::run(this, thread_id, parent_checkpoint_id);
    }
    asio::awaitable<void> clear_writes_async(const std::string& thread_id,
                                             const std::string& parent_checkpoint_id,
                                             graph::CheckpointWriteFence fence) override {
        struct Impl {
            static asio::awaitable<void> run(JsCheckpointStore* self, std::string thread_id,
                                             std::string parent_checkpoint_id,
                                             graph::CheckpointWriteFence fence) {
                fence.validate();
                if (!fence.active()) {
                    co_await self->clear_writes_async(thread_id, parent_checkpoint_id);
                    co_return;
                }
                if (!self->supports_write_fence_) {
                    if (fence.fence > graph::kInitialCheckpointWriteFence) {
                        throw graph::CheckpointException("CheckpointStore does not support write fencing");
                    }
                    co_await self->clear_writes_async(thread_id, parent_checkpoint_id);
                    co_return;
                }
                if (!self->member_.has(ck::clear_writes_fenced)) co_return;
                co_await self->member_.call(
                    ck::clear_writes_fenced, thread_id, parent_checkpoint_id, fence);
            }
        };
        return Impl::run(this, thread_id, parent_checkpoint_id, std::move(fence));
    }
    asio::awaitable<std::uint64_t> raise_fence_async(std::string owner_scope, std::string run_id,
                                                     std::uint64_t min_fence) override {
        if (run_id.empty() || min_fence == 0) {
            throw std::invalid_argument(
                "CheckpointStore::raise_fence requires a non-empty run_id and positive min_fence");
        }
        if (!supports_write_fence_)
            throw std::logic_error("CheckpointStore::raise_fence is not supported by this backend");
        const auto token = co_await member_.call(ck::raise_fence, owner_scope, run_id, FenceToken{min_fence});
        co_return token.value;
    }
    asio::awaitable<std::uint64_t> load_fence_async(std::string owner_scope, std::string run_id) override {
        if (!supports_write_fence_ || !member_.has(ck::load_fence)) co_return 0;
        const auto token = co_await member_.call(ck::load_fence, owner_scope, run_id);
        co_return token.value;
    }

    bool requires_managed_budget(const std::string&) override { return false; }
    asio::awaitable<bool> requires_managed_budget_async(std::string) override { co_return false; }

    asio::awaitable<std::shared_ptr<graph::OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        graph::ManagedBudgetLeaseScope, std::string, std::string) override {
        co_return unsupported_managed_budget_journal<std::shared_ptr<graph::OwnedManagedBudgetLease>>();
    }
    asio::awaitable<std::shared_ptr<graph::OwnedManagedBudgetLease>> acquire_managed_budget_lease_async(
        graph::ManagedBudgetLeaseScope, std::string, std::string, graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<std::shared_ptr<graph::OwnedManagedBudgetLease>>();
    }
    asio::awaitable<graph::ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, std::string, std::uint64_t, std::string) override {
        co_return unsupported_managed_budget_journal<graph::ManagedBudgetEffectReceipt>();
    }
    asio::awaitable<graph::ManagedBudgetEffectReceipt> begin_managed_budget_effect_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, std::string, std::uint64_t, std::string,
        graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<graph::ManagedBudgetEffectReceipt>();
    }
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, graph::ManagedBudgetEffectReceipt,
        sp::runtime::Result, UsageAccumulator::AuthoritySnapshot) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> settle_managed_budget_effect_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, graph::ManagedBudgetEffectReceipt,
        sp::runtime::Result, UsageAccumulator::AuthoritySnapshot,
        graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, graph::Checkpoint) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> publish_managed_budget_checkpoint_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, graph::Checkpoint,
        graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> release_managed_budget_lease_async(
        std::shared_ptr<graph::OwnedManagedBudgetLease>, graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> publish_managed_budget_fork_async(graph::Checkpoint, graph::Checkpoint) override {
        co_return unsupported_managed_budget_journal<void>();
    }
    asio::awaitable<void> publish_managed_budget_fork_async(
        graph::Checkpoint, graph::Checkpoint, graph::CheckpointWriteFence) override {
        co_return unsupported_managed_budget_journal<void>();
    }

private:
    template <typename T>
    [[noreturn]] static T unsupported_managed_budget_journal() {
        throw std::logic_error("Checkpoint backend does not support owned managed-bank journals");
    }

    Member member_;
    bool   supports_write_fence_ = false;
};

// The member `name` of the host's object, or nothing when the object has none.
void inspect_methods(int handle, const char* name, std::span<const OpInfo> rows, bool enforce_required,
                     Member::Methods& methods) {
    for (const auto& row : rows) {
        const int has = ng_js_store_has(handle, name, row.method);
        if (has == 1) throw std::invalid_argument(std::string("stores.") + name + "." + row.method + " is not a function");
        if (has == 2) {
            methods.emplace(row.method);
        } else if (enforce_required && row.required) {
            throw std::invalid_argument(std::string("stores.") + name + "." + row.method + " is required");
        }
    }
}

std::optional<Member> member_of(int handle, const char* name, std::span<const OpInfo> rows,
                                const std::shared_ptr<const void>& lease) {
    const int present = ng_js_store_has(handle, name, nullptr);
    if (present == -3)
        throw std::invalid_argument("the JavaScript store bridge is not installed (installStoreBridge)");
    if (present == -2) throw std::invalid_argument("no stores are registered under handle " + std::to_string(handle));
    if (present == 0) return std::nullopt;
    if (present < 0) throw std::invalid_argument(std::string("stores.") + name + " is not an object");
    auto methods = std::make_shared<Member::Methods>();
    inspect_methods(handle, name, rows, true, *methods);
    return Member(handle, name, std::move(methods), lease);
}

struct TransitionContractMeta {
    bool present          = false;
    int  contract_version = kJsTransitionContractV2;
    bool has_v2_data      = true;
};

TransitionContractMeta read_transition_contract_meta(int handle) {
    const int status = ng_js_store_meta(handle, "transitions");
    if (status == -3)
        throw std::invalid_argument("the JavaScript store bridge is not installed (installStoreBridge)");
    if (status == -2) throw std::invalid_argument("no stores are registered under handle " + std::to_string(handle));
    if (status == 0) return TransitionContractMeta{};
    if (status < 0) throw std::invalid_argument("stores.transitions is not an object");
    const auto parsed = json::parse(take_reply());
    if (parsed.value("invalidContractVersion", false)) {
        throw std::invalid_argument("stores.transitions.contractVersion must be integer 2 or 3");
    }
    if (parsed.value("invalidHasLegacyData", false)) {
        throw std::invalid_argument("stores.transitions.hasLegacyData must be a boolean");
    }
    const int ver = parsed.value("contractVersion", kJsTransitionContractV2);
    if (ver != kJsTransitionContractV2 && ver != kJsTransitionContractV3) {
        throw std::invalid_argument("unsupported stores.transitions.contractVersion: " + std::to_string(ver));
    }
    TransitionContractMeta meta;
    meta.present          = true;
    meta.contract_version = ver;
    meta.has_v2_data      = parsed.value("hasLegacyData", true);
    return meta;
}

program::ProgramSynthesisSemanticDecision decode_semantic_decision(const json& value) {
    if (!value.is_object()) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            "JavaScript synthesis validator must return an object {validatorIdentity, contractIdentity, accepted, evidence?}");
    }
    for (const auto& [key, _] : value.items()) {
        if (key != "validatorIdentity" && key != "contractIdentity" && key != "accepted" && key != "evidence") {
            throw program::ProgramChildSynthesisError(
                "P_CHILD_SYNTHESIS_SEMANTICS",
                "JavaScript synthesis validator returned unknown field: " + key);
        }
    }
    if (!value.contains("validatorIdentity") || !value.at("validatorIdentity").is_string() ||
        value.at("validatorIdentity").get<std::string>().empty()) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            "JavaScript synthesis validator decision.validatorIdentity must be a non-empty string");
    }
    if (!value.contains("contractIdentity") || !value.at("contractIdentity").is_string() ||
        value.at("contractIdentity").get<std::string>().empty()) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            "JavaScript synthesis validator decision.contractIdentity must be a non-empty string");
    }
    if (!value.contains("accepted") || !value.at("accepted").is_boolean()) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            "JavaScript synthesis validator decision.accepted must be a boolean");
    }
    json evidence = json::object();
    if (value.contains("evidence")) {
        if (!value.at("evidence").is_object()) {
            throw program::ProgramChildSynthesisError(
                "P_CHILD_SYNTHESIS_SEMANTICS",
                "JavaScript synthesis validator decision.evidence must be an object");
        }
        evidence = value.at("evidence");
    }
    return program::ProgramSynthesisSemanticDecision{
        value.at("validatorIdentity").get<std::string>(),
        value.at("contractIdentity").get<std::string>(),
        value.at("accepted").get<bool>(),
        std::move(evidence)};
}

asio::awaitable<program::ProgramSynthesisSemanticDecision> invoke_js_synthesis_validator(
    int handle, std::shared_ptr<const void> lease, std::string arguments) {
    const auto keep_alive = std::move(lease);
    (void)keep_alive;
    std::string text;
    try {
        text = co_await exchange(handle, "synthesis", "validate", std::move(arguments));
    } catch (const std::exception& error) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            std::string("JavaScript synthesis validator failed: ") + error.what());
    }
    json parsed;
    try {
        parsed = program::detail::parse_json_strict(text);
    } catch (const std::exception& error) {
        throw program::ProgramChildSynthesisError(
            "P_CHILD_SYNTHESIS_SEMANTICS",
            std::string("JavaScript synthesis validator returned invalid JSON: ") + error.what());
    }
    co_return decode_semantic_decision(parsed);
}

}  // namespace

JsStoreSet adapt_js_stores(int handle, std::shared_ptr<const void> lease) {
    return adapt_js_stores(handle, JsStoreAdaptOptions{}, std::move(lease));
}

JsStoreSet adapt_js_stores(int handle, JsStoreAdaptOptions options, std::shared_ptr<const void> lease) {
    if (options.transition_contract_version != kJsTransitionContractV2 &&
        options.transition_contract_version != kJsTransitionContractV3) {
        throw std::invalid_argument("unsupported requested transition contract version: " +
                                    std::to_string(options.transition_contract_version));
    }
    if (options.require_v3_contract && options.transition_contract_version != kJsTransitionContractV3) {
        throw std::invalid_argument("require_v3_contract cannot be combined with transition contract version 2");
    }

    JsStoreSet set;
    const auto meta = read_transition_contract_meta(handle);
    if (meta.present) {
        if (meta.contract_version != options.transition_contract_version) {
            throw std::invalid_argument("stores.transitions declares contractVersion " +
                                        std::to_string(meta.contract_version) + " but contract version " +
                                        std::to_string(options.transition_contract_version) + " was requested");
        }
        if (options.transition_contract_version == kJsTransitionContractV2) {
            if (auto member = member_of(handle, "transitions", transition_ops::all, lease)) {
                set.transitions = std::make_shared<JsTransitionStore>(std::move(*member), true, false);
            }
        } else {
            auto methods = std::make_shared<Member::Methods>();
            inspect_methods(handle, "transitions", transition_v3_ops::all, true, *methods);
            const bool has_v3_commit          = methods->find("commitBatch") != methods->end();
            const bool has_v3_load_dictionary = methods->find("loadDictionary") != methods->end();
            if (meta.has_v2_data) {
                inspect_methods(handle, "transitions",
                                has_v3_commit ? std::span<const OpInfo>(transition_ops::read_all)
                                              : std::span<const OpInfo>(transition_ops::all),
                                true, *methods);
            }
            Member v3_member(handle, "transitions", std::move(methods), lease);
            set.transitions = std::make_shared<JsTransitionStore>(
                std::move(v3_member), meta.has_v2_data, true, has_v3_commit, has_v3_load_dictionary,
                std::move(options));
        }
    }
    if (auto member = member_of(handle, "programs", program_ops::all, lease))
        set.programs = std::make_shared<JsProgramStore>(std::move(*member));
    if (auto member = member_of(handle, "grants", grant_ops::all, lease))
        set.grants = std::make_shared<JsGrantStore>(std::move(*member));
    if (auto member = member_of(handle, "fragments", fragment_ops::all, lease))
        set.fragments = std::make_shared<JsFragmentStore>(std::move(*member));
    if (auto member = member_of(handle, "modules", module_ops::all, lease))
        set.modules = std::make_shared<JsModuleStore>(std::move(*member));
    if (auto member = member_of(handle, "checkpoints", checkpoint_ops::all, lease)) {
        const bool supports_write_fence =
            ng_js_store_has(handle, "checkpoints", "supportsWriteFence") == 3 &&
            member->has(ck::raise_fence);
        set.checkpoints = std::make_shared<JsCheckpointStore>(std::move(*member), supports_write_fence);
    }
    return set;
}

program::ProgramSynthesisAsyncSemanticValidator adapt_js_synthesis_validator(
    int handle, std::shared_ptr<const void> lease) {
    const int has = ng_js_store_has(handle, "synthesis", "validate");
    if (has == -3)
        throw std::invalid_argument("the JavaScript store bridge is not installed (installStoreBridge)");
    if (has == -2)
        throw std::invalid_argument("no synthesis validator is registered under handle " + std::to_string(handle));
    if (has != 2)
        throw std::invalid_argument("synthesis validator must be a function");
    return [handle, lease = std::move(lease)](
               const program::ProgramSynthesisProposal&    proposal,
               const program::ProgramBundle&               bundle,
               const program::ProgramSynthesisReservation& reservation)
               -> asio::awaitable<program::ProgramSynthesisSemanticDecision> {
        std::string arguments =
            json::array({program::detail::parse_json_strict(proposal.serialize_canonical()),
                         program::detail::parse_json_strict(bundle.serialize_canonical()),
                         program::detail::parse_json_strict(reservation.serialize_canonical())})
                .dump();
        return invoke_js_synthesis_validator(handle, lease, std::move(arguments));
    };
}

void set_js_store_executor(asio::any_io_executor executor) { bridge().executor = std::move(executor); }

JsStoreStats js_store_stats() {
    auto stats    = bridge().stats;
    stats.waiting = bridge().calls.size();
    return stats;
}

std::optional<JsV3ContextCacheStats> v3_context_cache_stats(const program::ProgramTransitionStore& store) {
    if (const auto* js = dynamic_cast<const JsTransitionStore*>(&store)) {
        return js->context_cache_stats();
    }
    return std::nullopt;
}

}  // namespace neograph::wasm

// The bridge calls these from a later task of the host's event loop, with the outcome of a Promise.
extern "C" {

EMSCRIPTEN_KEEPALIVE void* ng_store_alloc(int size) { return ::operator new(static_cast<std::size_t>(size)); }
EMSCRIPTEN_KEEPALIVE void ng_store_free(void* pointer) { ::operator delete(pointer); }

// `text` is the JSON text of the method's result.
EMSCRIPTEN_KEEPALIVE void ng_store_resolve(int call, const char* text) {
    try {
        neograph::wasm::settle(call, neograph::wasm::Outcome{true, text ? text : "null", {}, {}});
    } catch (...) {
    }
}

// `data` is the raw Uint8Array bytes returned by a settled binary store Promise.
EMSCRIPTEN_KEEPALIVE void ng_store_resolve_binary(int call, const std::uint8_t* data, int size) {
    try {
        if (size < 0) {
            neograph::wasm::settle(call,
                                   neograph::wasm::Outcome{false, "negative binary store reply length",
                                                           "invalid_argument", {}});
            return;
        }
        std::vector<std::uint8_t> bytes;
        if (size > 0 && data) bytes.assign(data, data + size);
        neograph::wasm::settle(call, neograph::wasm::Outcome{true, {}, {}, std::move(bytes)});
    } catch (...) {
    }
}

// `kind` names the C++ exception class that the failure becomes (empty: std::runtime_error).
EMSCRIPTEN_KEEPALIVE void ng_store_reject(int call, const char* message, const char* kind) {
    try {
        neograph::wasm::settle(call, neograph::wasm::Outcome{false, message ? message : "", kind ? kind : "", {}});
    } catch (...) {
    }
}

}  // extern "C"

// Real live Gemini (gemini-2.5-flash-lite) 10,000-agent E2E scaling benchmark.
//
// Exercises the full C++ production stack on real live Google Generate API traffic:
//   ProgramRuntime + QuickJS 32 heterogeneous subagent topologies
//   -> ng.callCore("main", ...) -> Core GraphEngine + LLMCallNode
//   -> Broker-mediated async retry/429-backoff -> neograph::llm::SchemaProvider (HTTP/2)
//   -> SQLite v3 durable persistence (transitions, core checkpoints, program catalog)
//   -> Optional live dynamic self-reprogramming (ng.checkpoint + compile + admit + replace_async)
//
// Safety gates (mandatory):
//   - Refuses to run unless NEOGRAPH_E2E_LIVE=1 and GEMINI_API_KEY is non-empty.
//   - Hard USD cost cap (--max-cost-usd, default $0.50) enforced in-broker from usage metadata.
//   - Never prints, logs, or writes API keys (scrubs secret from any diagnostic output).
//
// Exit codes: 0 all checks passed, 1 run/verification failure, 2 invalid args/env guard.

#include <core/native_archive.h>
#include <neograph/graph/checkpoint.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/node.h>
#include <neograph/graph/provider_call_broker.h>
#include <neograph/llm/schema_provider.h>
#include <neograph/neograph.h>
#include <neograph/program/program.h>
#include <neograph/program/replacement.h>
#include <neograph/program/store.h>
#include <neograph/program/transition_store.h>

#ifdef NEOGRAPH_LIVE_SQLITE
#include <neograph/graph/sqlite_checkpoint.h>
#include <neograph/program/sqlite_store.h>
#include <neograph/program/sqlite_transition_store.h>
#include <sqlite3.h>
#endif

#include <asio/any_io_executor.hpp>
#include <asio/async_result.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/thread_pool.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif
#if defined(__unix__)
#include <unistd.h>
#endif

namespace {

using neograph::ChatMessage;
using neograph::Provider;
using neograph::ProviderBudgetClaim;
using neograph::ProviderControls;
using neograph::ProviderDispatchBudget;
using neograph::ProviderFailure;
using neograph::ProviderOutcomeError;
using neograph::ProviderRequest;
using neograph::json;
using namespace neograph::graph;
using namespace neograph::llm;
using namespace neograph::program;
using Clock = std::chrono::steady_clock;

constexpr const char* kOwner         = "live-gemini-10k";
constexpr const char* kCompilerBuild = "live-gemini-10k/v1";
constexpr std::chrono::milliseconds kCoreStoreBusyTimeout{5000};

// gemini-2.5-flash-lite pricing (nano-USD per 1M tokens -> micro-USD / 1M == 1000 nano-USD per 1M?
// Careful: $0.10 / 1M tokens == 100,000 micro-USD / 1M == 0.1 micro-USD per token == 100 nano-USD per token.
// Store exact integer nano-USD totals: 1 token input uncached = 100 nano-USD, cached = 10 nano-USD, output = 400 nano-USD.)
constexpr std::uint64_t kDefaultInputNanoUsdPerTok      = 100ULL;
constexpr std::uint64_t kDefaultCacheReadNanoUsdPerTok  = 10ULL;
constexpr std::uint64_t kDefaultOutputNanoUsdPerTok     = 400ULL;

struct Options {
    std::size_t   runs              = 10'000;
    std::size_t   in_flight         = 64;
    std::uint32_t distinct_programs = 32;
    std::uint32_t threads           = 4;
    std::uint32_t reprogram_pct     = 1;
    std::string   store             = "sqlite";  // sqlite | memory
    std::string   data_dir;
    std::string   custody_dir;
    bool          cleanup           = true;
    std::string   model             = "gemini-2.5-flash-lite";
    double        max_cost_usd      = 0.50;
    std::uint32_t max_retries       = 8;
    std::size_t   progress_every    = 500;
    std::string   report_json;
};

[[noreturn]] void refuse(const std::string& message) {
    throw std::invalid_argument(message);
}

std::uint64_t parse_u64(const std::string& flag, const std::string& value) {
    if (value.empty()) refuse("option " + flag + " needs a non-negative integer");
    std::uint64_t out = 0;
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), out);
    if (ec != std::errc{} || end != value.data() + value.size())
        refuse("option " + flag + " needs a non-negative integer, got '" + value + "'");
    return out;
}

std::uint32_t parse_u32(const std::string& flag, const std::string& value) {
    const auto v = parse_u64(flag, value);
    if (v > std::numeric_limits<std::uint32_t>::max())
        refuse("option " + flag + " exceeds 32-bit range");
    return static_cast<std::uint32_t>(v);
}

double parse_double(const std::string& flag, const std::string& value) {
    if (value.empty()) refuse("option " + flag + " needs a number");
    char* end = nullptr;
    const double out = std::strtod(value.c_str(), &end);
    if (end != value.c_str() + value.size() || !std::isfinite(out) || out < 0.0)
        refuse("option " + flag + " needs a finite non-negative number, got '" + value + "'");
    return out;
}

void print_usage(std::ostream& out) {
    out << "usage: bench_live_gemini_10k [options]\n"
           "  --runs N               total subagent runs >= 1 (default 10000)\n"
           "  --in-flight K          max concurrent fibers >= 1 (default 64)\n"
           "  --distinct-programs M  distinct QuickJS agent topologies >= 1 (default 32)\n"
           "  --threads T            scheduler & transport threads >= 1 (default 4)\n"
           "  --reprogram-pct P      percentage (0..100) dynamically compiled + replaced (default 1)\n"
           "  --store S              sqlite|memory (default sqlite)\n"
           "  --data-dir DIR         SQLite directory (default unique temp dir)\n"
           "  --custody-dir DIR      strict 0700 custody dir (default /dev/shm)\n"
           "  --cleanup 0|1          delete temporary SQLite data dir on exit (default 1)\n"
           "  --model NAME           Gemini model id (default gemini-2.5-flash-lite)\n"
           "  --max-cost-usd X       hard USD cap before dispatching more calls (default 0.50)\n"
           "  --max-retries R        broker retries per LLM call on 429/transient errors (default 8)\n"
           "  --progress-every N     stderr progress log cadence in completed runs (default 500, 0=off)\n"
           "  --report-json PATH     optional output JSON report path\n";
}

Options parse_options(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--help" || flag == "-h") {
            print_usage(std::cout);
            std::exit(0);
        }
        if (++i >= argc) refuse("option requires a value: " + flag);
        const std::string val = argv[i];
        if (flag == "--runs") o.runs = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--in-flight") o.in_flight = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--distinct-programs") o.distinct_programs = parse_u32(flag, val);
        else if (flag == "--threads") o.threads = parse_u32(flag, val);
        else if (flag == "--reprogram-pct") o.reprogram_pct = parse_u32(flag, val);
        else if (flag == "--store") o.store = val;
        else if (flag == "--data-dir") o.data_dir = val;
        else if (flag == "--custody-dir") o.custody_dir = val;
        else if (flag == "--cleanup") o.cleanup = parse_u64(flag, val) != 0;
        else if (flag == "--model") o.model = val;
        else if (flag == "--max-cost-usd") o.max_cost_usd = parse_double(flag, val);
        else if (flag == "--max-retries") o.max_retries = parse_u32(flag, val);
        else if (flag == "--progress-every") o.progress_every = static_cast<std::size_t>(parse_u64(flag, val));
        else if (flag == "--report-json") o.report_json = val;
        else refuse("unknown option: " + flag);
    }

    if (o.runs == 0) refuse("--runs must be >= 1");
    if (o.in_flight == 0) refuse("--in-flight must be >= 1");
    if (o.distinct_programs == 0) refuse("--distinct-programs must be >= 1");
    if (o.threads == 0) refuse("--threads must be >= 1");
    if (o.reprogram_pct > 100) refuse("--reprogram-pct must be 0..100");
    if (o.store != "sqlite" && o.store != "memory") refuse("--store must be sqlite or memory");
    if (o.model.empty()) refuse("--model must be non-empty");
    if (o.max_cost_usd <= 0.0) refuse("--max-cost-usd must be > 0");
#ifndef NEOGRAPH_LIVE_SQLITE
    if (o.store == "sqlite") refuse("this binary was built without SQLite support");
#endif
    return o;
}

std::string scrub_secret(std::string text, std::string_view secret) {
    if (secret.size() < 6) return text;
    std::size_t pos = 0;
    while ((pos = text.find(secret, pos)) != std::string::npos) {
        text.replace(pos, secret.size(), "<redacted>");
        pos += 10;
    }
    return text;
}

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

struct MemoryStats {
    std::uint64_t rss_kb         = 0;
    std::uint64_t peak_rss_kb    = 0;
    std::uint64_t heap_in_use_kb = 0;
};

MemoryStats read_memory_stats() {
    MemoryStats s;
#if defined(__linux__)
    std::ifstream in("/proc/self/status");
    std::string   key;
    while (in >> key) {
        if (key == "VmRSS:") in >> s.rss_kb;
        else if (key == "VmHWM:") in >> s.peak_rss_kb;
        in.ignore(4096, '\n');
    }
#endif
#if defined(__GLIBC__)
    const auto mi  = ::mallinfo2();
    s.heap_in_use_kb = static_cast<std::uint64_t>(mi.uordblks + mi.hblkhd) / 1024ULL;
#endif
    return s;
}

void trim_allocator() {
#if defined(__GLIBC__)
    ::malloc_trim(0);
#endif
}

double percentile_ms(std::vector<double> samples, double p) {
    if (samples.empty()) return 0.0;
    std::sort(samples.begin(), samples.end());
    const double idx  = p * static_cast<double>(samples.size() - 1);
    const auto   lo   = static_cast<std::size_t>(std::floor(idx));
    const auto   hi   = static_cast<std::size_t>(std::ceil(idx));
    const double frac = idx - static_cast<double>(lo);
    return samples[lo] * (1.0 - frac) + samples[hi] * frac;
}

std::string digest_char(char c) {
    return "sha256:" + std::string(64, c);
}

// Deterministic varied classification prompt & expected label across 3 domains.
struct TicketCase {
    std::string expected;
    std::string prompt;
};

TicketCase make_ticket(std::size_t idx) {
    static constexpr std::array<const char*, 4> kDbTemplates{
        "Incident #%zu: database connection pool exhausted on shard-%zu, PostgreSQL deadlocks spiking. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: SQLite WAL checkpoint stalled and primary DB replica replication lag exceeded 12s on partition %zu. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: postgres query planner regression causing full table scan on orders_%zu index. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: Redis cache miss storm overloading relational database write lock on tenant %zu. Reply one lowercase word only: db, net, or ui."
    };
    static constexpr std::array<const char*, 4> kNetTemplates{
        "Incident #%zu: BGP route flap and 18%% packet loss on edge router %zu over TLS trunk. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: DNS resolver timeout and HTTP/2 SYN retransmission storm from gateway-%zu subnet. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: WireGuard tunnel MTU fragmentation dropping TCP keepalive packets on node %zu. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: ingress load balancer 502 bad gateway caused by upstream socket exhaustion on zone %zu. Reply one lowercase word only: db, net, or ui."
    };
    static constexpr std::array<const char*, 4> kUiTemplates{
        "Incident #%zu: React checkout modal button unresponsive and CSS flexbox overflow on view %zu. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: DOM hydration mismatch and infinite scroll flickering inside dashboard sidebar %zu. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: tooltip z-index clipping hides dropdown menu items on mobile viewport %zu. Reply one lowercase word only: db, net, or ui.",
        "Incident #%zu: form validation spinner stays frozen after client-side validation error on tab %zu. Reply one lowercase word only: db, net, or ui."
    };

    const std::size_t cls = idx % 3u;
    const std::size_t tpl = (idx / 3u) % 4u;
    const std::size_t arg = (idx * 7u + 3u) % 97u;
    char buf[320];
    if (cls == 0) {
        std::snprintf(buf, sizeof(buf), kDbTemplates[tpl], idx, arg);
        return {"db", std::string(buf)};
    }
    if (cls == 1) {
        std::snprintf(buf, sizeof(buf), kNetTemplates[tpl], idx, arg);
        return {"net", std::string(buf)};
    }
    std::snprintf(buf, sizeof(buf), kUiTemplates[tpl], idx, arg);
    return {"ui", std::string(buf)};
}

// ---------------------------------------------------------------------------------------------------------------------
// Live Broker with Cost Guard + Async Shared Cooldown & 429 Exponential Backoff
// ---------------------------------------------------------------------------------------------------------------------

struct LiveTelemetry {
    std::atomic<std::uint64_t> http_attempts{0};
    std::atomic<std::uint64_t> ok_calls{0};
    std::atomic<std::uint64_t> failed_calls{0};
    std::atomic<std::uint64_t> retries_429{0};
    std::atomic<std::uint64_t> retries_transient{0};
    std::atomic<std::uint64_t> cost_cap_refusals{0};
    std::atomic<std::uint64_t> input_uncached_tokens{0};
    std::atomic<std::uint64_t> cache_read_tokens{0};
    std::atomic<std::uint64_t> input_total_tokens{0};
    std::atomic<std::uint64_t> output_total_tokens{0};
    std::atomic<std::uint64_t> reasoning_tokens{0};
    std::atomic<std::uint64_t> nano_usd_total{0};
    std::atomic<bool>          cost_cap_hit{false};
    std::atomic<std::int64_t>  cooldown_until_ns{0};

    std::uint64_t              max_nano_usd = 0;
    std::uint32_t              max_retries  = 8;
    std::string                secret_to_scrub;
    bool                       exact_model_pricing = true;

    std::mutex               mu;
    std::vector<double>      call_latencies_ms;
    std::vector<std::string> error_samples;

    void record_latency(double ms) {
        std::lock_guard lock(mu);
        call_latencies_ms.push_back(ms);
    }

    void record_error(const std::string& raw) {
        const auto cleaned = scrub_secret(raw, secret_to_scrub);
        std::lock_guard lock(mu);
        if (error_samples.size() < 10 &&
            std::find(error_samples.begin(), error_samples.end(), cleaned) == error_samples.end()) {
            error_samples.push_back(cleaned);
        }
    }

    void raise_cooldown_until(std::int64_t target_ns) {
        auto cur = cooldown_until_ns.load(std::memory_order_relaxed);
        while (target_ns > cur &&
               !cooldown_until_ns.compare_exchange_weak(cur, target_ns, std::memory_order_relaxed)) {}
    }

    void add_usage(const sp::Usage& u) {
        const std::uint64_t in_tot   = u.input_total_value().value_or(0ULL);
        const std::uint64_t cached   = u.cache_read ? u.cache_read->value : 0ULL;
        const std::uint64_t uncached = u.input_uncached
            ? u.input_uncached->value
            : (in_tot >= cached ? in_tot - cached : 0ULL);
        const std::uint64_t out_tot  = u.output_total_value().value_or(0ULL);
        const std::uint64_t reason   = u.reasoning_value().value_or(0ULL);

        input_total_tokens.fetch_add(in_tot, std::memory_order_relaxed);
        cache_read_tokens.fetch_add(cached, std::memory_order_relaxed);
        input_uncached_tokens.fetch_add(uncached, std::memory_order_relaxed);
        output_total_tokens.fetch_add(out_tot, std::memory_order_relaxed);
        reasoning_tokens.fetch_add(reason, std::memory_order_relaxed);

        const std::uint64_t delta_nano =
            uncached * kDefaultInputNanoUsdPerTok +
            cached * kDefaultCacheReadNanoUsdPerTok +
            out_tot * kDefaultOutputNanoUsdPerTok;
        const std::uint64_t new_total =
            nano_usd_total.fetch_add(delta_nano, std::memory_order_relaxed) + delta_nano;
        if (new_total >= max_nano_usd) {
            cost_cap_hit.store(true, std::memory_order_release);
        }
    }
};

sp::runtime::Result make_local_failure(sp::ErrorKind kind, std::string msg, int http_status = 0) {
    sp::Error err;
    err.kind         = kind;
    err.safe_message = std::move(msg);
    err.http_status  = http_status;
    sp::Failure fail{std::move(err), {}};
    return std::make_shared<const sp::Outcome>(std::move(fail));
}

bool is_retryable_error(const sp::Error& e) noexcept {
    if (e.http_status == 429 || e.http_status == 500 || e.http_status == 502 ||
        e.http_status == 503 || e.http_status == 504) {
        return true;
    }
    switch (e.kind) {
        case sp::ErrorKind::RateLimited:
        case sp::ErrorKind::Overloaded:
        case sp::ErrorKind::Transport:
        case sp::ErrorKind::DeadlineExceeded:
        case sp::ErrorKind::Truncated:
            return true;
        default:
            return false;
    }
}

class LiveRetryingBroker final : public ProviderCallBroker {
public:
    LiveRetryingBroker(std::string owner,
                       std::string run,
                       std::shared_ptr<LiveTelemetry> telemetry)
        : owner_(std::move(owner)),
          run_(std::move(run)),
          telemetry_(std::move(telemetry)) {}

    asio::awaitable<sp::runtime::Result> invoke(ProviderCallIdentity identity,
                                                std::shared_ptr<Provider> provider,
                                                ProviderRequest request) override {
        if (!provider || identity.owner_scope != owner_ || identity.run_id != run_ ||
            identity.thread_id.empty() || identity.task_id.empty() || identity.node_name.empty()) {
            throw std::invalid_argument("live broker call scope is invalid");
        }

        const auto ex = co_await asio::this_coro::executor;
        const auto logical_t0 = now_ns();
        sp::runtime::Result last_result;

        for (std::uint32_t attempt = 0; attempt <= telemetry_->max_retries; ++attempt) {
            if (telemetry_->cost_cap_hit.load(std::memory_order_acquire)) {
                telemetry_->cost_cap_refusals.fetch_add(1, std::memory_order_relaxed);
                telemetry_->failed_calls.fetch_add(1, std::memory_order_relaxed);
                co_return make_local_failure(sp::ErrorKind::ResourceLimit, "hard --max-cost-usd cap reached");
            }

            // Respect shared global 429 cooldown window if another fiber hit a rate limit.
            const std::int64_t cd = telemetry_->cooldown_until_ns.load(std::memory_order_relaxed);
            const std::int64_t now = now_ns();
            if (cd > now) {
                const std::uint64_t jitter_ms =
                    (identity.call_ordinal * 31ULL + attempt * 73ULL +
                     static_cast<std::uint64_t>(now & 255)) % 200ULL;
                const auto wait_ns = (cd - now) + static_cast<std::int64_t>(jitter_ms) * 1'000'000LL;
                asio::steady_timer cd_timer(ex, std::chrono::nanoseconds(wait_ns));
                co_await cd_timer.async_wait(asio::use_awaitable);
            }

            ProviderRequest attempt_req = request;
            attempt_req.options.deadline = Clock::now() + std::chrono::seconds(30);
            sp::runtime::RetryPolicy no_inner_retry;
            no_inner_retry.enabled = false;
            attempt_req.options.retry = no_inner_retry;

            auto prepared = provider->prepare(std::move(attempt_req));
            if (!prepared.valid()) {
                const auto* err = prepared.error();
                const std::string msg = err ? err->safe_message : "provider prepare failed";
                telemetry_->failed_calls.fetch_add(1, std::memory_order_relaxed);
                telemetry_->record_error("prepare: " + msg);
                co_return make_local_failure(
                    err ? err->kind : sp::ErrorKind::InvalidRequest,
                    scrub_secret(msg, telemetry_->secret_to_scrub),
                    err ? err->http_status : 0);
            }

            ProviderBudgetClaim claim;
            try {
                ProviderDispatchBudget budget{
                    identity.usage,
                    identity.model_token_budget,
                    identity.budget_exhausted,
                    identity.budget_cancel_token};
                budget.model_token_budget_bounded = identity.model_token_budget_bounded;
                claim = reserve_provider_dispatch(prepared, std::move(budget));
            } catch (const ProviderFailure& error) {
                telemetry_->failed_calls.fetch_add(1, std::memory_order_relaxed);
                telemetry_->record_error(error.what());
                co_return error.outcome();
            }

            claim.mark_dispatched();
            telemetry_->http_attempts.fetch_add(1, std::memory_order_relaxed);

            sp::runtime::Result result;
            std::exception_ptr  observer_error;
            try {
                result = co_await provider->dispatch_async(std::move(prepared));
                if (!result) throw std::runtime_error("provider returned no owned outcome");
            } catch (const ProviderOutcomeError& error) {
                result         = error.outcome();
                observer_error = std::current_exception();
                if (!result) throw;
            }

            if (claim.active()) {
                (void)claim.settle(result);
            } else if (identity.usage) {
                if (const auto* completion = std::get_if<sp::Completion>(result.get())) {
                    identity.usage->add(completion->usage);
                } else if (const auto* fail = std::get_if<sp::Failure>(result.get())) {
                    identity.usage->observe(fail->partial.usage);
                }
            }
            if (observer_error) std::rethrow_exception(observer_error);

            if (const auto* completion = std::get_if<sp::Completion>(result.get())) {
                telemetry_->add_usage(completion->usage);
                telemetry_->ok_calls.fetch_add(1, std::memory_order_relaxed);
                telemetry_->record_latency(static_cast<double>(now_ns() - logical_t0) / 1e6);
                co_return result;
            }

            last_result = result;
            const auto& err = std::get<sp::Failure>(*result).error;
            if (attempt < telemetry_->max_retries && is_retryable_error(err)) {
                const bool is_429 = (err.http_status == 429 || err.kind == sp::ErrorKind::RateLimited);
                if (is_429) telemetry_->retries_429.fetch_add(1, std::memory_order_relaxed);
                else telemetry_->retries_transient.fetch_add(1, std::memory_order_relaxed);

                std::uint64_t delay_ms = 250ULL << std::min<std::uint32_t>(attempt, 6u);
                if (err.retry_after) {
                    const auto ra_ms = static_cast<std::int64_t>(err.retry_after->count());
                    delay_ms = static_cast<std::uint64_t>(std::clamp<std::int64_t>(ra_ms, 200, 15'000));
                } else {
                    delay_ms = std::min<std::uint64_t>(15'000ULL, delay_ms);
                }
                const std::uint64_t jitter_ms =
                    (static_cast<std::uint64_t>(now_ns()) ^ (attempt * 199ULL)) % 250ULL;
                delay_ms += jitter_ms;

                if (is_429) {
                    const std::uint64_t shared_cd_ms = std::min<std::uint64_t>(delay_ms, 2'000ULL);
                    telemetry_->raise_cooldown_until(
                        now_ns() + static_cast<std::int64_t>(shared_cd_ms) * 1'000'000LL);
                }

                asio::steady_timer wait_timer(ex, std::chrono::milliseconds(delay_ms));
                co_await wait_timer.async_wait(asio::use_awaitable);
                continue;
            }

            telemetry_->failed_calls.fetch_add(1, std::memory_order_relaxed);
            telemetry_->record_error(
                "http=" + std::to_string(err.http_status) +
                " kind=" + std::to_string(static_cast<int>(err.kind)) +
                " msg=" + err.safe_message);
            co_return result;
        }

        telemetry_->failed_calls.fetch_add(1, std::memory_order_relaxed);
        co_return last_result ? last_result
                              : make_local_failure(sp::ErrorKind::RateLimited, "exhausted retries");
    }

private:
    std::string                    owner_;
    std::string                    run_;
    std::shared_ptr<LiveTelemetry> telemetry_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Deadlock-Free Handoff Coordination for Live Dynamic Self-Reprogramming
// ---------------------------------------------------------------------------------------------------------------------

class HandoffTable {
public:
    void deliver(const std::string& run_id, ProgramHandoff lease) {
        std::optional<Waiter> waiter;
        {
            std::lock_guard lock(mu_);
            auto it = waiters_.find(run_id);
            if (it != waiters_.end()) {
                waiter.emplace(std::move(it->second));
                waiters_.erase(it);
            } else {
                ready_.emplace(run_id, std::move(lease));
                return;
            }
        }
        auto payload = std::make_shared<std::optional<ProgramHandoff>>(std::move(lease));
        auto fn      = std::move(waiter->fn);
        asio::post(waiter->executor, [fn = std::move(fn), payload]() mutable {
            fn(std::move(*payload));
        });
    }

    void notify_terminal(const std::string& run_id, const std::string& detail) {
        std::optional<Waiter> waiter;
        {
            std::lock_guard lock(mu_);
            if (ready_.find(run_id) != ready_.end()) return;
            auto it = waiters_.find(run_id);
            if (it != waiters_.end()) {
                waiter.emplace(std::move(it->second));
                waiters_.erase(it);
            } else {
                terminated_.emplace(run_id, detail);
                return;
            }
        }
        auto fn = std::move(waiter->fn);
        asio::post(waiter->executor, [fn = std::move(fn)]() mutable {
            fn(std::nullopt);
        });
    }

    asio::awaitable<std::optional<ProgramHandoff>> await_handoff(const std::string& run_id) {
        auto ex = co_await asio::this_coro::executor;
        co_return co_await asio::async_initiate<decltype(asio::use_awaitable), void(std::optional<ProgramHandoff>)>(
            [this, run_id, ex](auto handler) mutable {
                std::optional<std::optional<ProgramHandoff>> immediate;
                {
                    std::lock_guard lock(mu_);
                    if (auto it = ready_.find(run_id); it != ready_.end()) {
                        immediate.emplace(std::move(it->second));
                        ready_.erase(it);
                    } else if (auto tid = terminated_.find(run_id); tid != terminated_.end()) {
                        immediate.emplace(std::nullopt);
                        terminated_.erase(tid);
                    } else {
                        auto shared_h = std::make_shared<decltype(handler)>(std::move(handler));
                        waiters_.emplace(
                            run_id,
                            Waiter{ex, [shared_h](std::optional<ProgramHandoff> l) mutable {
                                (*shared_h)(std::move(l));
                            }});
                        return;
                    }
                }
                auto h       = std::make_shared<decltype(handler)>(std::move(handler));
                auto payload = std::make_shared<std::optional<ProgramHandoff>>(std::move(*immediate));
                asio::post(ex, [h, payload]() mutable { (*h)(std::move(*payload)); });
            },
            asio::use_awaitable);
    }

    void cancel_pending(const std::string& run_id) {
        std::lock_guard lock(mu_);
        ready_.erase(run_id);
        waiters_.erase(run_id);
        terminated_.erase(run_id);
    }

private:
    struct Waiter {
        asio::any_io_executor                               executor;
        std::function<void(std::optional<ProgramHandoff>)> fn;
    };
    std::mutex                                         mu_;
    std::unordered_map<std::string, ProgramHandoff>    ready_;
    std::unordered_map<std::string, std::string>       terminated_;
    std::unordered_map<std::string, Waiter>            waiters_;
};

// ---------------------------------------------------------------------------------------------------------------------
// Persistent Stores & SQLite Storage Accounting
// ---------------------------------------------------------------------------------------------------------------------

struct Stores {
    std::shared_ptr<ProgramStore>           programs;
    std::shared_ptr<CheckpointStore>        checkpoints;
    std::shared_ptr<ProgramTransitionStore> transitions;
#ifdef NEOGRAPH_LIVE_SQLITE
    std::shared_ptr<SQLiteProgramTransitionStore> sqlite;
    std::shared_ptr<SqliteCheckpointStore>        sqlite_core;
#endif
    std::filesystem::path directory;
    std::filesystem::path database;
    std::filesystem::path core_database;
    std::filesystem::path catalog_database;
};

struct SqliteRunDirs {
    std::filesystem::path run_dir;
    std::filesystem::path cleanup_root;
};

SqliteRunDirs prepare_sqlite_run_dir(const Options& o) {
    std::filesystem::path base = o.data_dir;
    const bool            generated_base = base.empty();
    if (generated_base) {
        std::uint64_t pid = 0;
#if defined(__unix__)
        pid = static_cast<std::uint64_t>(::getpid());
#endif
        base = std::filesystem::temp_directory_path() /
               ("live-gemini-10k-" + std::to_string(pid) + "-" + std::to_string(now_ns()));
    }
    std::filesystem::create_directories(base);
    const std::string leaf = "sqlite-n" + std::to_string(o.runs) + "-m" +
                             std::to_string(o.distinct_programs) + "-k" +
                             std::to_string(o.in_flight) + "-t" +
                             std::to_string(o.threads) + "-rp" +
                             std::to_string(o.reprogram_pct);
    const auto dir = base / leaf;
    if (!std::filesystem::create_directory(dir))
        refuse("SQLite data directory already exists: " + dir.string());
    return SqliteRunDirs{dir, generated_base ? base : dir};
}

std::pair<std::filesystem::path, std::string> prepare_custody_dir(const Options& o) {
    std::filesystem::path dir;
    std::string           fs_kind;
    if (!o.custody_dir.empty()) {
        dir = o.custody_dir;
        if (dir.has_parent_path()) std::filesystem::create_directories(dir.parent_path());
        if (!std::filesystem::create_directory(dir))
            refuse("custody directory already exists: " + dir.string());
        fs_kind = (dir.string().rfind("/dev/shm", 0) == 0) ? "tmpfs" : "custom";
    } else {
        std::uint64_t pid = 0;
#if defined(__unix__)
        pid = static_cast<std::uint64_t>(::getpid());
#endif
        const std::string leaf = "live-gemini-custody-" + std::to_string(pid) + "-" + std::to_string(now_ns());
        std::error_code   shm_ec;
        if (std::filesystem::is_directory("/dev/shm", shm_ec) && !shm_ec) {
            dir     = std::filesystem::path("/dev/shm") / leaf;
            fs_kind = "tmpfs";
        } else {
            dir     = std::filesystem::temp_directory_path() / leaf;
            fs_kind = "disk";
        }
        if (!std::filesystem::create_directory(dir))
            refuse("cannot create custody directory: " + dir.string());
    }
    std::filesystem::permissions(
        dir, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace);
    return {dir, fs_kind};
}

std::unique_ptr<Stores> open_stores(const Options& o, const std::filesystem::path& sqlite_dir) {
    auto s = std::make_unique<Stores>();
    s->directory = sqlite_dir;
    if (o.store == "memory") {
        s->programs    = std::make_shared<InMemoryProgramStore>();
        s->checkpoints = std::make_shared<InMemoryCheckpointStore>();
        s->transitions = std::make_shared<InMemoryProgramTransitionStore>();
        return s;
    }
#ifdef NEOGRAPH_LIVE_SQLITE
    s->catalog_database = sqlite_dir / "program_catalog.db";
    s->database         = sqlite_dir / "transitions.db";
    s->core_database    = sqlite_dir / "core_checkpoints.db";

    s->programs = std::make_shared<SQLiteProgramStore>(s->catalog_database.string());

    SQLiteProgramTransitionStore::Options opts;
    if (SQLiteProgramTransitionStore::default_write_format() == 3) {
        opts.commit_queue = SQLiteProgramTransitionStore::Options::CommitQueueOptions{
            SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchMembers,
            SqliteCheckpointStore::CommitQueueOptions::kDefaultMaxBatchBytes};
    }
    s->sqlite      = std::make_shared<SQLiteProgramTransitionStore>(s->database.string(), opts);
    s->sqlite_core = std::make_shared<SqliteCheckpointStore>(s->core_database.string(), kCoreStoreBusyTimeout);
    s->transitions = s->sqlite;
    s->checkpoints = s->sqlite_core;
#endif
    return s;
}

struct StorageStats {
    std::uint64_t sqlite_total_bytes = 0;
    std::uint64_t sqlite_db_bytes    = 0;
    std::uint64_t sqlite_wal_bytes   = 0;
    std::uint64_t sqlite_v3_rows     = 0;
    std::uint64_t sqlite_total_rows  = 0;
};

std::uint64_t file_size_or_zero(const std::filesystem::path& p) {
    if (p.empty()) return 0;
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    return ec ? 0ULL : static_cast<std::uint64_t>(sz);
}

std::string quote_sqlite_ident(const std::string& ident) {
    std::string out;
    out.reserve(ident.size() + 4);
    out.push_back('"');
    for (char c : ident) {
        if (c == '"') out += "\"\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::uint64_t count_sqlite_rows(const std::filesystem::path& db_path) {
#ifdef NEOGRAPH_LIVE_SQLITE
    if (db_path.empty() || !std::filesystem::exists(db_path)) return 0;
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(db_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
        const std::string msg = db ? sqlite3_errmsg(db) : "sqlite open failed";
        if (db) sqlite3_close(db);
        throw std::runtime_error("sqlite accounting open error: " + msg);
    }
    struct DbGuard {
        sqlite3* h;
        ~DbGuard() {
            if (h) sqlite3_close(h);
        }
    } db_guard{db};

    struct StmtGuard {
        sqlite3_stmt* s = nullptr;
        ~StmtGuard() {
            if (s) sqlite3_finalize(s);
        }
        int finalize() {
            sqlite3_stmt* tmp = s;
            s                 = nullptr;
            return tmp ? sqlite3_finalize(tmp) : SQLITE_OK;
        }
    };

    std::vector<std::string> tables;
    {
        StmtGuard stmt_guard;
        if (sqlite3_prepare_v2(
                db,
                "SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%';",
                -1,
                &stmt_guard.s,
                nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite accounting prepare error: ") + sqlite3_errmsg(db));
        }
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt_guard.s)) == SQLITE_ROW) {
            const auto* txt = sqlite3_column_text(stmt_guard.s, 0);
            if (txt) tables.emplace_back(reinterpret_cast<const char*>(txt));
        }
        const int fin_rc = stmt_guard.finalize();
        if (rc != SQLITE_DONE || fin_rc != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite accounting list error: ") + sqlite3_errmsg(db));
        }
    }

    std::uint64_t total = 0;
    for (const auto& tbl : tables) {
        const std::string sql = "SELECT COUNT(*) FROM " + quote_sqlite_ident(tbl) + ";";
        StmtGuard         cstmt_guard;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &cstmt_guard.s, nullptr) != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite count prepare error: ") + sqlite3_errmsg(db));
        }
        const int step_rc = sqlite3_step(cstmt_guard.s);
        if (step_rc == SQLITE_ROW) {
            total += static_cast<std::uint64_t>(sqlite3_column_int64(cstmt_guard.s, 0));
        }
        const int cfin_rc = cstmt_guard.finalize();
        if (step_rc != SQLITE_ROW || cfin_rc != SQLITE_OK) {
            throw std::runtime_error(std::string("sqlite count step error: ") + sqlite3_errmsg(db));
        }
    }
    return total;
#else
    (void)db_path;
    return 0;
#endif
}

StorageStats collect_storage_stats(const Options& o, const Stores& stores) {
    StorageStats st;
    if (o.store != "sqlite") return st;
    for (const auto* base : {&stores.database, &stores.core_database, &stores.catalog_database}) {
        if (base->empty()) continue;
        const auto db_sz  = file_size_or_zero(*base);
        const auto wal_sz = file_size_or_zero(std::filesystem::path(base->string() + "-wal"));
        const auto shm_sz = file_size_or_zero(std::filesystem::path(base->string() + "-shm"));
        st.sqlite_db_bytes    += db_sz;
        st.sqlite_wal_bytes   += wal_sz;
        st.sqlite_total_bytes += db_sz + wal_sz + shm_sz;
        const auto rows        = count_sqlite_rows(*base);
        st.sqlite_total_rows  += rows;
        if (base == &stores.database) st.sqlite_v3_rows = rows;
    }
    return st;
}

struct ArchiveStats {
    std::uint64_t files = 0;
    std::uint64_t bytes = 0;
};

ArchiveStats collect_archive_stats(const std::filesystem::path& records_dir) {
    ArchiveStats    stats;
    std::error_code ec;
    if (records_dir.empty() || !std::filesystem::exists(records_dir, ec)) return stats;
    for (const auto& entry : std::filesystem::directory_iterator(records_dir, ec)) {
        std::error_code file_ec;
        if (entry.is_regular_file(file_ec)) {
            ++stats.files;
            const auto sz = entry.file_size(file_ec);
            if (!file_ec) stats.bytes += static_cast<std::uint64_t>(sz);
        }
    }
    return stats;
}

// ---------------------------------------------------------------------------------------------------------------------
// Registry, Profile, Policy & Heterogeneous QuickJS Programs
// ---------------------------------------------------------------------------------------------------------------------

ExecutableManifest make_manifest(ExecutableKind kind,
                                 std::string    name,
                                 char           id,
                                 std::vector<ExecutableIdentity> requires_ = {}) {
    ExecutableManifest m{
        {kind, std::move(name), "1.0.0", digest_char(id)},
        EffectMode::Brokered,
        "attestation:live-gemini-10k",
        {},
        {},
        std::move(requires_)};
    m.execution_guarantee = ExecutionGuarantee::Unmanaged;
    return m;
}

RegistrySnapshot make_registry() {
    const ExecutableIdentity provider_id{
        ExecutableKind::Provider, "gemini-live", "1.0.0", digest_char('1')};

    RegistrySnapshotBuilder b;
    b.add_provider(make_manifest(ExecutableKind::Provider, "gemini-live", '1'),
                   ProviderMetadata{json::object(), json::object()});
    b.add_core_llm_call(
        make_manifest(ExecutableKind::Node, "llm_call", '2', {provider_id}),
        [provider_id](const json&) { return std::vector<ExecutableIdentity>{provider_id}; });
    b.add_reducer(make_manifest(ExecutableKind::Reducer, "overwrite", '3'),
                  [](const json&, const json& incoming) { return json(incoming); });
    b.add_reducer(make_manifest(ExecutableKind::Reducer, "append", '4'),
                  [](const json& current, const json& incoming) {
                      json merged = current.is_array() ? current : json::array();
                      if (incoming.is_array()) {
                          for (const auto& item : incoming) merged.push_back(item);
                      } else {
                          merged.push_back(incoming);
                      }
                      return merged;
                  });
    return std::move(b).build();
}

AdmissionProfile make_profile(const RegistrySnapshot& reg) {
    AdmissionProfileBuilder b;
    b.id("live-gemini-10k-profile")
        .semantic_version("1.0.0")
        .registry(reg)
        .mode(AdmissionMode::MultiTenant)
        .max_program_schema_version(PROGRAM_SCHEMA_VERSION_V4)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged)
        .allow_source_kind(SourceKind::JavaScript)
        .allow_effect_mode(EffectMode::Brokered);
    for (const auto& id : reg.identities()) b.allow_executable(id);
    return std::move(b).build();
}

BudgetLimits limits_of(const RunBudget& b) {
    BudgetLimits l;
    l.wall_time_ms           = b.wall_time_ms;
    l.model_tokens           = b.model_tokens;
    l.monetary_microunits    = std::max<std::uint64_t>(1ULL, b.monetary_microunits);
    l.max_concurrency        = b.max_concurrency;
    l.max_program_operations = b.max_program_operations;
    l.max_core_steps         = b.max_core_steps;
    l.max_dynamic_compiles   = static_cast<std::uint32_t>(b.max_dynamic_compiles);
    l.max_child_depth        = b.max_child_depth;
    l.max_total_children     = b.max_total_children;
    return l;
}

PolicySnapshot make_policy(const AdmissionProfile& profile, const BudgetLimits& ceiling) {
    PolicySnapshotBuilder b;
    b.id("live-gemini-10k-policy")
        .semantic_version("1.0.0")
        .owner_scope(kOwner)
        .admission_profile(profile)
        .budget_ceiling(ceiling)
        .minimum_execution_guarantee(ExecutionGuarantee::Unmanaged);
    return std::move(b).build();
}

ProgramCompilerConfig make_compiler_config() {
    ProgramCompilerConfig cfg;
    cfg.compiler_build_id                      = kCompilerBuild;
    cfg.javascript.max_interrupt_polls         = 200'000'000u;
    cfg.javascript.max_wall_time_ms            = 600'000u;
    cfg.javascript.max_generated_document_bytes = 64u * 1024u * 1024u;
    cfg.javascript.memory_limit_bytes          = 64u * 1024u * 1024u;
    return cfg;
}

const char* js_extract_helper() {
    return R"JS(
function extractReplyText(res) {
  const msgs = (res && Array.isArray(res.messages)) ? res.messages : [];
  for (let i = msgs.length - 1; i >= 0; --i) {
    const m = msgs[i];
    if (!m) continue;
    if (typeof m.content === 'string' && m.content.trim().length > 0) return m.content.trim();
    if (Array.isArray(m.parts)) {
      let buf = '';
      for (const p of m.parts) {
        if (p && typeof p.text === 'string') buf += p.text;
        else if (p && typeof p.value === 'string') buf += p.value;
      }
      if (buf.trim().length > 0) return buf.trim();
    }
  }
  return '';
}
function classifyLabel(raw) {
  const s = (raw || '').toLowerCase();
  const hasDb  = /\bdb\b/.test(s);
  const hasNet = /\bnet\b/.test(s);
  const hasUi  = /\bui\b/.test(s);
  const hits = (hasDb ? 1 : 0) + (hasNet ? 1 : 0) + (hasUi ? 1 : 0);
  if (hits === 1) return hasDb ? 'db' : (hasNet ? 'net' : 'ui');
  if (s.includes('db')) return 'db';
  if (s.includes('net')) return 'net';
  if (s.includes('ui')) return 'ui';
  return 'unknown';
}
)JS";
}

std::string agent_program_source(std::uint32_t tpl_idx) {
    static constexpr std::array<const char*, 4> kArchetypes{"db_ops", "net_ops", "ui_ops", "sec_ops"};
    const char* arch = kArchetypes[tpl_idx % 4u];
    std::ostringstream s;
    s << js_extract_helper()
      << "export function define() {\n"
      << "  return ng.graph('triage_t" << tpl_idx << "')\n"
      << "    .channel('messages', {reducer: 'append', initial: []})\n"
      << "    .channel('archetype_" << arch << "_" << tpl_idx << "', {reducer: 'overwrite', initial: '" << arch << "'})\n"
      << "    .node('llm', {type: 'llm_call'})\n"
      << "    .entry('llm')\n"
      << "    .exit('llm');\n"
      << "}\n"
      << "export function* main(input) {\n"
      << "  const core = yield ng.callCore('triage_t" << tpl_idx << "', {messages: [{role: 'user', content: input.prompt}]}, 'llm:0');\n"
      << "  const raw = extractReplyText(core);\n"
      << "  const predicted = classifyLabel(raw);\n"
      << "  const match = (predicted === input.expected);\n"
      << "  yield ng.emit({tpl: " << tpl_idx << ", agent: input.agent_id, predicted: predicted, match: match}, 'e:0');\n"
      << "  if (input.reprogram) {\n"
      << "    yield ng.checkpoint({agent_id: input.agent_id, expected: input.expected, predicted: predicted, match: match, raw: raw, tpl: " << tpl_idx << "}, 'reprogram:escalate');\n"
      << "  }\n"
      << "  return {gen: 1, tpl: " << tpl_idx << ", agent_id: input.agent_id, expected: input.expected, predicted: predicted, match: match, raw: raw};\n"
      << "}\n";
    return s.str();
}

std::string dynamic_successor_source(std::size_t run_idx, std::uint32_t tpl_idx) {
    std::ostringstream s;
    s << js_extract_helper()
      << "export function define() {\n"
      << "  return ng.graph('escalate_r" << run_idx << "')\n"
      << "    .channel('messages', {reducer: 'append', initial: []})\n"
      << "    .channel('gen2_r" << run_idx << "', {reducer: 'overwrite', initial: 2})\n"
      << "    .node('llm_g2', {type: 'llm_call'})\n"
      << "    .entry('llm_g2')\n"
      << "    .exit('llm_g2');\n"
      << "}\n"
      << "export function* main(input) {\n"
      << "  const h = input.handoff;\n"
      << "  const escPrompt = 'Escalate ' + h.predicted + ' incident #' + h.agent_id + '. Reply p1 or p2 only.';\n"
      << "  const core = yield ng.callCore('escalate_r" << run_idx << "', {messages: [{role: 'user', content: escPrompt}]}, 'g2llm:0');\n"
      << "  const raw2 = extractReplyText(core);\n"
      << "  const s2 = raw2.toLowerCase();\n"
      << "  const priority = s2.includes('p1') ? 'p1' : (s2.includes('p2') ? 'p2' : 'unknown');\n"
      << "  yield ng.emit({gen: 2, agent: h.agent_id, priority: priority}, 'g2e:0');\n"
      << "  return {gen: 2, tpl: " << tpl_idx << ", agent_id: h.agent_id, expected: h.expected, predicted: h.predicted, match: h.match, raw: h.raw, g2_priority: priority, g2_raw: raw2};\n"
      << "}\n";
    return s.str();
}

// ---------------------------------------------------------------------------------------------------------------------
// Benchmark Execution & JSON Reporting
// ---------------------------------------------------------------------------------------------------------------------

struct LiveProviderSetup {
    std::shared_ptr<Provider>         provider;
    sp::descriptor::ValidatedDescriptor descriptor;
};

LiveProviderSetup make_live_gemini_provider(const Options& o, const std::string& api_key) {
    const json desc_doc = {
        {"descriptor_version", 1},
        {"revision", 1},
        {"id", "gemini-live"},
        {"family", "google.generate"},
        {"connection",
         {{"base_url", "https://generativelanguage.googleapis.com"},
          {"paths",
           {{"buffered", "/v1beta/models/" + o.model + ":generateContent"},
            {"streaming", "/v1beta/models/" + o.model + ":streamGenerateContent?alt=sse"}}}}}};

    auto loaded = sp::descriptor::load(desc_doc.dump(), sp::descriptor::builtin_policy());
    if (auto* err = std::get_if<sp::descriptor::ConfigError>(&loaded)) {
        refuse("SchemaProvider descriptor failed: " + err->message);
    }
    auto validated = std::get<sp::descriptor::ValidatedDescriptor>(std::move(loaded));

    sp::runtime::Options rt_opts;
    rt_opts.api_key                        = api_key;
    rt_opts.workers                        = 2;
    rt_opts.transport.io_threads           = std::clamp<unsigned>(o.threads, 2u, 4u);
    rt_opts.transport.resolver_threads     = 2;  // Keep workers + io_threads + resolver_threads <= 8.
    rt_opts.transport.max_host_connections = 0;  // HTTP/2 multiplexing
    rt_opts.limits.max_operations          = std::max<std::size_t>(512u, o.in_flight * 2u);
    rt_opts.default_timeout                = std::chrono::seconds(30);

    auto provider = SchemaProvider::create(validated, std::move(rt_opts));
    return LiveProviderSetup{std::move(provider), std::move(validated)};
}

void track_peak_live(std::atomic<std::size_t>& live, std::atomic<std::size_t>& peak) {
    const auto cur = live.fetch_add(1, std::memory_order_relaxed) + 1;
    auto       p   = peak.load(std::memory_order_relaxed);
    while (cur > p && !peak.compare_exchange_weak(p, cur, std::memory_order_relaxed)) {}
}

int run_benchmark(const Options& o, const std::string& api_key) {
    const MemoryStats mem_start = read_memory_stats();

    SqliteRunDirs sqlite_dirs;
    if (o.store == "sqlite") sqlite_dirs = prepare_sqlite_run_dir(o);
    const std::filesystem::path& sqlite_dir = sqlite_dirs.run_dir;

    struct DirCleanup {
        bool                  enabled = false;
        std::filesystem::path dir;
        ~DirCleanup() {
            if (enabled && !dir.empty()) {
                std::error_code ec;
                std::filesystem::remove_all(dir, ec);
            }
        }
    } cleanup{o.cleanup, sqlite_dirs.cleanup_root};

    const auto [custody_dir, custody_fs] = prepare_custody_dir(o);
    DirCleanup custody_cleanup{o.cleanup, custody_dir};

    auto telemetry = std::make_shared<LiveTelemetry>();
    telemetry->max_nano_usd =
        static_cast<std::uint64_t>(std::llround(o.max_cost_usd * 1'000'000'000.0));
    telemetry->max_retries         = o.max_retries;
    telemetry->secret_to_scrub     = api_key;
    telemetry->exact_model_pricing = (o.model == "gemini-2.5-flash-lite");

    auto live_setup    = make_live_gemini_provider(o, api_key);
    auto live_provider = live_setup.provider;
    auto archive_act   = sp::NativeArchive::provision(
        (custody_dir / "records").string(),
        (custody_dir / "activation").string(),
        kOwner,
        live_setup.descriptor);
    if (const auto* err = std::get_if<sp::Error>(&archive_act)) {
        throw std::runtime_error("NativeArchive::provision failed: " + err->safe_message);
    }
    auto native_archive = std::get<std::shared_ptr<sp::NativeArchive>>(std::move(archive_act));

    ProviderControls controls;
    controls.max_output_tokens = 12;
    controls.thinking_budget   = 0;
    controls.include_thoughts  = false;
    controls.temperature       = 0.0;

    const auto        reg        = make_registry();
    const auto        profile    = make_profile(reg);
    const RunBudget   floor{1, 0, 0, 1, 1, 1, 0, 0, 0};
    const RunBudget   run_budget{3'600'000ULL, 10'000'000ULL, 0ULL, 4, 32, 32, 4, 0, 0};
    const auto        policy   = make_policy(profile, limits_of(run_budget));
    const auto        comp_cfg = make_compiler_config();

    auto stores  = open_stores(o, sqlite_dir);
    auto engines = std::make_shared<EngineGenerationCache>();

    CatalogConfig ccfg{stores->programs, reg, engines, kCompilerBuild};
    ccfg.capability_binder = [live_provider, model = o.model, controls](
                                 const std::vector<ExecutableIdentity>& requested) {
        CatalogCapabilityBinding binding;
        binding.node_context.provider          = live_provider;
        binding.node_context.model             = model;
        binding.node_context.provider_controls = controls;
        for (const auto& id : requested) {
            binding.receipts.push_back({id, digest_char('d')});
        }
        return binding;
    };
    auto catalog = std::make_shared<ProgramCatalog>(std::move(ccfg));

    std::vector<ProgramVersion> initial_versions;
    initial_versions.reserve(o.distinct_programs);
    const auto c_t0 = now_ns();
    {
        ProgramCompiler compiler(reg, comp_cfg);
        for (std::uint32_t tpl = 0; tpl < o.distinct_programs; ++tpl) {
            const auto bundle = compiler.compile(
                ProgramSource::from_javascript(
                    "live-agent-" + std::to_string(tpl) + ".js",
                    agent_program_source(tpl)),
                ProgramBudgetBounds{floor, run_budget});
            initial_versions.push_back(
                catalog->admit(bundle, ProgramAdmission{kOwner, profile, policy, {}}));
        }
    }
    const auto        c_t1              = now_ns();
    const double      compile_admit_ms  = static_cast<double>(c_t1 - c_t0) / 1e6;
    std::uint64_t     versions_admitted = initial_versions.size();
    const MemoryStats mem_after_compile = read_memory_stats();

    auto          handoff_table = std::make_shared<HandoffTable>();
    RuntimeConfig rcfg{catalog, stores->checkpoints, {}, stores->transitions, o.threads};
    rcfg.native_history_archive            = native_archive;
    rcfg.require_core_provider_call_broker = true;
    rcfg.core_provider_call_resolver =
        [telemetry](const ProgramCoreProviderCallContext& ctx)
        -> std::optional<ProgramCoreProviderCallBinding> {
        ProgramCoreProviderCallBinding binding;
        binding.owner_scope        = std::string(ctx.owner_scope);
        binding.program_version_id = std::string(ctx.program_version_id);
        binding.run_id             = std::string(ctx.run_id);
        binding.operation_id       = std::string(ctx.operation_id);
        binding.attempt            = ctx.attempt;
        binding.broker             = std::make_shared<LiveRetryingBroker>(
            binding.owner_scope, binding.run_id, telemetry);
        return binding;
    };
    if (o.reprogram_pct > 0) {
        rcfg.checkpoint_handler = [handoff_table](ProgramHandle handle, ProgramHandoff lease) {
            handoff_table->deliver(handle.run_id(), std::move(lease));
        };
    }
    auto runtime = std::make_unique<ProgramRuntime>(std::move(rcfg));

    std::atomic<std::size_t>   next_idx{0};
    std::atomic<std::size_t>   live_runs{0};
    std::atomic<std::size_t>   peak_live{0};
    std::atomic<std::uint64_t> completed{0};
    std::atomic<std::uint64_t> reprogrammed{0};
    std::atomic<std::uint64_t> matched_count{0};
    std::atomic<std::uint64_t> failed_count{0};

    std::mutex               diag_mu;
    std::atomic<std::size_t> sample_count{0};
    std::vector<double>      rep_compile_ms;
    std::vector<double>      rep_replace_ms;
    json                     sample_outputs = json::array();
    std::string              first_error;

    const std::size_t effective_in_flight = std::min(o.in_flight, o.runs);
    asio::thread_pool host_pool(o.threads);
    std::vector<std::future<void>> fibers;
    fibers.reserve(effective_in_flight);

    const auto r_t0 = now_ns();
    for (std::size_t slot = 0; slot < effective_in_flight; ++slot) {
        fibers.push_back(asio::co_spawn(
            host_pool,
            [&]() -> asio::awaitable<void> {
                ProgramCompiler local_compiler(reg, comp_cfg);
                auto            ex = co_await asio::this_coro::executor;
                for (;;) {
                    if (telemetry->cost_cap_hit.load(std::memory_order_acquire)) break;
                    const std::size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= o.runs) break;

                    const std::uint32_t tpl    = static_cast<std::uint32_t>(idx % o.distinct_programs);
                    const std::string   run_id = "lgem-" + std::to_string(idx);
                    const TicketCase    ticket = make_ticket(idx);
                    const bool          do_reprog =
                        (o.reprogram_pct > 0) &&
                        ((((idx + 1ULL) * static_cast<std::uint64_t>(o.reprogram_pct)) / 100ULL) >
                         ((idx * static_cast<std::uint64_t>(o.reprogram_pct)) / 100ULL));

                    json input{
                        {"agent_id", idx},
                        {"expected", ticket.expected},
                        {"prompt", ticket.prompt},
                        {"reprogram", do_reprog}};

                    track_peak_live(live_runs, peak_live);
                    try {
                        auto handle = co_await runtime->start_async(
                            kOwner, initial_versions[tpl],
                            ProgramInvocation{std::move(input), run_budget, "trace-" + run_id, {}, run_id});

                        ProgramResult final_res;
                        bool          was_reprog = false;

                        if (do_reprog) {
                            asio::co_spawn(
                                ex,
                                [handoff_table, rid = handle.run_id(), h = handle]() mutable
                                -> asio::awaitable<void> {
                                    try {
                                        auto term = co_await h.wait_async();
                                        handoff_table->notify_terminal(
                                            rid,
                                            term.failure() ? (term.failure()->code + ": " + term.failure()->message)
                                                           : "terminated before checkpoint");
                                    } catch (const std::exception& ex_w) {
                                        handoff_table->notify_terminal(rid, ex_w.what());
                                    } catch (...) {
                                        handoff_table->notify_terminal(rid, "wait_async failed");
                                    }
                                },
                                asio::detached);

                            auto lease_opt = co_await handoff_table->await_handoff(handle.run_id());
                            if (!lease_opt) {
                                const auto term = co_await handle.wait_async();
                                throw std::runtime_error(
                                    "gen-1 terminated before checkpoint for " + run_id +
                                    (term.failure() ? (" (" + term.failure()->code + ": " + term.failure()->message + ")")
                                                    : ""));
                            }

                            auto lease = std::move(*lease_opt);
                            const auto tc0 = now_ns();
                            const auto target_bundle = local_compiler.compile(
                                ProgramSource::from_javascript(
                                    "live-g2-" + std::to_string(idx) + ".js",
                                    dynamic_successor_source(idx, tpl)),
                                ProgramBudgetBounds{floor, run_budget});
                            const auto target_ver = co_await catalog->admit_async(
                                target_bundle, ProgramAdmission{kOwner, profile, policy, {}});
                            const auto tc1 = now_ns();

                            const auto tr0      = now_ns();
                            const auto lin_opt  = co_await stores->transitions->load_run_lineage(kOwner, handle.run_id());
                            const auto rem      = lin_opt
                                ? lin_opt->remaining_budget()
                                : (co_await handle.snapshot_async()).remaining_budget();

                            json target_in{
                                {"handoff", lease.value()},
                                {"previous_run_id", handle.run_id()}};
                            auto target_h = co_await runtime->replace_async(
                                kOwner, std::move(lease), target_ver,
                                ProgramInvocation{std::move(target_in), rem, "trace-rep-" + run_id, {}});
                            final_res  = co_await target_h.wait_async();
                            const auto tr1 = now_ns();

                            if (final_res.status() == ProgramTerminalStatus::Completed &&
                                final_res.output().is_object() &&
                                final_res.output().value("gen", 0) == 2 &&
                                final_res.output().value("agent_id", std::size_t{99999999}) == idx) {
                                was_reprog = true;
                                std::lock_guard lock(diag_mu);
                                rep_compile_ms.push_back(static_cast<double>(tc1 - tc0) / 1e6);
                                rep_replace_ms.push_back(static_cast<double>(tr1 - tr0) / 1e6);
                            }
                        } else {
                            final_res = co_await handle.wait_async();
                        }

                        const bool ok =
                            (final_res.status() == ProgramTerminalStatus::Completed) &&
                            final_res.output().is_object() &&
                            (!do_reprog || was_reprog) &&
                            final_res.output().value("predicted", std::string{}) != "";

                        if (!ok) {
                            failed_count.fetch_add(1, std::memory_order_relaxed);
                            std::lock_guard lock(diag_mu);
                            if (first_error.empty()) {
                                std::string msg = "run failed " + run_id + " status=" +
                                                  std::to_string(static_cast<int>(final_res.status()));
                                if (final_res.failure()) {
                                    msg += " " + final_res.failure()->code + ": " + final_res.failure()->message;
                                }
                                first_error = scrub_secret(std::move(msg), api_key);
                            }
                        } else {
                            const auto done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
                            if (was_reprog) reprogrammed.fetch_add(1, std::memory_order_relaxed);
                            if (final_res.output().value("match", false)) {
                                matched_count.fetch_add(1, std::memory_order_relaxed);
                            }
                            if (sample_count.load(std::memory_order_relaxed) < 8) {
                                std::lock_guard lock(diag_mu);
                                if (sample_outputs.size() < 6 || (was_reprog && sample_outputs.size() < 8)) {
                                    json entry{
                                        {"agent_id", idx},
                                        {"tpl", tpl},
                                        {"expected", final_res.output().value("expected", "")},
                                        {"predicted", final_res.output().value("predicted", "")},
                                        {"match", final_res.output().value("match", false)},
                                        {"raw", scrub_secret(final_res.output().value("raw", ""), api_key)},
                                        {"reprogrammed", was_reprog}};
                                    if (was_reprog) {
                                        entry["g2_priority"] = final_res.output().value("g2_priority", "");
                                        entry["g2_raw"]      = scrub_secret(final_res.output().value("g2_raw", ""), api_key);
                                    }
                                    sample_outputs.push_back(std::move(entry));
                                    sample_count.store(sample_outputs.size(), std::memory_order_relaxed);
                                }
                            }
                            if (o.progress_every > 0 && (done % o.progress_every == 0 || done == o.runs)) {
                                const double elapsed_s = static_cast<double>(now_ns() - r_t0) / 1e9;
                                const double rps       = elapsed_s > 0.0 ? static_cast<double>(done) / elapsed_s : 0.0;
                                const double cost_usd  = static_cast<double>(telemetry->nano_usd_total.load(std::memory_order_relaxed)) / 1e9;
                                std::lock_guard lock(diag_mu);
                                std::cerr << "[live-gemini] completed=" << done << "/" << o.runs
                                          << " reprog=" << reprogrammed.load(std::memory_order_relaxed)
                                          << " fail=" << failed_count.load(std::memory_order_relaxed)
                                          << " r429=" << telemetry->retries_429.load(std::memory_order_relaxed)
                                          << " ok_calls=" << telemetry->ok_calls.load(std::memory_order_relaxed)
                                          << " cost=$" << std::fixed << std::setprecision(5) << cost_usd
                                          << " elapsed=" << std::setprecision(1) << elapsed_s << "s"
                                          << " (" << std::setprecision(1) << rps << " rps)\n"
                                          << std::flush;
                            }
                        }
                    } catch (const std::exception& ex_err) {
                        handoff_table->cancel_pending(run_id);
                        failed_count.fetch_add(1, std::memory_order_relaxed);
                        std::lock_guard lock(diag_mu);
                        if (first_error.empty()) {
                            first_error = scrub_secret(
                                std::string("exception on ") + run_id + ": " + ex_err.what(),
                                api_key);
                        }
                    }
                    live_runs.fetch_sub(1, std::memory_order_relaxed);
                }
            },
            asio::use_future));
    }

    for (auto& f : fibers) f.get();
    host_pool.join();
    const auto r_t1 = now_ns();

    const double        run_wall_ms     = static_cast<double>(r_t1 - r_t0) / 1e6;
    const std::uint64_t comp            = completed.load();
    const std::uint64_t reprog          = reprogrammed.load();
    const std::uint64_t matched         = matched_count.load();
    const std::uint64_t fails           = failed_count.load();
    versions_admitted                  += reprog;

    const MemoryStats mem_after_runs = read_memory_stats();
    trim_allocator();
    const MemoryStats  mem_after_trim = read_memory_stats();
    const StorageStats storage        = collect_storage_stats(o, *stores);
    const ArchiveStats archive_stats  = collect_archive_stats(custody_dir / "records");

    initial_versions.clear();
    handoff_table.reset();
    runtime.reset();
    catalog.reset();
    engines.reset();
    stores.reset();
    native_archive.reset();
    live_provider.reset();
    live_setup.provider.reset();
    trim_allocator();
    const MemoryStats mem_after_teardown = read_memory_stats();

    std::vector<double> lat_copy;
    std::vector<std::string> err_copy;
    {
        std::lock_guard lock(telemetry->mu);
        lat_copy = telemetry->call_latencies_ms;
        err_copy = telemetry->error_samples;
    }

    const double throughput_rps = (run_wall_ms > 0.0) ? (static_cast<double>(comp) / (run_wall_ms / 1000.0)) : 0.0;
    const double call_rps = (run_wall_ms > 0.0)
        ? (static_cast<double>(telemetry->ok_calls.load()) / (run_wall_ms / 1000.0))
        : 0.0;
    const double accuracy = comp > 0 ? static_cast<double>(matched) / static_cast<double>(comp) : 0.0;
    const double actual_cost_usd = static_cast<double>(telemetry->nano_usd_total.load()) / 1e9;

    const bool check_ok =
        (comp == o.runs) &&
        (fails == 0) &&
        (!telemetry->cost_cap_hit.load()) &&
        (telemetry->ok_calls.load() == comp + reprog) &&
        (o.store != "sqlite" || storage.sqlite_v3_rows > 0) &&
        (accuracy >= 0.85);

    const std::uint64_t peak_rss = std::max({
        mem_start.peak_rss_kb,
        mem_after_compile.peak_rss_kb,
        mem_after_runs.peak_rss_kb,
        mem_after_trim.peak_rss_kb,
        mem_after_teardown.peak_rss_kb});

    json report{
        {"schema", "neograph.live-gemini-10k/v1"},
        {"check_ok", check_ok},
        {"model", o.model},
        {"store", o.store},
        {"runs_requested", o.runs},
        {"completed_runs", comp},
        {"failed_runs", fails},
        {"reprogrammed_runs", reprog},
        {"in_flight", o.in_flight},
        {"threads", o.threads},
        {"distinct_programs", o.distinct_programs},
        {"distinct_versions_admitted", versions_admitted},
        {"peak_live_runs", peak_live.load()},
        {"compile_admit_ms", compile_admit_ms},
        {"run_wall_ms", run_wall_ms},
        {"throughput_runs_per_s", throughput_rps},
        {"call_throughput_per_s", call_rps},
        {"classification_matched", matched},
        {"classification_accuracy", accuracy},
        {"reprogram_compile_p50_ms", percentile_ms(rep_compile_ms, 0.50)},
        {"reprogram_replace_p50_ms", percentile_ms(rep_replace_ms, 0.50)},
        {"total_http_attempts", telemetry->http_attempts.load()},
        {"total_ok_calls", telemetry->ok_calls.load()},
        {"total_failed_calls", telemetry->failed_calls.load()},
        {"retries_429", telemetry->retries_429.load()},
        {"retries_transient", telemetry->retries_transient.load()},
        {"cost_cap_hit", telemetry->cost_cap_hit.load()},
        {"cost_cap_refusals", telemetry->cost_cap_refusals.load()},
        {"call_latency_p50_ms", percentile_ms(lat_copy, 0.50)},
        {"call_latency_p95_ms", percentile_ms(lat_copy, 0.95)},
        {"call_latency_p99_ms", percentile_ms(lat_copy, 0.99)},
        {"input_uncached_tokens", telemetry->input_uncached_tokens.load()},
        {"cache_read_tokens", telemetry->cache_read_tokens.load()},
        {"input_total_tokens", telemetry->input_total_tokens.load()},
        {"output_total_tokens", telemetry->output_total_tokens.load()},
        {"reasoning_tokens", telemetry->reasoning_tokens.load()},
        {"actual_cost_usd", actual_cost_usd},
        {"pricing_exact_for_model", telemetry->exact_model_pricing},
        {"max_cost_usd", o.max_cost_usd},
        {"rss_start_kb", mem_start.rss_kb},
        {"rss_after_compile_kb", mem_after_compile.rss_kb},
        {"rss_after_runs_kb", mem_after_runs.rss_kb},
        {"rss_after_trim_kb", mem_after_trim.rss_kb},
        {"rss_after_teardown_kb", mem_after_teardown.rss_kb},
        {"rss_peak_kb", peak_rss},
        {"heap_after_compile_kb", mem_after_compile.heap_in_use_kb},
        {"heap_after_runs_kb", mem_after_runs.heap_in_use_kb},
        {"heap_after_teardown_kb", mem_after_teardown.heap_in_use_kb},
        {"sqlite_total_bytes", storage.sqlite_total_bytes},
        {"sqlite_db_bytes", storage.sqlite_db_bytes},
        {"sqlite_wal_bytes", storage.sqlite_wal_bytes},
        {"sqlite_v3_rows", storage.sqlite_v3_rows},
        {"sqlite_total_rows", storage.sqlite_total_rows},
        {"custody_fs", custody_fs},
        {"native_archive_files", archive_stats.files},
        {"native_archive_bytes", archive_stats.bytes},
        {"first_error", first_error},
        {"error_samples", err_copy},
        {"sample_outputs", sample_outputs},
    };

    const std::string dumped = report.dump();
    if (!o.report_json.empty()) {
        std::ofstream rf(o.report_json);
        if (!rf) throw std::runtime_error("cannot open --report-json for write: " + o.report_json);
        rf << report.dump(2) << '\n';
    }
    std::cout << "LIVE_GEMINI_10K_RESULT " << dumped << std::endl;
    return check_ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    try {
        o = parse_options(argc, argv);
    } catch (const std::exception& ex) {
        std::cerr << "argument error: " << ex.what() << '\n';
        return 2;
    }

    const char* live_env = std::getenv("NEOGRAPH_E2E_LIVE");
    const char* key_env  = std::getenv("GEMINI_API_KEY");
    if (!live_env || std::string_view(live_env) != "1" || !key_env || !*key_env) {
        std::cerr << "refused: set NEOGRAPH_E2E_LIVE=1 and non-empty GEMINI_API_KEY (no network calls sent)\n";
        return 2;
    }
    const std::string api_key(key_env);

    try {
        return run_benchmark(o, api_key);
    } catch (const sp::descriptor::ConfigError& cfg_err) {
        std::cerr << "config error at " << cfg_err.pointer << ": "
                  << scrub_secret(cfg_err.message, api_key)
                  << " (expected " << cfg_err.expected << ")\n";
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << "fatal error: " << scrub_secret(ex.what(), api_key) << '\n';
        return 1;
    }
}

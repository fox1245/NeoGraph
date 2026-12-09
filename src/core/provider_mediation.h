#pragma once

// Internal provider-mediation boundary shared within NeoGraph's engine and
// harness adapters (#86). Never installed; keeps the thread-local state in
// src/core/provider.cpp so every DSO observes one authority.

#include <neograph/api.h>
#include <neograph/graph/engine.h>
#include <neograph/graph/provider_call_broker.h>
#include <neograph/provider.h>

#include <asio/any_io_executor.hpp>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <utility>

#if defined(NEOGRAPH_STATIC_BUILD)
#define NEOGRAPH_CORE_INTERNAL_API
#elif defined(_WIN32) || defined(__CYGWIN__)
#if defined(NEOGRAPH_BUILDING_CORE)
#define NEOGRAPH_CORE_INTERNAL_API __declspec(dllexport)
#else
#define NEOGRAPH_CORE_INTERNAL_API __declspec(dllimport)
#endif
#elif defined(__GNUC__) && __GNUC__ >= 4
#define NEOGRAPH_CORE_INTERNAL_API __attribute__((visibility("default")))
#else
#define NEOGRAPH_CORE_INTERNAL_API
#endif

namespace neograph::graph::detail {
struct StepDurabilityBarrier;
}

namespace neograph::detail {

struct ProviderMediationPolicy {
    ProviderMediationRequirement            requirement                = ProviderMediationRequirement::None;
    const graph::ProviderCallBroker*        broker                     = nullptr;
    const UsageAccumulator*                 usage                      = nullptr;
    std::uint64_t                           model_token_budget         = 0;
    bool                                    model_token_budget_bounded = false;
    const std::atomic<bool>*                budget_exhausted           = nullptr;
    const graph::CancelToken*               budget_cancel_token        = nullptr;
    const graph::OwnedManagedBudgetLease*   managed_budget_lease       = nullptr;
    const graph::CheckpointStore*           managed_budget_store       = nullptr;
    bool                                    recorded_replay            = false;
    std::shared_ptr<graph::detail::StepDurabilityBarrier> durability_barrier;

    friend bool operator==(const ProviderMediationPolicy&, const ProviderMediationPolicy&) noexcept = default;
};

NEOGRAPH_CORE_INTERNAL_API ProviderMediationPolicy current_provider_mediation_policy() noexcept;
NEOGRAPH_CORE_INTERNAL_API ProviderMediationPolicy exchange_provider_mediation_policy(
    ProviderMediationPolicy policy) noexcept;

NEOGRAPH_CORE_INTERNAL_API bool requires_provider_mediation(const graph::RunContext& ctx);
NEOGRAPH_CORE_INTERNAL_API ProviderMediationPolicy provider_mediation_policy(const graph::RunContext& ctx);
NEOGRAPH_CORE_INTERNAL_API bool budget_matches_mediation(const ProviderDispatchBudget& budget,
                                                        const ProviderMediationPolicy& policy) noexcept;
NEOGRAPH_CORE_INTERNAL_API bool identity_matches_mediation(const graph::ProviderCallIdentity& identity,
                                                          const ProviderMediationPolicy& policy) noexcept;
NEOGRAPH_CORE_INTERNAL_API std::optional<ProviderMediationRequirement> check_prepared_claim_mediation(
    const PreparedProviderRequest& request, const ProviderBudgetClaim& claim);
NEOGRAPH_CORE_INTERNAL_API std::shared_ptr<const graph::detail::RecordedReplayAuthority>
recorded_replay_authority_token() noexcept;
NEOGRAPH_CORE_INTERNAL_API bool is_authentic_recorded_replay_authority(
    const std::shared_ptr<const graph::detail::RecordedReplayAuthority>& token) noexcept;

NEOGRAPH_CORE_INTERNAL_API std::shared_ptr<graph::ProviderCallBroker> make_authorizing_provider_call_broker(
    std::shared_ptr<graph::ProviderCallBroker> inner);

NEOGRAPH_CORE_INTERNAL_API asio::any_io_executor with_provider_mediation(const asio::any_io_executor& executor,
                                                                       const ProviderMediationPolicy& policy);
NEOGRAPH_CORE_INTERNAL_API asio::any_io_executor cleared_provider_mediation(const asio::any_io_executor& executor);

NEOGRAPH_CORE_INTERNAL_API sp::runtime::Result dispatch_pre_reserved_budget_sync(
    Provider& provider, PreparedProviderRequest request, const UsageAccumulator* usage,
    std::uint64_t model_token_budget, bool model_token_budget_bounded,
    const std::atomic<bool>* budget_exhausted);

class ScopedProviderMediation final {
public:
    explicit ScopedProviderMediation(ProviderMediationPolicy policy) noexcept
        : previous_(exchange_provider_mediation_policy(std::move(policy))) {}
    ~ScopedProviderMediation() { (void)exchange_provider_mediation_policy(std::move(previous_)); }
    ScopedProviderMediation(const ScopedProviderMediation&)            = delete;
    ScopedProviderMediation& operator=(const ScopedProviderMediation&) = delete;

private:
    ProviderMediationPolicy previous_;
};

}  // namespace neograph::detail
